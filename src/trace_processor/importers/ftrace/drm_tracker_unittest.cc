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

#include "src/trace_processor/importers/ftrace/drm_tracker.h"

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "perfetto/protozero/field.h"
#include "perfetto/protozero/scattered_heap_buffer.h"
#include "protos/perfetto/trace/ftrace/ftrace_event.pbzero.h"
#include "protos/perfetto/trace/ftrace/gpu_scheduler.pbzero.h"
#include "src/trace_processor/importers/common/args_tracker.h"
#include "src/trace_processor/importers/common/args_translation_table.h"
#include "src/trace_processor/importers/common/flow_tracker.h"
#include "src/trace_processor/importers/common/machine_tracker.h"
#include "src/trace_processor/importers/common/process_tracker.h"
#include "src/trace_processor/importers/common/slice_tracker.h"
#include "src/trace_processor/importers/common/slice_translation_table.h"
#include "src/trace_processor/importers/common/track_tracker.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/flow_tables_py.h"
#include "src/trace_processor/types/trace_processor_context.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor {
namespace {

using protos::pbzero::FtraceEvent;

class DrmTrackerTest : public ::testing::Test {
 public:
  DrmTrackerTest() {
    context_.storage = std::make_unique<TraceStorage>();
    context_.machine_tracker =
        std::make_unique<MachineTracker>(&context_, kDefaultMachineId);
    context_.args_tracker =
        std::make_unique<ArgsTracker>(context_.storage.get());
    context_.args_translation_table =
        std::make_unique<ArgsTranslationTable>(context_.storage.get());
    context_.slice_tracker = std::make_unique<SliceTracker>(&context_);
    context_.slice_translation_table =
        std::make_unique<SliceTranslationTable>(context_.storage.get());
    context_.process_tracker = std::make_unique<ProcessTracker>(&context_);
    context_.track_tracker = std::make_unique<TrackTracker>(&context_);
    context_.flow_tracker = std::make_unique<FlowTracker>(&context_);
    drm_tracker_ = std::make_unique<DrmTracker>(&context_);
  }

 protected:
  void ParseSchedJobQueue(int64_t ts,
                          uint32_t pid,
                          const std::string& ring_name,
                          uint64_t fence_context,
                          uint64_t fence_seqno) {
    protozero::HeapBuffered<protos::pbzero::DrmSchedJobQueueFtraceEvent> evt;
    evt->set_name(ring_name);
    evt->set_fence_context(fence_context);
    evt->set_fence_seqno(fence_seqno);
    std::vector<uint8_t> buf = evt.SerializeAsArray();
    drm_tracker_->ParseDrm(ts, FtraceEvent::kDrmSchedJobQueueFieldNumber, pid,
                           protozero::ConstBytes{buf.data(), buf.size()});
    // Poison the transient buffer before freeing it to ensure DrmTracker does
    // not retain pointers into packet memory.
    std::memset(buf.data(), 0xAA, buf.size());
  }

  void ParseSchedJobRun(int64_t ts,
                        uint32_t pid,
                        const std::string& ring_name,
                        uint64_t fence_context,
                        uint64_t fence_seqno) {
    protozero::HeapBuffered<protos::pbzero::DrmSchedJobRunFtraceEvent> evt;
    evt->set_name(ring_name);
    evt->set_fence_context(fence_context);
    evt->set_fence_seqno(fence_seqno);
    std::vector<uint8_t> buf = evt.SerializeAsArray();
    drm_tracker_->ParseDrm(ts, FtraceEvent::kDrmSchedJobRunFieldNumber, pid,
                           protozero::ConstBytes{buf.data(), buf.size()});
    std::memset(buf.data(), 0xBB, buf.size());
  }

  void ParseSchedJobDone(int64_t ts,
                         uint32_t pid,
                         uint64_t fence_context,
                         uint64_t fence_seqno) {
    protozero::HeapBuffered<protos::pbzero::DrmSchedJobDoneFtraceEvent> evt;
    evt->set_fence_context(fence_context);
    evt->set_fence_seqno(fence_seqno);
    std::vector<uint8_t> buf = evt.SerializeAsArray();
    drm_tracker_->ParseDrm(ts, FtraceEvent::kDrmSchedJobDoneFieldNumber, pid,
                           protozero::ConstBytes{buf.data(), buf.size()});
    std::memset(buf.data(), 0xCC, buf.size());
  }

  TraceProcessorContext context_;
  std::unique_ptr<DrmTracker> drm_tracker_;
};

// Regression test: ring names come from transient packet buffers (e.g.
// decompressed ftrace bundles) whose backing storage is freed after ParseDrm
// returns. Repeated lookups and map rehashes must not read freed ring names.
TEST_F(DrmTrackerTest, SchedRingNameLifetimeAcrossTransientBuffersAndRehash) {
  constexpr uint32_t kPid = 42;
  // Exceed the initial FlatHashMap load limit (768) to force rehashing while
  // jobs are in flight across many rings.
  constexpr uint32_t kNumRings = 900;

  int64_t ts = 1000;
  for (uint32_t i = 0; i < kNumRings; ++i) {
    std::string ring_name = "drm_sched_ring_name_" + std::to_string(i);
    ParseSchedJobQueue(ts, kPid, ring_name, /*fence_context=*/i + 1,
                       /*fence_seqno=*/1);
    ts += 10;
    ParseSchedJobRun(ts, kPid, ring_name, /*fence_context=*/i + 1,
                     /*fence_seqno=*/1);
    ts += 10;
  }

  // Re-lookup existing rings after rehash and complete all running jobs.
  for (uint32_t i = 0; i < kNumRings; ++i) {
    std::string ring_name = "drm_sched_ring_name_" + std::to_string(i);
    ParseSchedJobDone(ts, kPid, /*fence_context=*/i + 1, /*fence_seqno=*/1);
    ts += 10;
    ParseSchedJobRun(ts, kPid, ring_name, /*fence_context=*/i + 1,
                     /*fence_seqno=*/2);
    ts += 10;
    ParseSchedJobDone(ts, kPid, /*fence_context=*/i + 1, /*fence_seqno=*/2);
    ts += 10;
  }

  context_.slice_tracker->FlushPendingSlices();

  // 1 queue slice + 2 job slices per ring.
  EXPECT_EQ(context_.storage->slice_table().row_count(), kNumRings * 3u);
  // 1 thread track + kNumRings sched ring tracks.
  EXPECT_EQ(context_.storage->track_table().row_count(), kNumRings + 1u);
}

TEST_F(DrmTrackerTest, LegacySchedEventsTransientBuffers) {
  constexpr uint32_t kPid = 7;
  constexpr uint64_t kFence = 0x12345678ULL;
  constexpr uint64_t kJobId = 99;
  const std::string kRingName = "legacy_drm_sched_ring_long_name";

  {
    protozero::HeapBuffered<protos::pbzero::DrmSchedJobFtraceEvent> evt;
    evt->set_name(kRingName);
    evt->set_id(kJobId);
    evt->set_fence(kFence);
    std::vector<uint8_t> buf = evt.SerializeAsArray();
    drm_tracker_->ParseDrm(100, FtraceEvent::kDrmSchedJobFieldNumber, kPid,
                           protozero::ConstBytes{buf.data(), buf.size()});
    std::memset(buf.data(), 0xAA, buf.size());
  }
  {
    protozero::HeapBuffered<protos::pbzero::DrmRunJobFtraceEvent> evt;
    evt->set_name(kRingName);
    evt->set_id(kJobId);
    evt->set_fence(kFence);
    std::vector<uint8_t> buf = evt.SerializeAsArray();
    drm_tracker_->ParseDrm(200, FtraceEvent::kDrmRunJobFieldNumber, kPid,
                           protozero::ConstBytes{buf.data(), buf.size()});
    std::memset(buf.data(), 0xBB, buf.size());
  }
  {
    protozero::HeapBuffered<protos::pbzero::DrmSchedProcessJobFtraceEvent> evt;
    evt->set_fence(kFence);
    std::vector<uint8_t> buf = evt.SerializeAsArray();
    drm_tracker_->ParseDrm(300, FtraceEvent::kDrmSchedProcessJobFieldNumber,
                           kPid, protozero::ConstBytes{buf.data(), buf.size()});
    std::memset(buf.data(), 0xCC, buf.size());
  }

  context_.slice_tracker->FlushPendingSlices();

  // 1 queue slice + 1 job slice, linked by 1 flow.
  EXPECT_EQ(context_.storage->slice_table().row_count(), 2u);
  EXPECT_EQ(context_.storage->flow_table().row_count(), 1u);
}

}  // namespace
}  // namespace perfetto::trace_processor
