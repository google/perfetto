/*
 * Copyright (C) 2023 The Android Open Source Project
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

#include "src/trace_processor/importers/ftrace/ftrace_sched_event_tracker.h"
#include <cstdint>
#include <memory>
#include <optional>

#include "perfetto/base/logging.h"
#include "src/trace_processor/importers/common/args_tracker.h"
#include "src/trace_processor/importers/common/cpu_tracker.h"
#include "src/trace_processor/importers/common/event_tracker.h"
#include "src/trace_processor/importers/common/global_stats_tracker.h"
#include "src/trace_processor/importers/common/machine_tracker.h"
#include "src/trace_processor/importers/common/process_tracker.h"
#include "src/trace_processor/importers/common/sched_event_tracker.h"
#include "src/trace_processor/importers/common/stats_tracker.h"
#include "src/trace_processor/importers/common/thread_state_tracker.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "test/gtest_and_gmock.h"

namespace perfetto {
namespace trace_processor {
namespace {

using ::testing::_;
using ::testing::InSequence;

class SchedEventTrackerTest : public ::testing::Test {
 public:
  SchedEventTrackerTest() {
    context.storage = std::make_unique<TraceStorage>();
    context.global_stats_tracker =
        std::make_unique<GlobalStatsTracker>(context.storage.get());
    context.trace_state =
        TraceProcessorContextPtr<TraceProcessorContext::TraceState>::MakeRoot(
            TraceProcessorContext::TraceState{TraceId{0}});
    context.machine_tracker =
        std::make_unique<MachineTracker>(&context, kDefaultMachineId);
    context.stats_tracker = std::make_unique<StatsTracker>(&context);
    context.args_tracker = std::make_unique<ArgsTracker>(context.storage.get());
    context.event_tracker = std::make_unique<EventTracker>(&context);
    context.process_tracker = std::make_unique<ProcessTracker>(&context);
    context.cpu_tracker = std::make_unique<CpuTracker>(&context);
    context.sched_event_tracker = std::make_unique<SchedEventTracker>(&context);
    sched_tracker = FtraceSchedEventTracker::GetOrCreate(&context);
  }

 protected:
  TraceProcessorContext context;
  FtraceSchedEventTracker* sched_tracker;
};

TEST_F(SchedEventTrackerTest, InsertSecondSched) {
  uint32_t cpu = 3;
  int64_t timestamp = 100;
  uint32_t pid_1 = 2;
  int64_t prev_state = 32;
  static const char kCommProc1[] = "process1";
  static const char kCommProc2[] = "process2";
  uint32_t pid_2 = 4;
  int32_t prio = 1024;

  sched_tracker->PushSchedSwitch(cpu, timestamp, pid_1, kCommProc2, prio,
                                 prev_state, pid_2, kCommProc1, prio);
  ASSERT_EQ(context.storage->sched_slice_table().row_count(), 1ul);

  sched_tracker->PushSchedSwitch(cpu, timestamp + 1, pid_2, kCommProc1, prio,
                                 prev_state, pid_1, kCommProc2, prio);

  ASSERT_EQ(context.storage->sched_slice_table().row_count(), 2ul);

  const auto& sched = context.storage->sched_slice_table();
  ASSERT_EQ(sched[0].ts(), timestamp);
  ASSERT_EQ(context.storage->thread_table()[1].start_ts(), std::nullopt);

  auto name =
      context.storage->GetString(*context.storage->thread_table()[1].name());
  ASSERT_STREQ(name.c_str(), kCommProc1);
  ASSERT_EQ(context.storage->sched_slice_table()[0].utid(), 1u);
  ASSERT_EQ(context.storage->sched_slice_table()[0].dur(), 1);
}

TEST_F(SchedEventTrackerTest, InsertThirdSched_SameThread) {
  uint32_t cpu = 3;
  int64_t timestamp = 100;
  int64_t prev_state = 32;
  static const char kCommProc1[] = "process1";
  static const char kCommProc2[] = "process2";
  int32_t prio = 1024;

  sched_tracker->PushSchedSwitch(cpu, timestamp, /*prev_pid=*/4, kCommProc2,
                                 prio, prev_state,
                                 /*tid=*/2, kCommProc1, prio);
  ASSERT_EQ(context.storage->sched_slice_table().row_count(), 1u);

  sched_tracker->PushSchedSwitch(cpu, timestamp + 1, /*prev_pid=*/2, kCommProc1,
                                 prio, prev_state,
                                 /*tid=*/4, kCommProc2, prio);
  sched_tracker->PushSchedSwitch(cpu, timestamp + 11, /*prev_pid=*/4,
                                 kCommProc2, prio, prev_state,
                                 /*tid=*/2, kCommProc1, prio);
  sched_tracker->PushSchedSwitch(cpu, timestamp + 31, /*tid=*/2, kCommProc1,
                                 prio, prev_state,
                                 /*tid=*/4, kCommProc2, prio);
  ASSERT_EQ(context.storage->sched_slice_table().row_count(), 4ul);

  ASSERT_EQ(context.storage->sched_slice_table()[0].ts(), timestamp);
  ASSERT_EQ(context.storage->thread_table()[1].start_ts(), std::nullopt);
  ASSERT_EQ(context.storage->sched_slice_table()[0].dur(), 1u);
  ASSERT_EQ(context.storage->sched_slice_table()[1].dur(), 11u - 1u);
  ASSERT_EQ(context.storage->sched_slice_table()[2].dur(), 31u - 11u);
  ASSERT_EQ(context.storage->sched_slice_table()[0].utid(),
            context.storage->sched_slice_table()[2].utid());
}

TEST_F(SchedEventTrackerTest, UpdateThreadMatch) {
  uint32_t cpu = 3;
  int64_t timestamp = 100;
  int64_t prev_state = 32;
  static const char kCommProc1[] = "process1";
  static const char kCommProc2[] = "process2";
  int32_t prio = 1024;

  sched_tracker->PushSchedSwitch(cpu, timestamp, /*tid=*/1, kCommProc2, prio,
                                 prev_state,
                                 /*tid=*/4, kCommProc1, prio);
  sched_tracker->PushSchedSwitch(cpu, timestamp + 1, /*tid=*/4, kCommProc1,
                                 prio, prev_state,
                                 /*tid=*/1, kCommProc2, prio);

  context.process_tracker->GetOrCreateProcess(2);
  context.process_tracker->UpdateThread(4, 2);

  ASSERT_EQ(context.storage->thread_table()[1].tid(), 4u);
  ASSERT_EQ(context.storage->thread_table()[1].upid().value(), 1u);
  ASSERT_EQ(context.storage->process_table()[1].pid(), 2u);
  ASSERT_EQ(context.storage->process_table()[1].start_ts(), std::nullopt);
}

TEST_F(SchedEventTrackerTest, CompactSchedFirstEventClosesRunnable) {
  context.process_tracker->SetPidZeroIsUpidZeroIdleProcess();
  auto* ts_tracker = ThreadStateTracker::GetOrCreate(&context);
  auto utid = context.process_tracker->GetOrCreateThread(10);
  auto waker_utid = context.process_tracker->GetOrCreateThread(20);
  auto comm_id = context.storage->InternString("worker");

  ts_tracker->PushWakingEvent(100, utid, waker_utid);
  // First compact sched_switch on CPU 1 switches in pid 10 (prev_* unknown).
  sched_tracker->PushSchedSwitchCompact(1, 200, /*prev_state=*/0,
                                        /*next_pid=*/10, /*next_prio=*/120,
                                        comm_id, /*parse_only_into_raw=*/false);
  // Second compact sched_switch on CPU 1 puts pid 10 to sleep (S = 1).
  sched_tracker->PushSchedSwitchCompact(
      1, 300, /*prev_state=*/1, /*next_pid=*/0, /*next_prio=*/120,
      context.storage->InternString("swapper/1"),
      /*parse_only_into_raw=*/false);

  const auto& ts_table = context.storage->thread_state_table();
  ASSERT_EQ(ts_table.row_count(), 2u);
  EXPECT_EQ(ts_table[0].ts(), 100);
  EXPECT_EQ(ts_table[0].dur(), 100);
  EXPECT_STREQ(context.storage->GetString(ts_table[0].state()).c_str(), "R");
  EXPECT_EQ(ts_table[1].ts(), 300);
  EXPECT_EQ(ts_table[1].dur(), -1);
  EXPECT_STREQ(context.storage->GetString(ts_table[1].state()).c_str(), "S");
}

}  // namespace
}  // namespace trace_processor
}  // namespace perfetto
