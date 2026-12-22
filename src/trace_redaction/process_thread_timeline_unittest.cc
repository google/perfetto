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

#include <array>
#include <cstdint>

#include "src/trace_redaction/process_thread_timeline.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_redaction {

namespace {

constexpr uint64_t kTimeA = 0;
constexpr uint64_t kTimeB = 10;
constexpr uint64_t kTimeC = 20;
constexpr uint64_t kTimeD = 30;
constexpr uint64_t kTimeE = 40;
constexpr uint64_t kTimeF = 50;
constexpr uint64_t kTimeG = 60;
constexpr uint64_t kTimeH = 70;

constexpr int32_t kPidA = 1;
constexpr int32_t kPidB = 2;
constexpr int32_t kPidC = 3;
constexpr int32_t kPidD = 4;

constexpr uint64_t kUidA = 97;
constexpr uint64_t kUidC = 99;

}  // namespace

// B        C        D   E   F        G        H
// *        *        *   *   *        *        *
// |----- PID B -----|   .   |----- PID B -----|
//          |--------- PID C ---------|
//          | <- PID D (no duration)
class ProcessThreadTimelineTest : public testing::Test {
 protected:
  void SetUp() {
    for (auto e : pid_b_events_) {
      timeline_.Append(e);
    }

    for (auto e : pid_c_events_) {
      timeline_.Append(e);
    }

    for (auto e : pid_d_events_) {
      timeline_.Append(e);
    }

    timeline_.Sort();
  }

  ProcessThreadTimeline::Event invalid_ = {};

  std::array<ProcessThreadTimeline::Event, 4> pid_b_events_ = {
      ProcessThreadTimeline::Event::Open(kTimeB, kPidB, kPidA, kUidA),
      ProcessThreadTimeline::Event::Close(kTimeD, kPidB),
      ProcessThreadTimeline::Event::Open(kTimeF, kPidB, kPidA, kUidA),
      ProcessThreadTimeline::Event::Close(kTimeH, kPidB),
  };

  std::array<ProcessThreadTimeline::Event, 2> pid_c_events_ = {
      ProcessThreadTimeline::Event::Open(kTimeC, kPidC, kPidA, kUidA),
      ProcessThreadTimeline::Event::Close(kTimeG, kPidC),
  };

  // A process with no duration.
  std::array<ProcessThreadTimeline::Event, 2> pid_d_events_{
      ProcessThreadTimeline::Event::Open(kTimeC, kPidD, kPidA, kUidA),
      ProcessThreadTimeline::Event::Close(kTimeC, kPidD),
  };

  ProcessThreadTimeline timeline_;
};

TEST_F(ProcessThreadTimelineTest, BeforeSpan) {
  ASSERT_EQ(timeline_.FindTaskLifecycle(kPidB, kTimeA), nullptr);
}

TEST_F(ProcessThreadTimelineTest, StartOfSpan) {
  const auto* lifecycle = timeline_.FindTaskLifecycle(kPidB, kTimeB);
  ASSERT_NE(lifecycle, nullptr);
  ASSERT_EQ(lifecycle->start, kTimeB);
  ASSERT_EQ(lifecycle->end, kTimeD);
  ASSERT_EQ(lifecycle->Uid(), kUidA);
}

TEST_F(ProcessThreadTimelineTest, DuringSpan) {
  const auto* lifecycle = timeline_.FindTaskLifecycle(kPidB, kTimeC);
  ASSERT_NE(lifecycle, nullptr);
  ASSERT_EQ(lifecycle->start, kTimeB);
  ASSERT_EQ(lifecycle->end, kTimeD);
}

TEST_F(ProcessThreadTimelineTest, EndOfSpan) {
  const auto* lifecycle = timeline_.FindTaskLifecycle(kPidB, kTimeD);
  ASSERT_NE(lifecycle, nullptr);
  ASSERT_EQ(lifecycle->start, kTimeB);
  ASSERT_EQ(lifecycle->end, kTimeD);
}

// Between a close and the next open, the pid is free (no active lifecycle).
TEST_F(ProcessThreadTimelineTest, AfterSpan) {
  ASSERT_EQ(timeline_.FindTaskLifecycle(kPidB, kTimeE), nullptr);
}

// When a pid is reused, the second span is a distinct TaskLifecycle.
TEST_F(ProcessThreadTimelineTest, StartOfSecondSpan) {
  const auto* first = timeline_.FindTaskLifecycle(kPidB, kTimeB);
  const auto* second = timeline_.FindTaskLifecycle(kPidB, kTimeF);
  ASSERT_NE(first, nullptr);
  ASSERT_NE(second, nullptr);
  ASSERT_NE(first, second);
  ASSERT_EQ(second->start, kTimeF);
  ASSERT_EQ(second->end, kTimeH);
}

TEST_F(ProcessThreadTimelineTest, CloseOfSecondSpan) {
  const auto* second = timeline_.FindTaskLifecycle(kPidB, kTimeH);
  ASSERT_NE(second, nullptr);
  ASSERT_EQ(second->start, kTimeF);
  ASSERT_EQ(second->end, kTimeH);
}

TEST_F(ProcessThreadTimelineTest, BeforeSpanWithZeroDuration) {
  ASSERT_EQ(timeline_.FindTaskLifecycle(kPidD, kTimeA), nullptr);
}

TEST_F(ProcessThreadTimelineTest, SpanWithZeroDuration) {
  const auto* lifecycle = timeline_.FindTaskLifecycle(kPidD, kTimeC);
  ASSERT_NE(lifecycle, nullptr);
  ASSERT_EQ(lifecycle->start, kTimeC);
}

// |----- UID A -----| |----- UID C -----|
//  |---- PID A ----|   |---- PID C ----|
//    |-- PID B --|
//
// NOTE: The notation above does not represent time, it represent relationship.
// For example, PID B is a child of PID A.
class ProcessThreadTimelineIsConnectedTest : public testing::Test {
 protected:
  void SetUp() {
    timeline_.Append(ProcessThreadTimeline::Event::Open(
        kTimeB, kPidA, ProcessThreadTimeline::Event::kUnknownPid, kUidA));
    timeline_.Append(ProcessThreadTimeline::Event::Open(kTimeB, kPidB, kPidA));
    timeline_.Append(ProcessThreadTimeline::Event::Open(
        kTimeB, kPidC, ProcessThreadTimeline::Event::kUnknownPid, kUidC));
    timeline_.Sort();
  }

  ProcessThreadTimeline timeline_;
};

// PID A is directly connected to UID A.
TEST_F(ProcessThreadTimelineIsConnectedTest, DirectPidAndUid) {
  ASSERT_TRUE(timeline_.PidConnectsToUid(kTimeB, kPidA, kUidA));
}

// PID B is indirectly connected to UID A through PID A.
TEST_F(ProcessThreadTimelineIsConnectedTest, IndirectPidAndUid) {
  ASSERT_TRUE(timeline_.PidConnectsToUid(kTimeB, kPidB, kUidA));
}

// UID A and UID C are valid packages. However, PID B is connected to UID A, not
// UID C.
TEST_F(ProcessThreadTimelineIsConnectedTest, NotConnectedToOtherUid) {
  ASSERT_FALSE(timeline_.PidConnectsToUid(kTimeB, kPidB, kUidC));
}

// PID D is not in the timeline, so it shouldn't be connected to anything.
TEST_F(ProcessThreadTimelineIsConnectedTest, MissingPid) {
  ASSERT_FALSE(timeline_.PidConnectsToUid(kTimeB, kPidD, kUidA));
}

// Even through there is a connection between PID A and UID A, the query is too
// soon (events are at TIME B, but the query is at TIME A).
TEST_F(ProcessThreadTimelineIsConnectedTest, PrematureDirectPidAndUid) {
  ASSERT_FALSE(timeline_.PidConnectsToUid(kTimeA, kPidA, kUidA));
}

TEST(ProcessThreadTimelineTest_Empty, EmptyTimeline) {
  ProcessThreadTimeline timeline;
  ASSERT_TRUE(timeline.empty());

  timeline.Append(ProcessThreadTimeline::Event::Open(0, 1, 2));
  ASSERT_FALSE(timeline.empty());
}

TEST(ProcessThreadTimelineBackdateTest, MovesFirstOpenToProcessStart) {
  ProcessThreadTimeline timeline;
  timeline.Append(ProcessThreadTimeline::Event::Open(300, 1, 0, 10146));
  timeline.BackdateFirstOpenEvents({{1, 50}});
  timeline.Sort();

  ASSERT_TRUE(timeline.PidConnectsToUid(60, 1, 10146));
  ASSERT_FALSE(timeline.PidConnectsToUid(40, 1, 10146));
}

TEST(ProcessThreadTimelineBackdateTest, MovesFirstOpenToZeroWithoutStart) {
  ProcessThreadTimeline timeline;
  timeline.Append(ProcessThreadTimeline::Event::Open(300, 2, 0, 10200));
  timeline.BackdateFirstOpenEvents({});
  timeline.Sort();

  ASSERT_TRUE(timeline.PidConnectsToUid(0, 2, 10200));
}

TEST(ProcessThreadTimelineBackdateTest, KeepsLaterOpenEvents) {
  ProcessThreadTimeline timeline;
  timeline.Append(ProcessThreadTimeline::Event::Open(300, 1, 0, 10146));
  timeline.Append(ProcessThreadTimeline::Event::Close(450, 1));
  timeline.Append(ProcessThreadTimeline::Event::Open(500, 1, 0, 10300));
  timeline.BackdateFirstOpenEvents({{1, 50}});
  timeline.Sort();

  // The pid was reused at 500; that open keeps its timestamp.
  ASSERT_TRUE(timeline.PidConnectsToUid(400, 1, 10146));
  ASSERT_TRUE(timeline.PidConnectsToUid(500, 1, 10300));
}

TEST(ProcessThreadTimelineBackdateTest, NeverMovesOpenForward) {
  ProcessThreadTimeline timeline;
  timeline.Append(ProcessThreadTimeline::Event::Open(300, 1, 0, 10146));
  timeline.BackdateFirstOpenEvents({{1, 400}});
  timeline.Sort();

  ASSERT_TRUE(timeline.PidConnectsToUid(300, 1, 10146));
}

// PROCESS INSTANCES

namespace {
using Event = ProcessThreadTimeline::Event;
constexpr uint64_t kAppUid = 10100;
constexpr uint64_t kOtherAppUid = 10200;

Event NewTask(uint64_t ts, int32_t pid, int32_t parent) {
  Event e = Event::Open(ts, pid, parent);
  e.source = Event::Source::kNewTask;
  return e;
}

Event ProcessTreeThread(uint64_t ts, int32_t tid, int32_t tgid) {
  Event e = Event::Open(ts, tid, tgid);
  e.source = Event::Source::kProcessTree;
  e.task_type = Event::TaskType::kThread;
  return e;
}
}  // namespace

TEST(TaskLifecycleApiTest, FindTaskLifecycleAcrossReuse) {
  ProcessThreadTimeline timeline;
  timeline.AppendProcessRecord(Event::Open(10, 500, 1, kAppUid), "a");
  timeline.Append(Event::Close(100, 500));
  timeline.Append(NewTask(200, 500, 1));
  timeline.Sort();

  const auto* first = timeline.FindTaskLifecycle(500, 50);
  ASSERT_NE(first, nullptr);
  EXPECT_EQ(first, timeline.FindTaskLifecycle(500, 100));
  // Between free and reuse there is no instance.
  EXPECT_EQ(timeline.FindTaskLifecycle(500, 150), nullptr);
  const auto* second = timeline.FindTaskLifecycle(500, 250);
  ASSERT_NE(second, nullptr);
  EXPECT_NE(second, first);
  EXPECT_EQ(timeline.FindTaskLifecycle(501, 50), nullptr);
}

TEST(TaskLifecycleApiTest, UidRecordedLaterAppliesToWholeInstance) {
  ProcessThreadTimeline timeline;
  timeline.Append(NewTask(50, 400, 2));
  timeline.AppendProcessRecord(Event::Open(5000, 400, 2, kAppUid), "app");
  timeline.Sort();
  EXPECT_EQ(timeline.FindTaskLifecycle(400, 40), nullptr);
  const auto* inst = timeline.FindTaskLifecycle(400, 60);
  ASSERT_NE(inst, nullptr);
  EXPECT_EQ(inst->Uid(), kAppUid);
  EXPECT_TRUE(timeline.PidConnectsToUid(60, 400, kAppUid));
  EXPECT_TRUE(timeline.PidConnectsToUid(9000, 400, kAppUid));
  EXPECT_FALSE(timeline.PidConnectsToUid(40, 400, kAppUid));
}

TEST(TaskLifecycleApiTest, PidReuseHasItsOwnUidAndName) {
  ProcessThreadTimeline timeline;
  timeline.AppendProcessRecord(Event::Open(10, 500, 1, kAppUid), "app");
  timeline.Append(Event::Close(100, 500));
  timeline.Append(NewTask(200, 500, 1));
  timeline.AppendProcessRecord(Event::Open(300, 500, 1, kOtherAppUid), "other");
  timeline.Sort();
  const auto* first = timeline.ProcessOf(500, 50);
  ASSERT_NE(first, nullptr);
  EXPECT_EQ(first->Uid(), kAppUid);
  EXPECT_EQ(first->Name(), "app");
  const auto* second = timeline.ProcessOf(500, 250);
  ASSERT_NE(second, nullptr);
  EXPECT_EQ(second->Uid(), kOtherAppUid);
  EXPECT_EQ(second->Name(), "other");
}

TEST(TaskLifecycleApiTest, ZygoteAndPreInitializedRecordsIgnored) {
  ProcessThreadTimeline timeline;
  timeline.Append(NewTask(50, 400, 2));
  timeline.AppendProcessRecord(Event::Open(60, 400, 2, 0), "zygote64");
  timeline.AppendProcessRecord(Event::Open(70, 400, 2, 12345),
                               "<pre-initialized>");
  timeline.AppendProcessRecord(Event::Open(80, 400, 2, kAppUid), "app");
  timeline.Sort();
  const auto* inst = timeline.ProcessOf(400, 65);
  ASSERT_NE(inst, nullptr);
  EXPECT_EQ(inst->Uid(), kAppUid);
  EXPECT_EQ(inst->Name(), "app");
}

TEST(TaskLifecycleApiTest, ZygoteOnlyInstanceHasNoUid) {
  ProcessThreadTimeline timeline;
  timeline.AppendProcessRecord(Event::Open(10, 2, 1, 0), "zygote");
  timeline.Sort();
  const auto* inst = timeline.ProcessOf(2, 20);
  ASSERT_NE(inst, nullptr);
  EXPECT_EQ(inst->pid, 2);
  EXPECT_FALSE(inst->Uid().has_value());
  EXPECT_TRUE(inst->Name().empty());
}

TEST(TaskLifecycleApiTest, UsapSpecializationIgnored) {
  ProcessThreadTimeline timeline;
  timeline.AppendProcessRecord(Event::Open(10, 401, 2, 0), "usap64");
  timeline.AppendProcessRecord(Event::Open(80, 401, 2, kAppUid), "app");
  timeline.Sort();
  const auto* inst = timeline.ProcessOf(401, 20);
  ASSERT_NE(inst, nullptr);
  EXPECT_EQ(inst->Uid(), kAppUid);
  EXPECT_EQ(inst->Name(), "app");
}

TEST(TaskLifecycleApiTest, RootProcessNotTreatedAsZygote) {
  ProcessThreadTimeline timeline;
  timeline.AppendProcessRecord(Event::Open(10, 300, 1, 0), "vold");
  timeline.Sort();
  const auto* inst = timeline.ProcessOf(300, 20);
  ASSERT_NE(inst, nullptr);
  EXPECT_EQ(inst->Uid(), 0u);
  EXPECT_EQ(inst->Name(), "vold");
  EXPECT_TRUE(timeline.PidConnectsToUid(20, 300, 0));
}

TEST(TaskLifecycleApiTest, ProcessOfResolvesThreadsToTaskLifecycle) {
  ProcessThreadTimeline timeline;
  timeline.AppendProcessRecord(Event::Open(0, 100, 1, kAppUid), "app");
  timeline.AppendProcessRecord(Event::Open(0, 200, 1, 1000), "system_server");
  timeline.Append(Event::Open(0, 101, 100));  // Thread record.
  timeline.Append(NewTask(10, 102, 101));     // Created by thread 101.
  timeline.Append(NewTask(10, 300, 200));     // Child process, no record.
  timeline.Sort();

  const auto* p100 = timeline.ProcessOf(100, 20);
  const auto* p200 = timeline.ProcessOf(200, 20);
  ASSERT_NE(p100, nullptr);
  ASSERT_NE(p200, nullptr);
  EXPECT_EQ(p100->pid, 100);
  EXPECT_EQ(timeline.ProcessOf(101, 20), p100);
  EXPECT_EQ(timeline.ProcessOf(102, 20), p100);
  // Without its own process record, a forked process resolves to its parent.
  EXPECT_EQ(timeline.ProcessOf(300, 20), p200);
  EXPECT_EQ(timeline.ProcessOf(999, 20), nullptr);
  EXPECT_EQ(timeline.ProcessOf(102, 5), nullptr);  // Before newtask.
}

TEST(TaskLifecycleApiTest, ProcessTreeThreadOverridesNewTaskSpawner) {
  ProcessThreadTimeline timeline;
  timeline.AppendProcessRecord(Event::Open(0, 100, 1, kAppUid), "app");
  timeline.AppendProcessRecord(Event::Open(0, 200, 1, kOtherAppUid), "other");
  // Worker thread 101 in process 100 spawns thread 102 at t=10.
  timeline.Append(ProcessTreeThread(0, 101, 100));
  timeline.Append(NewTask(10, 102, 101));
  // Later ProcessTree::Thread supplies thread 102's authoritative tgid (100).
  timeline.Append(ProcessTreeThread(20, 102, 100));
  // Spawner thread 101 exits at t=30 and its tid is reused by process 200.
  timeline.Append(Event::Close(30, 101));
  timeline.Append(NewTask(35, 101, 200));
  timeline.Append(ProcessTreeThread(36, 101, 200));
  timeline.Sort();

  const auto* p100 = timeline.ProcessOf(100, 40);
  ASSERT_NE(p100, nullptr);
  // Thread 102 resolves directly to process 100 both before the ProcessTree
  // snapshot and after its spawner exits / gets reused.
  EXPECT_EQ(timeline.ProcessOf(102, 15), p100);
  EXPECT_EQ(timeline.ProcessOf(102, 40), p100);
  EXPECT_TRUE(timeline.PidConnectsToUid(40, 102, kAppUid));
  EXPECT_FALSE(timeline.PidConnectsToUid(40, 102, kOtherAppUid));
}

TEST(TaskLifecycleApiTest, NewTaskWithoutProcessTreeSurvivesSpawnerExit) {
  ProcessThreadTimeline timeline;
  timeline.AppendProcessRecord(Event::Open(0, 100, 1, kAppUid), "app");
  timeline.AppendProcessRecord(Event::Open(0, 200, 1, kOtherAppUid), "other");
  // Worker thread 101 spawns thread 102 at t=10; thread 102 never gets a
  // ProcessTree::Thread snapshot.
  timeline.Append(ProcessTreeThread(0, 101, 100));
  timeline.Append(NewTask(10, 102, 101));
  // Spawner thread 101 exits at t=30 and is reused by process 200 at t=35.
  timeline.Append(Event::Close(30, 101));
  timeline.Append(NewTask(35, 101, 200));
  timeline.Append(ProcessTreeThread(36, 101, 200));
  // Process 100 itself exits at t=50 and its pid is reused by kOtherAppUid at
  // t=55.
  timeline.Append(Event::Close(50, 100));
  timeline.Append(NewTask(55, 100, 1));
  timeline.AppendProcessRecord(Event::Open(56, 100, 1, kOtherAppUid), "reused");
  timeline.Sort();

  const auto* p100 = timeline.ProcessOf(100, 40);
  ASSERT_NE(p100, nullptr);
  // Walking via creation-time spawner resolves thread 102 to process 100 even
  // after spawner 101 exited and was reused.
  EXPECT_EQ(timeline.ProcessOf(102, 40), p100);
  EXPECT_TRUE(timeline.PidConnectsToUid(40, 102, kAppUid));
  EXPECT_FALSE(timeline.PidConnectsToUid(40, 102, kOtherAppUid));
  // Once owning process 100 exits (even if pid 100 is reused by another app),
  // ProcessOf fails closed instead of attributing thread 102 to the new owner.
  EXPECT_EQ(timeline.ProcessOf(102, 60), nullptr);
  EXPECT_FALSE(timeline.PidConnectsToUid(60, 102, kOtherAppUid));
}

}  // namespace perfetto::trace_redaction
