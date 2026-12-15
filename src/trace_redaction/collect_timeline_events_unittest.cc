
/*
 * Copyright (C) 2024 The Android Open Source Project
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

#include "src/trace_redaction/collect_timeline_events.h"
#include "protos/perfetto/trace/ftrace/sched.gen.h"
#include "src/base/test/status_matchers.h"
#include "src/trace_redaction/collect_clocks.h"
#include "src/trace_redaction/trace_redaction_framework.h"

#include "protos/perfetto/common/builtin_clock.gen.h"
#include "protos/perfetto/trace/clock_snapshot.gen.h"
#include "protos/perfetto/trace/ftrace/ftrace_event.gen.h"
#include "protos/perfetto/trace/ftrace/ftrace_event_bundle.gen.h"
#include "protos/perfetto/trace/ftrace/task.gen.h"
#include "protos/perfetto/trace/ps/process_tree.gen.h"
#include "protos/perfetto/trace/trace_packet.gen.h"

namespace perfetto::trace_redaction {

namespace {

constexpr uint64_t kPackage = 0;
constexpr int32_t kPid = 1093;

constexpr uint64_t kFullStep = 1000;
constexpr uint64_t kTimeA = 0;
constexpr uint64_t kTimeB = kFullStep;
constexpr uint64_t kTimeC = kFullStep * 2;

}  // namespace

// Base class for all collect timeline event tests. Creates a simple trace that
// contains trace elements that should create timeline events.
class CollectTimelineEventsTest : public testing::Test {
 protected:
  void SetUp() { ASSERT_OK(collector_.Begin(&context_)); }

  Context context_;
  CollectTimelineEvents collector_;
};

TEST_F(CollectTimelineEventsTest, OpenEventForProcessTreeProcess) {
  {
    protos::gen::TracePacket packet;
    packet.set_timestamp(kTimeA);

    auto* process_tree = packet.mutable_process_tree();

    auto* process = process_tree->add_processes();
    process->set_pid(kPid);
    process->set_ppid(1);
    process->set_uid(kPackage);

    auto buffer = packet.SerializeAsString();

    protos::pbzero::TracePacket::Decoder decoder(buffer);

    ASSERT_OK(collector_.Collect(decoder, &context_));
  }

  ASSERT_OK(collector_.End(&context_));

  const auto* lifecycle = context_.timeline->FindTaskLifecycle(kPid, kTimeA);
  ASSERT_NE(lifecycle, nullptr);
}

TEST_F(CollectTimelineEventsTest, OpenEventForProcessTreeThread) {
  {
    protos::gen::TracePacket packet;
    packet.set_timestamp(kTimeA);

    auto* process_tree = packet.mutable_process_tree();

    auto* process = process_tree->add_threads();
    process->set_tid(kPid);
    process->set_tgid(1);

    auto buffer = packet.SerializeAsString();

    protos::pbzero::TracePacket::Decoder decoder(buffer);

    ASSERT_OK(collector_.Collect(decoder, &context_));
  }

  ASSERT_OK(collector_.End(&context_));

  const auto* lifecycle = context_.timeline->FindTaskLifecycle(kPid, kTimeA);
  ASSERT_NE(lifecycle, nullptr);
}

TEST_F(CollectTimelineEventsTest, OpenEventForNewTask) {
  {
    protos::gen::TracePacket packet;
    auto* event = packet.mutable_ftrace_events()->add_event();
    event->set_timestamp(kTimeA);

    auto* new_task = event->mutable_task_newtask();
    new_task->set_clone_flags(0);
    new_task->set_comm("");
    new_task->set_oom_score_adj(0);
    new_task->set_pid(kPid);

    auto buffer = packet.SerializeAsString();

    protos::pbzero::TracePacket::Decoder decoder(buffer);

    ASSERT_OK(collector_.Collect(decoder, &context_));
  }

  ASSERT_OK(collector_.End(&context_));

  const auto* lifecycle = context_.timeline->FindTaskLifecycle(kPid, kTimeA);
  ASSERT_NE(lifecycle, nullptr);
}

TEST_F(CollectTimelineEventsTest, ProcFreeEndsThread) {
  {
    protos::gen::TracePacket packet;

    auto* event = packet.mutable_ftrace_events()->add_event();
    event->set_timestamp(kTimeA);

    auto* new_task = event->mutable_task_newtask();
    new_task->set_clone_flags(0);
    new_task->set_comm("");
    new_task->set_oom_score_adj(0);
    new_task->set_pid(kPid);

    auto buffer = packet.SerializeAsString();

    protos::pbzero::TracePacket::Decoder decoder(buffer);
    ASSERT_OK(collector_.Collect(decoder, &context_));
  }

  {
    protos::gen::TracePacket packet;

    auto* event = packet.mutable_ftrace_events()->add_event();
    event->set_timestamp(kTimeB);

    auto* process_free = event->mutable_sched_process_free();
    process_free->set_comm("");
    process_free->set_pid(kPid);
    process_free->set_prio(0);

    auto buffer = packet.SerializeAsString();

    protos::pbzero::TracePacket::Decoder decoder(buffer);
    ASSERT_OK(collector_.Collect(decoder, &context_));
  }

  ASSERT_OK(collector_.End(&context_));

  const auto* start = context_.timeline->FindTaskLifecycle(kPid, kTimeA);
  ASSERT_NE(start, nullptr);

  // The end event was correctly set so that the free event is inclusive.
  const auto* end = context_.timeline->FindTaskLifecycle(kPid, kTimeB);
  ASSERT_NE(end, nullptr);
  ASSERT_EQ(start, end);

  const auto* after = context_.timeline->FindTaskLifecycle(kPid, kTimeC);
  ASSERT_EQ(after, nullptr);
}

TEST_F(CollectTimelineEventsTest, StoresFullUidWithoutReduction) {
  constexpr uint64_t kWorkProfileUid = 1010234;
  constexpr int32_t kWorkProfilePid = 2000;

  protos::gen::TracePacket packet;
  packet.set_timestamp(kTimeA);

  auto* process_tree = packet.mutable_process_tree();
  auto* process = process_tree->add_processes();
  process->set_pid(kWorkProfilePid);
  process->set_ppid(1);
  process->set_uid(kWorkProfileUid);

  auto buffer = packet.SerializeAsString();
  protos::pbzero::TracePacket::Decoder decoder(buffer);

  ASSERT_OK(collector_.Collect(decoder, &context_));
  ASSERT_OK(collector_.End(&context_));

  const auto* lifecycle =
      context_.timeline->FindTaskLifecycle(kWorkProfilePid, kTimeA);
  ASSERT_NE(lifecycle, nullptr);
  ASSERT_EQ(lifecycle->Uid(), kWorkProfileUid);
}

TEST_F(CollectTimelineEventsTest, NormalizesUidWhenNormalizeUidIsTrue) {
  constexpr uint64_t kWorkProfileUid = 1010234;
  constexpr int32_t kWorkProfilePid = 2000;

  context_.normalize_uid = true;

  protos::gen::TracePacket packet;
  packet.set_timestamp(kTimeA);

  auto* process_tree = packet.mutable_process_tree();
  auto* process = process_tree->add_processes();
  process->set_pid(kWorkProfilePid);
  process->set_ppid(1);
  process->set_uid(kWorkProfileUid);

  auto buffer = packet.SerializeAsString();
  protos::pbzero::TracePacket::Decoder decoder(buffer);

  ASSERT_OK(collector_.Collect(decoder, &context_));
  ASSERT_OK(collector_.End(&context_));

  const auto* lifecycle =
      context_.timeline->FindTaskLifecycle(kWorkProfilePid, kTimeA);
  ASSERT_NE(lifecycle, nullptr);
  ASSERT_EQ(lifecycle->Uid(), NormalizeUid(kWorkProfileUid));
}

TEST_F(CollectTimelineEventsTest, ProcessWithoutUidDefaultsToUnknownUid) {
  constexpr int32_t kUnlabelledPid = 3000;

  protos::gen::TracePacket packet;
  packet.set_timestamp(kTimeA);

  auto* process_tree = packet.mutable_process_tree();
  auto* process = process_tree->add_processes();
  process->set_pid(kUnlabelledPid);
  process->set_ppid(1);
  // Do not set process->uid

  auto buffer = packet.SerializeAsString();
  protos::pbzero::TracePacket::Decoder decoder(buffer);

  ASSERT_OK(collector_.Collect(decoder, &context_));
  ASSERT_OK(collector_.End(&context_));

  const auto* lifecycle =
      context_.timeline->FindTaskLifecycle(kUnlabelledPid, kTimeA);
  ASSERT_NE(lifecycle, nullptr);
  ASSERT_FALSE(lifecycle->Uid().has_value());
}

TEST_F(CollectTimelineEventsTest, ProcessWithNegativeUidDefaultsToUnknownUid) {
  for (bool normalize_uid : {true, false}) {
    Context context;
    context.normalize_uid = normalize_uid;
    CollectTimelineEvents collector;
    ASSERT_OK(collector.Begin(&context));

    constexpr int32_t kPid1 = 4001;
    constexpr int32_t kPid2 = 4002;

    protos::gen::TracePacket packet;
    packet.set_timestamp(kTimeA);

    auto* process_tree = packet.mutable_process_tree();

    auto* p1 = process_tree->add_processes();
    p1->set_pid(kPid1);
    p1->set_ppid(1);
    p1->set_uid(-1);

    auto* p2 = process_tree->add_processes();
    p2->set_pid(kPid2);
    p2->set_ppid(1);
    p2->set_uid(-100);

    auto buffer = packet.SerializeAsString();
    protos::pbzero::TracePacket::Decoder decoder(buffer);

    ASSERT_OK(collector.Collect(decoder, &context));
    ASSERT_OK(collector.End(&context));

    const auto* lifecycle1 = context.timeline->FindTaskLifecycle(kPid1, kTimeA);
    ASSERT_NE(lifecycle1, nullptr);
    ASSERT_FALSE(lifecycle1->Uid().has_value());

    const auto* lifecycle2 = context.timeline->FindTaskLifecycle(kPid2, kTimeA);
    ASSERT_NE(lifecycle2, nullptr);
    ASSERT_FALSE(lifecycle2->Uid().has_value());
  }
}

class CollectTimelineEventsBackdateTest : public testing::Test {
 protected:
  void SetUp() override {
    collector_.set_backdate_first_open(true);
    ASSERT_OK(collector_.Begin(&context_));
  }

  void CollectProcessTree(int32_t trusted_uid) {
    protos::gen::TracePacket packet;
    packet.set_trusted_uid(trusted_uid);
    packet.set_timestamp(kTimeC);
    auto* process = packet.mutable_process_tree()->add_processes();
    process->set_pid(kPid);
    process->set_ppid(1);
    process->set_uid(10146);
    process->set_process_start_from_boot(kTimeB);
    auto buffer = packet.SerializeAsString();
    ASSERT_OK(collector_.Collect(protos::pbzero::TracePacket::Decoder(buffer),
                                 &context_));
  }

  void CollectTraceClock(protos::gen::BuiltinClock clock,
                         int32_t trusted_uid = 9999) {
    protos::gen::TracePacket packet;
    packet.set_trusted_uid(trusted_uid);
    packet.mutable_clock_snapshot()->set_primary_trace_clock(clock);
    auto buffer = packet.SerializeAsString();
    protos::pbzero::TracePacket::Decoder decoder(buffer);
    ASSERT_OK(clocks_.Collect(decoder, &context_));
    ASSERT_OK(collector_.Collect(decoder, &context_));
  }

  Context context_;
  CollectClocks clocks_;
  CollectTimelineEvents collector_;
};

TEST_F(CollectTimelineEventsBackdateTest, BackdatesToProcessStart) {
  CollectProcessTree(9999);
  ASSERT_OK(collector_.End(&context_));

  ASSERT_NE(context_.timeline->FindTaskLifecycle(kPid, kTimeB), nullptr);
  ASSERT_EQ(context_.timeline->FindTaskLifecycle(kPid, kTimeA), nullptr);
}

TEST_F(CollectTimelineEventsBackdateTest, BoottimeClockUsesProcessStart) {
  CollectTraceClock(protos::gen::BUILTIN_CLOCK_BOOTTIME);
  CollectProcessTree(9999);
  ASSERT_OK(collector_.End(&context_));

  ASSERT_NE(context_.timeline->FindTaskLifecycle(kPid, kTimeB), nullptr);
  ASSERT_EQ(context_.timeline->FindTaskLifecycle(kPid, kTimeA), nullptr);
}

// Process start times are BOOTTIME; with another trace clock they cannot be
// compared with packet timestamps, so the first open moves to 0.
TEST_F(CollectTimelineEventsBackdateTest, OtherClockBackdatesToZero) {
  CollectTraceClock(protos::gen::BUILTIN_CLOCK_MONOTONIC);
  CollectProcessTree(9999);
  ASSERT_OK(collector_.End(&context_));

  ASSERT_NE(context_.timeline->FindTaskLifecycle(kPid, kTimeA), nullptr);
}

// The start time is taken from the earliest snapshot, the one whose open event
// is back-dated, even if a later snapshot reports a reused pid.
TEST_F(CollectTimelineEventsBackdateTest, PairsStartWithEarliestSnapshot) {
  CollectProcessTree(9999);  // ts = kTimeC, start = kTimeB.
  // PID freed before reuse with a different uid.
  {
    protos::gen::TracePacket packet;
    packet.set_trusted_uid(9999);
    auto* event = packet.mutable_ftrace_events()->add_event();
    event->set_timestamp(kTimeC * 2);
    event->mutable_sched_process_free()->set_pid(kPid);
    auto buffer = packet.SerializeAsString();
    ASSERT_OK(collector_.Collect(protos::pbzero::TracePacket::Decoder(buffer),
                                 &context_));
  }
  {
    protos::gen::TracePacket packet;
    packet.set_trusted_uid(9999);
    packet.set_timestamp(kTimeC * 3);
    auto* process = packet.mutable_process_tree()->add_processes();
    process->set_pid(kPid);
    process->set_uid(10200);
    process->set_process_start_from_boot(kTimeC * 2);
    auto buffer = packet.SerializeAsString();
    ASSERT_OK(collector_.Collect(protos::pbzero::TracePacket::Decoder(buffer),
                                 &context_));
  }
  ASSERT_OK(collector_.End(&context_));

  ASSERT_TRUE(context_.timeline->PidConnectsToUid(kTimeB, kPid, 10146));
  ASSERT_TRUE(context_.timeline->PidConnectsToUid(kTimeC * 3, kPid, 10200));
}

TEST_F(CollectTimelineEventsBackdateTest, IgnoresTraceClockFromApps) {
  CollectTraceClock(protos::gen::BUILTIN_CLOCK_MONOTONIC,
                    /*trusted_uid=*/10200);
  CollectProcessTree(9999);
  ASSERT_OK(collector_.End(&context_));

  // Still back-dated to the process start, not to 0.
  ASSERT_NE(context_.timeline->FindTaskLifecycle(kPid, kTimeB), nullptr);
  ASSERT_EQ(context_.timeline->FindTaskLifecycle(kPid, kTimeA), nullptr);
}

TEST(CollectTimelineEventsAttributionTest, IgnoresOtherWriters) {
  Context context;
  CollectTimelineEvents collector;
  collector.set_timeline_writer_uid(9999);
  ASSERT_OK(collector.Begin(&context));

  protos::gen::TracePacket packet;
  packet.set_trusted_uid(10200);  // An app, not traced_probes.
  packet.set_timestamp(kTimeA);
  auto* process = packet.mutable_process_tree()->add_processes();
  process->set_pid(kPid);
  process->set_uid(10146);
  auto buffer = packet.SerializeAsString();
  ASSERT_OK(collector.Collect(protos::pbzero::TracePacket::Decoder(buffer),
                              &context));
  ASSERT_OK(collector.End(&context));

  ASSERT_TRUE(context.timeline->empty());
}

}  // namespace perfetto::trace_redaction
