/*
 * Copyright (C) 2021 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "perfetto/tracing/platform.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <utility>

#include "perfetto/base/logging.h"
#include "perfetto/base/task_runner.h"
#include "perfetto/ext/base/waitable_event.h"
#include "perfetto/protozero/message_handle.h"
#include "perfetto/tracing/internal/tracing_tls.h"
#include "perfetto/tracing/trace_writer_base.h"
#include "test/gtest_and_gmock.h"

namespace perfetto {
namespace {

internal::TracingTLS* GetTLS() {
  return static_cast<internal::TracingTLS*>(
      Platform::GetDefaultPlatform()->GetOrCreateThreadLocalObject());
}

// We use this class only as a listener to detect thread-local destruction.
class FakeTraceWriter : public TraceWriterBase {
 public:
  std::function<void()> on_destroy;

  ~FakeTraceWriter() override { on_destroy(); }
  protozero::MessageHandle<protos::pbzero::TracePacket> NewTracePacket()
      override {
    PERFETTO_CHECK(false);
  }
  void FinishTracePacket() override { PERFETTO_CHECK(false); }
  void Flush(std::function<void()>) override {}
  uint64_t written() const override { return 0; }
  uint64_t drop_count() const override { return 0; }
};

// This test mainly checks that the thread at-exit logic works properly and
// destroys the TracingTLS when a thread exits.
TEST(PlatformUnittest, ThreadingAndTLSDtor) {
  auto* platform = Platform::GetDefaultPlatform();
  if (!platform)
    GTEST_SKIP() << "Platform::GetDefaultPlatform() not implemented";

  auto proc_name = platform->GetCurrentProcessName();
  EXPECT_FALSE(proc_name.empty());

  // Create two threads.

  Platform::CreateTaskRunnerArgs tr_args{};
  auto thread1 = platform->CreateTaskRunner(tr_args);
  ASSERT_TRUE(thread1);

  auto thread2 = platform->CreateTaskRunner(tr_args);
  ASSERT_TRUE(thread2);

  // Check that the TLS is actually thread-local.

  thread1->PostTask([] { GetTLS()->generation = 101; });
  thread2->PostTask([] { GetTLS()->generation = 102; });
  std::atomic<bool> thread1_destroyed{};
  std::atomic<bool> thread2_destroyed{};

  // Now post another task on each thread. The task will:
  // 1. Check that the generation matches what previously set.
  // 2. Create a FakeTraceWriter and wire up a destruction event.
  base::WaitableEvent evt1;
  thread1->PostTask([&] {
    EXPECT_EQ(GetTLS()->generation, 101u);
    GetTLS()->GetOrCreateDataSourceTLS(0)->per_instance[0].Reset();
    std::unique_ptr<FakeTraceWriter> tw(new FakeTraceWriter());
    tw->on_destroy = [&thread1_destroyed] { thread1_destroyed = true; };
    GetTLS()->GetOrCreateDataSourceTLS(0)->per_instance[0].trace_writer =
        std::move(tw);
    evt1.Notify();
  });
  evt1.Wait();

  base::WaitableEvent evt2;
  thread2->PostTask([&] {
    EXPECT_EQ(GetTLS()->generation, 102u);
    GetTLS()->GetOrCreateDataSourceTLS(0)->per_instance[0].Reset();
    std::unique_ptr<FakeTraceWriter> tw(new FakeTraceWriter());
    tw->on_destroy = [&thread2_destroyed] { thread2_destroyed = true; };
    GetTLS()->GetOrCreateDataSourceTLS(0)->per_instance[0].trace_writer =
        std::move(tw);
    evt2.Notify();
  });
  evt2.Wait();

  EXPECT_FALSE(thread1_destroyed);
  EXPECT_FALSE(thread2_destroyed);

  thread1.reset();
  EXPECT_TRUE(thread1_destroyed);
  EXPECT_FALSE(thread2_destroyed);

  thread2.reset();
  EXPECT_TRUE(thread2_destroyed);
}

// A thread must pay only for the data sources that it traces. This checks that
// a new TracingTLS has no DataSourceThreadLocalState, and that each
// GetOrCreate*TLS() call creates only the one it returns.
TEST(PlatformUnittest, DataSourceTLSIsCreatedOnFirstUse) {
  auto* platform = Platform::GetDefaultPlatform();
  if (!platform)
    GTEST_SKIP() << "Platform::GetDefaultPlatform() not implemented";

  // The TracingTLS of a new thread is new as well.
  Platform::CreateTaskRunnerArgs tr_args{};
  auto thread = platform->CreateTaskRunner(tr_args);
  ASSERT_TRUE(thread);

  base::WaitableEvent evt;
  thread->PostTask([&] {
    internal::TracingTLS* tls = GetTLS();
    constexpr size_t kIndex = 1;

    // Checks that |ds_tls| is the only entry of |data_sources_tls|, at
    // |kIndex|. With a null |ds_tls|, checks that every entry is null.
    auto expect_data_sources_tls =
        [tls](internal::DataSourceThreadLocalState* ds_tls) {
          for (size_t i = 0; i < internal::kMaxDataSources; i++) {
            EXPECT_EQ(tls->data_sources_tls[i].get(),
                      i == kIndex ? ds_tls : nullptr);
          }
        };

    expect_data_sources_tls(nullptr);
    EXPECT_EQ(tls->track_event_tls, nullptr);

    auto* ds_tls = tls->GetOrCreateDataSourceTLS(kIndex);
    EXPECT_NE(ds_tls, nullptr);
    expect_data_sources_tls(ds_tls);
    EXPECT_EQ(tls->track_event_tls, nullptr);

    auto* te_tls = tls->GetOrCreateTrackEventTLS();
    EXPECT_NE(te_tls, nullptr);
    EXPECT_EQ(tls->track_event_tls.get(), te_tls);
    expect_data_sources_tls(ds_tls);

    // Trace points cache these pointers, so later calls must return them again.
    EXPECT_EQ(tls->GetOrCreateDataSourceTLS(kIndex), ds_tls);
    EXPECT_EQ(tls->GetOrCreateTrackEventTLS(), te_tls);
    evt.Notify();
  });
  evt.Wait();
}

// When a thread exits, ~TracingTLS() destroys its trace writers. A TraceWriter
// destructor can re-enter a trace point of another data source. For example,
// in chromium the PostTask() of the destructor can emit a track event. That
// trace point reads |is_in_trace_point| through the DataSourceThreadLocalState
// that it cached, so that state must still be alive.
// This gives data source 0 and track event one TraceWriter each. The
// destructor of each one reads |is_in_trace_point| through the
// DataSourceThreadLocalState of the other one, like a re-entrant trace point.
// On thread exit, both must find the state alive and the flag set.
TEST(PlatformUnittest, TraceWriterDtorCanReenterTracePointOnThreadExit) {
  auto* platform = Platform::GetDefaultPlatform();
  if (!platform)
    GTEST_SKIP() << "Platform::GetDefaultPlatform() not implemented";

  Platform::CreateTaskRunnerArgs tr_args{};
  auto thread = platform->CreateTaskRunner(tr_args);
  ASSERT_TRUE(thread);

  std::atomic<int> skipped_trace_points{};
  base::WaitableEvent evt;
  thread->PostTask([&] {
    internal::TracingTLS* tls = GetTLS();
    auto* ds_tls = tls->GetOrCreateDataSourceTLS(0);
    auto* te_tls = tls->GetOrCreateTrackEventTLS();
    // A real trace point sets |root_tls| in
    // DataSourceType::GetOrCreateDataSourceTLS().
    ds_tls->root_tls = tls;
    te_tls->root_tls = tls;

    // The TraceWriter of |tls_inst| re-enters a trace point that cached
    // |reentered_tls|.
    auto add_trace_writer =
        [&](internal::DataSourceInstanceThreadLocalState& tls_inst,
            internal::DataSourceThreadLocalState* reentered_tls) {
          std::unique_ptr<FakeTraceWriter> tw(new FakeTraceWriter());
          tw->on_destroy = [&skipped_trace_points, tls, reentered_tls] {
            // A null entry means that the member destructors already started
            // to free the states, so |reentered_tls| can be freed.
            if (!tls->data_sources_tls[0] || !tls->track_event_tls)
              return;
            if (reentered_tls->root_tls->is_in_trace_point)
              skipped_trace_points++;
          };
          tls_inst.trace_writer = std::move(tw);
        };
    // Each TraceWriter re-enters through the DataSourceThreadLocalState of the
    // other one, so that the result does not depend on which one is destroyed
    // first.
    add_trace_writer(ds_tls->per_instance[0], te_tls);
    add_trace_writer(te_tls->per_instance[0], ds_tls);
    evt.Notify();
  });
  evt.Wait();

  thread.reset();
  EXPECT_EQ(skipped_trace_points, 2);
}

}  // namespace
}  // namespace perfetto
