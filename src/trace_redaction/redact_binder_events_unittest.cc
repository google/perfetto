/*
 * Copyright (C) 2026 The Android Open Source Project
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

#include "src/trace_redaction/redact_binder_events.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "src/base/test/status_matchers.h"
#include "src/trace_redaction/binder_test_trace.h"
#include "src/trace_redaction/binder_transaction_index.h"
#include "src/trace_redaction/filtering.h"
#include "src/trace_redaction/merge_threads.h"
#include "src/trace_redaction/modify.h"
#include "src/trace_redaction/populate_allow_lists.h"
#include "src/trace_redaction/process_thread_timeline.h"
#include "src/trace_redaction/redact_process_events.h"
#include "src/trace_redaction/trace_redaction_framework.h"
#include "test/gtest_and_gmock.h"

#include "protos/perfetto/trace/ftrace/ftrace_event.gen.h"
#include "protos/perfetto/trace/ftrace/ftrace_event.pbzero.h"
#include "protos/perfetto/trace/trace_packet.gen.h"

namespace perfetto::trace_redaction {
namespace {

using Event = ProcessThreadTimeline::Event;
using T = test::BinderTestTrace;

constexpr uint64_t kTargetUid = 10100;
constexpr int32_t kTargetPid = 100;
constexpr int32_t kTargetTid = 101;
constexpr int32_t kServerPid = 200;
constexpr int32_t kServerTid = 201;

constexpr int32_t kSynthTgid = (1 << 22) + 1;
constexpr int32_t kSynthCpuTid = (1 << 22) + 2;
constexpr int32_t kSynthServerTid = (1 << 22) + 3;

class RedactBinderEventsTest : public testing::Test {
 protected:
  void SetUp() override {
    context_.package_uid = kTargetUid;
    context_.timeline = std::make_unique<ProcessThreadTimeline>();
    context_.timeline->AppendProcessRecord(
        Event::Open(0, kTargetPid, 1, kTargetUid), "com.example.target");
    context_.timeline->Append(Event::Open(0, kTargetTid, kTargetPid));
    context_.timeline->AppendProcessRecord(Event::Open(0, kServerPid, 1, 1000),
                                           "system_server");
    context_.timeline->Append(Event::Open(0, kServerTid, kServerPid));
    context_.timeline->Sort();

    context_.binder_enabled = true;
    context_.synthetic_process = std::make_unique<SyntheticProcess>();
    ASSERT_EQ(context_.synthetic_process->tgid(), kSynthTgid);
    ASSERT_EQ(context_.synthetic_process->AddCpuThread(), kSynthCpuTid);
    ASSERT_EQ(context_.synthetic_process->AddThread("system_server"),
              kSynthServerTid);

    BinderTransaction txn;
    txn.debug_id = 11;
    txn.sender_tid = kTargetTid;
    txn.sent_ts = 1000;
    txn.alloc_ts = 1001;
    txn.receiver_pid = kServerPid;
    txn.receiver_tid = kServerTid;
    txn.received_ts = 1010;
    AnonymizedBinderFields anon;
    anon.request_debug_id = 1;
    anon.sender_tid = kTargetTid;
    anon.receiver_tid = kSynthServerTid;
    anon.to_proc = kSynthTgid;
    anon.to_thread = 0;
    txn.anonymized = anon;
    context_.binder_transactions.emplace(std::vector<BinderTransaction>{txn});
    context_.binder_transactions->IndexServerAidlSlice(0, {1020, 1400});
  }

  // Runs the transform over a packet built from `fill` (written by
  // `writer_uid`, traced_probes by default) and returns the events of the
  // output bundle.
  std::vector<protos::gen::FtraceEvent> Transform(
      const std::function<void(protos::gen::FtraceEventBundle*)>& fill,
      int32_t writer_uid = Context::kTracedProbesUid) {
    protos::gen::TracePacket packet;
    packet.set_timestamp(1);
    packet.set_trusted_uid(writer_uid);
    auto* bundle = packet.mutable_ftrace_events();
    bundle->set_cpu(0);
    fill(bundle);
    std::string buffer = packet.SerializeAsString();
    EXPECT_OK(RedactBinderEvents().Transform(context_, &buffer));
    protos::gen::TracePacket out;
    EXPECT_TRUE(out.ParseFromString(buffer));
    EXPECT_EQ(out.ftrace_events().cpu(), 0u);
    return out.ftrace_events().event();
  }

  Context context_;
};

TEST_F(RedactBinderEventsTest, RewritesKeptKernelEvents) {
  auto events = Transform([](protos::gen::FtraceEventBundle* b) {
    T::Send(b, 1000, kTargetTid, 11, kServerPid, 0, false, 7, 0, 4242);
    T::Alloc(b, 1001, kTargetTid, 11, 64);
    T::Recv(b, 1010, kServerTid, 11);
  });
  ASSERT_EQ(events.size(), 3u);

  EXPECT_EQ(events[0].pid(), static_cast<uint32_t>(kTargetTid));
  EXPECT_EQ(events[0].timestamp(), 1000u);
  const auto& txn = events[0].binder_transaction();
  EXPECT_EQ(txn.debug_id(), 1);
  EXPECT_EQ(txn.target_node(), 0);
  EXPECT_EQ(txn.to_proc(), kSynthTgid);
  EXPECT_EQ(txn.to_thread(), 0);
  EXPECT_EQ(txn.code(), 7u);
  EXPECT_EQ(txn.reply(), 0);

  EXPECT_EQ(events[1].binder_transaction_alloc_buf().debug_id(), 1);
  EXPECT_EQ(events[1].binder_transaction_alloc_buf().data_size(), 64u);

  EXPECT_EQ(events[2].pid(), static_cast<uint32_t>(kSynthServerTid));
  EXPECT_EQ(events[2].binder_transaction_received().debug_id(), 1);
}

TEST_F(RedactBinderEventsTest, DropsUnlistedBinderEvents) {
  auto events = Transform([](protos::gen::FtraceEventBundle* b) {
    // Same thread / time but another debug id: not listed.
    T::Send(b, 1000, kTargetTid, 12, kServerPid, 0, false, 7);
    T::Recv(b, 3000, kServerTid, 99);
    T::Alloc(b, 3001, kServerTid, 99);
    // Unrelated events are untouched.
    T::Print(b, 3002, kTargetTid, "B|100|mine");
  });
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(events[0].print().buf(), "B|100|mine");
  EXPECT_EQ(events[0].pid(), static_cast<uint32_t>(kTargetTid));
}

TEST_F(RedactBinderEventsTest, RewritesKeptPrintEvents) {
  auto events = Transform([](protos::gen::FtraceEventBundle* b) {
    T::Print(b, 1020, kServerTid, "B|300|AIDL::java::IFoo::bar::server\n");
    T::Print(b, 1030, kServerTid, "C|200|counter|1");
    T::Print(b, 1400, kServerTid, "E|300");
  });
  ASSERT_EQ(events.size(), 3u);
  EXPECT_EQ(events[0].pid(), static_cast<uint32_t>(kSynthServerTid));
  EXPECT_EQ(events[0].print().buf(), "B|" + std::to_string(kSynthTgid) +
                                         "|AIDL::java::IFoo::bar::server\n");
  // Not listed: unchanged (dropped later by the print filter).
  EXPECT_EQ(events[1].pid(), static_cast<uint32_t>(kServerTid));
  EXPECT_EQ(events[2].pid(), static_cast<uint32_t>(kSynthServerTid));
  EXPECT_EQ(events[2].print().buf(), "E|" + std::to_string(kSynthTgid));
}

TEST_F(RedactBinderEventsTest, ListedPrintOfWrongKindIsNotRewritten) {
  auto events = Transform([](protos::gen::FtraceEventBundle* b) {
    T::Print(b, 1020, kServerTid, "E|200");            // Listed as a BEGIN.
    T::Print(b, 1020, kServerTid, "C|200|counter|1");  // Counter at same ts.
    T::Print(b, 1020, kServerTid, "B|200|not_aidl");   // Non-AIDL BEGIN.
    T::Print(b, 1400, kServerTid, "E");                // Bare END is valid.
  });
  ASSERT_EQ(events.size(), 4u);
  EXPECT_EQ(events[0].pid(), static_cast<uint32_t>(kServerTid));
  EXPECT_EQ(events[0].print().buf(), "E|200");
  EXPECT_EQ(events[1].pid(), static_cast<uint32_t>(kServerTid));
  EXPECT_EQ(events[1].print().buf(), "C|200|counter|1");
  EXPECT_EQ(events[2].pid(), static_cast<uint32_t>(kServerTid));
  EXPECT_EQ(events[2].print().buf(), "B|200|not_aidl");
  EXPECT_EQ(events[3].pid(), static_cast<uint32_t>(kSynthServerTid));
  EXPECT_EQ(events[3].print().buf(), "E|" + std::to_string(kSynthTgid));
}

TEST_F(RedactBinderEventsTest, UnlistedBinderEventsDroppedForAnyWriter) {
  // Binder events not in the keep set are dropped whatever the writer. Events
  // written by anything but traced_probes never enter the keep set
  // (CollectBinderTransactions ignores them, see
  // BinderModeTest.OnlyTracedProbesFtraceIsCollected), so they always end up
  // here. Unlisted prints are left for the print filter.
  for (int32_t writer_uid : {Context::kTracedProbesUid, 1000}) {
    auto events = Transform(
        [](protos::gen::FtraceEventBundle* b) {
          T::Send(b, 3000, kTargetTid, 99, kServerPid, 0, false, 7);
          T::Alloc(b, 3001, kTargetTid, 99);
          T::Recv(b, 3010, kServerTid, 99);
          T::Print(b, 3020, kServerTid, "B|300|AIDL::java::IFoo::bar::server");
        },
        writer_uid);
    ASSERT_EQ(events.size(), 1u) << writer_uid;
    EXPECT_EQ(events[0].pid(), static_cast<uint32_t>(kServerTid));
    EXPECT_EQ(events[0].print().buf(), "B|300|AIDL::java::IFoo::bar::server");
  }
}

TEST_F(RedactBinderEventsTest, ZeroCopyWhenNothingToRewrite) {
  protos::gen::TracePacket packet;
  packet.set_timestamp(1);
  packet.set_trusted_uid(Context::kTracedProbesUid);
  auto* bundle = packet.mutable_ftrace_events();
  bundle->set_cpu(0);
  T::Print(bundle, 5000, kServerTid, "B|200|unrelated");
  T::Print(bundle, 5001, kTargetTid, "E|100");
  const std::string original = packet.SerializeAsString();
  std::string buffer = original;
  ASSERT_OK(RedactBinderEvents().Transform(context_, &buffer));
  EXPECT_EQ(buffer, original);
}

TEST_F(RedactBinderEventsTest, ShouldExecuteRequiresBinderModeAndIndex) {
  RedactBinderEvents redact;
  EXPECT_TRUE(redact.ShouldExecute(context_));

  context_.binder_enabled = false;
  EXPECT_FALSE(redact.ShouldExecute(context_));

  context_.binder_enabled = true;
  context_.binder_transactions.reset();
  EXPECT_FALSE(redact.ShouldExecute(context_));
}

TEST_F(RedactBinderEventsTest, MergeThreadsPidsLeavesSyntheticBinderThreads) {
  MergeThreadsPids merge_threads;
  const PidCommModifier& merge = merge_threads;
  int32_t pid = kSynthServerTid;
  merge.Modify(context_, 1020, 0, &pid, nullptr);
  EXPECT_EQ(pid, kSynthServerTid);

  pid = kServerTid;  // Foreign: merged into the per-CPU thread.
  merge.Modify(context_, 1020, 0, &pid, nullptr);
  EXPECT_EQ(pid, kSynthCpuTid);
}

TEST_F(RedactBinderEventsTest, PrintFilterKeepsSyntheticBinderThreads) {
  RedactProcessEvents redact;
  redact.emplace_modifier<DoNothing>();
  redact.emplace_filter<ConnectedToPackage>();

  protos::gen::TracePacket packet;
  auto* bundle = packet.mutable_ftrace_events();
  bundle->set_cpu(0);
  T::Print(bundle, 1020, kSynthServerTid, "B|4194305|x::server");
  T::Print(bundle, 1030, kServerTid, "B|200|foreign");
  T::Print(bundle, 1040, kTargetTid, "B|100|mine");
  std::string buffer = packet.SerializeAsString();
  ASSERT_OK(redact.Transform(context_, &buffer));

  protos::gen::TracePacket out;
  ASSERT_TRUE(out.ParseFromString(buffer));
  std::vector<std::string> bufs;
  for (const auto& e : out.ftrace_events().event()) {
    if (e.has_print()) {
      bufs.push_back(e.print().buf());
    }
  }
  EXPECT_THAT(bufs, testing::ElementsAre("B|4194305|x::server", "B|100|mine"));
}

TEST(RawBinderPrintRewriteTest, RewritesValidEdgesAndPreservesNewline) {
  EXPECT_EQ(
      RawBinderPrint::RewriteTgid("B|200|AIDL::java::IFoo::bar::server\n",
                                  4194305, /*expect_begin=*/true),
      std::optional<std::string>("B|4194305|AIDL::java::IFoo::bar::server\n"));

  // Oversized forged tgid still rewrites cleanly.
  EXPECT_EQ(
      RawBinderPrint::RewriteTgid(
          "B|99999999999999999999|AIDL::java::IFoo::bar::server", 4194305,
          /*expect_begin=*/true),
      std::optional<std::string>("B|4194305|AIDL::java::IFoo::bar::server"));

  // Bare END and END with extra trailing fields normalize to "E|<tgid>".
  EXPECT_EQ(RawBinderPrint::RewriteTgid("E", 4194305, /*expect_begin=*/false),
            std::optional<std::string>("E|4194305"));
  EXPECT_EQ(RawBinderPrint::RewriteTgid("E|200|extra\n", 4194305,
                                        /*expect_begin=*/false),
            std::optional<std::string>("E|4194305\n"));

  // Non-AIDL BEGIN, counters, and wrong edge kinds fail closed.
  EXPECT_FALSE(RawBinderPrint::RewriteTgid("B|200|not_aidl\n", 4194305,
                                           /*expect_begin=*/true)
                   .has_value());
  EXPECT_FALSE(RawBinderPrint::RewriteTgid("C|200|metric|1\n", 4194305,
                                           /*expect_begin=*/true)
                   .has_value());
  EXPECT_FALSE(RawBinderPrint::RewriteTgid("C|200|metric|1\n", 4194305,
                                           /*expect_begin=*/false)
                   .has_value());
  EXPECT_FALSE(RawBinderPrint::RewriteTgid("E|200", 4194305,
                                           /*expect_begin=*/true)
                   .has_value());
  EXPECT_FALSE(
      RawBinderPrint::RewriteTgid("B|200|AIDL::java::IFoo::bar::server",
                                  4194305, /*expect_begin=*/false)
          .has_value());
}

TEST(PopulateAllowlistsBinderTest, BinderEventsOnlyInBinderMode) {
  using FtraceEvent = protos::pbzero::FtraceEvent;
  Context off;
  ASSERT_OK(PopulateAllowlists().Build(&off));
  EXPECT_FALSE(
      off.ftrace_mask.test(FtraceEvent::kBinderTransactionFieldNumber));
  EXPECT_FALSE(
      off.ftrace_mask.test(FtraceEvent::kBinderTransactionReceivedFieldNumber));
  EXPECT_FALSE(
      off.ftrace_mask.test(FtraceEvent::kBinderTransactionAllocBufFieldNumber));

  Context on;
  on.binder_enabled = true;
  ASSERT_OK(PopulateAllowlists().Build(&on));
  EXPECT_TRUE(on.ftrace_mask.test(FtraceEvent::kBinderTransactionFieldNumber));
  EXPECT_TRUE(
      on.ftrace_mask.test(FtraceEvent::kBinderTransactionReceivedFieldNumber));
  EXPECT_TRUE(
      on.ftrace_mask.test(FtraceEvent::kBinderTransactionAllocBufFieldNumber));
  EXPECT_FALSE(on.ftrace_mask.test(FtraceEvent::kBinderSetPriorityFieldNumber));
  EXPECT_FALSE(on.ftrace_mask.test(FtraceEvent::kBinderLockFieldNumber));
}

}  // namespace
}  // namespace perfetto::trace_redaction
