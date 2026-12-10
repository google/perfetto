/*
 * Copyright (C) 2020 The Android Open Source Project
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

#include "src/trace_processor/importers/common/flow_tracker.h"
#include "src/trace_processor/importers/common/args_translation_table.h"
#include "src/trace_processor/importers/common/global_stats_tracker.h"
#include "src/trace_processor/importers/common/machine_tracker.h"
#include "src/trace_processor/importers/common/slice_tracker.h"
#include "src/trace_processor/importers/common/slice_translation_table.h"
#include "src/trace_processor/importers/common/stats_tracker.h"
#include "src/trace_processor/storage/stats.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/flow_tables_py.h"
#include "src/trace_processor/types/trace_processor_context.h"
#include "test/gtest_and_gmock.h"

namespace perfetto {
namespace trace_processor {
namespace {

using ::testing::Eq;

class FlowTrackerTest : public ::testing::Test {
 public:
  FlowTrackerTest() {
    context_.storage = std::make_unique<TraceStorage>();
    context_.global_stats_tracker =
        std::make_unique<GlobalStatsTracker>(context_.storage.get());
    context_.trace_state =
        TraceProcessorContextPtr<TraceProcessorContext::TraceState>::MakeRoot(
            TraceProcessorContext::TraceState{TraceId{0}});
    context_.machine_tracker =
        std::make_unique<MachineTracker>(&context_, kDefaultMachineId);
    context_.stats_tracker = std::make_unique<StatsTracker>(&context_);
    context_.args_translation_table =
        std::make_unique<ArgsTranslationTable>(context_.storage.get());
    context_.slice_translation_table =
        std::make_unique<SliceTranslationTable>(context_.storage.get());
    context_.slice_tracker = std::make_unique<SliceTracker>(&context_);
  }

 protected:
  TraceProcessorContext context_;
};

TEST_F(FlowTrackerTest, SingleFlowEventExplicitInSliceBinding) {
  auto& slice_tracker = context_.slice_tracker;
  FlowTracker tracker(&context_);
  slice_tracker->SetOnSliceBeginCallback(
      [&tracker](TrackId track_id, SliceId slice_id) {
        tracker.ClosePendingEventsOnTrack(track_id, slice_id);
      });

  FlowId flow_id = 1;
  TrackId track_1(1);
  TrackId track_2(2);

  slice_tracker->Begin(100, track_1, StringId::Raw(1), StringId::Raw(1));
  SliceId out_slice_id =
      slice_tracker->MaybeCloseStackAndGetTopmostSlice(track_1, 100).value();
  tracker.Begin(100, track_1, flow_id);
  slice_tracker->End(120, track_1, StringId::Raw(1), StringId::Raw(1));

  slice_tracker->Begin(140, track_2, StringId::Raw(2), StringId::Raw(2));
  SliceId in_slice_id =
      slice_tracker->MaybeCloseStackAndGetTopmostSlice(track_2, 140).value();
  tracker.End(140, track_2, flow_id, /* bind_enclosing = */ true,
              /* close_flow = */ false);
  slice_tracker->End(160, track_2, StringId::Raw(2), StringId::Raw(2));

  const auto& flows = context_.storage->flow_table();
  EXPECT_EQ(flows.row_count(), 1u);

  auto f = flows[0];
  EXPECT_EQ(f.slice_out(), out_slice_id);
  EXPECT_EQ(f.slice_in(), in_slice_id);
}

TEST_F(FlowTrackerTest, SingleFlowEventWaitForNextSlice) {
  auto& slice_tracker = context_.slice_tracker;
  FlowTracker tracker(&context_);
  slice_tracker->SetOnSliceBeginCallback(
      [&tracker](TrackId track_id, SliceId slice_id) {
        tracker.ClosePendingEventsOnTrack(track_id, slice_id);
      });

  FlowId flow_id = 1;
  TrackId track_1(1);
  TrackId track_2(2);

  slice_tracker->Begin(100, track_1, StringId::Raw(1), StringId::Raw(1));
  SliceId out_slice_id =
      slice_tracker->MaybeCloseStackAndGetTopmostSlice(track_1, 100).value();
  tracker.Begin(100, track_1, flow_id);
  slice_tracker->End(120, track_1, StringId::Raw(1), StringId::Raw(1));

  tracker.End(130, track_2, flow_id, /* bind_enclosing = */ false,
              /* close_flow = */ false);

  const auto& flows = context_.storage->flow_table();

  EXPECT_EQ(flows.row_count(), 0u);

  slice_tracker->Begin(140, track_2, StringId::Raw(2), StringId::Raw(2));
  SliceId in_slice_id =
      slice_tracker->MaybeCloseStackAndGetTopmostSlice(track_2, 140).value();
  slice_tracker->End(160, track_2, StringId::Raw(2), StringId::Raw(2));

  EXPECT_EQ(flows.row_count(), 1u);

  auto f = flows[0];
  EXPECT_EQ(f.slice_out(), out_slice_id);
  EXPECT_EQ(f.slice_in(), in_slice_id);
}

TEST_F(FlowTrackerTest, SingleFlowEventWaitForNextSliceScoped) {
  auto& slice_tracker = context_.slice_tracker;
  FlowTracker tracker(&context_);
  slice_tracker->SetOnSliceBeginCallback(
      [&tracker](TrackId track_id, SliceId slice_id) {
        tracker.ClosePendingEventsOnTrack(track_id, slice_id);
      });

  FlowId flow_id = 1;
  TrackId track_1(1);
  TrackId track_2(2);

  slice_tracker->Begin(100, track_1, StringId::Raw(1), StringId::Raw(1));
  SliceId out_slice_id =
      slice_tracker->MaybeCloseStackAndGetTopmostSlice(track_1, 100).value();
  tracker.Begin(100, track_1, flow_id);
  slice_tracker->End(120, track_1, StringId::Raw(1), StringId::Raw(1));

  tracker.End(130, track_2, flow_id, /* bind_enclosing = */ false,
              /* close_flow = */ false);

  const auto& flows = context_.storage->flow_table();

  EXPECT_EQ(flows.row_count(), 0u);

  slice_tracker->Scoped(140, track_2, StringId::Raw(2), StringId::Raw(2), 100);
  SliceId in_slice_id =
      slice_tracker->MaybeCloseStackAndGetTopmostSlice(track_2, 140).value();

  EXPECT_EQ(flows.row_count(), 1u);

  auto f = flows[0];
  EXPECT_EQ(f.slice_out(), out_slice_id);
  EXPECT_EQ(f.slice_in(), in_slice_id);
}

TEST_F(FlowTrackerTest, TwoFlowEventsWaitForNextSlice) {
  auto& slice_tracker = context_.slice_tracker;
  FlowTracker tracker(&context_);
  slice_tracker->SetOnSliceBeginCallback(
      [&tracker](TrackId track_id, SliceId slice_id) {
        tracker.ClosePendingEventsOnTrack(track_id, slice_id);
      });

  FlowId flow1_id = 1;
  FlowId flow2_id = 2;
  TrackId track_1(1);
  TrackId track_2(2);

  // begin flow1 in enclosing slice1
  slice_tracker->Begin(100, track_1, StringId::Raw(1), StringId::Raw(1));
  SliceId out_slice1_id =
      slice_tracker->MaybeCloseStackAndGetTopmostSlice(track_1, 100).value();
  tracker.Begin(100, track_1, flow1_id);
  tracker.End(110, track_2, flow1_id, /* bind_enclosing = */ false,
              /* close_flow = */ false);
  slice_tracker->End(120, track_1, StringId::Raw(1), StringId::Raw(1));

  // begin flow2 in enclosing slice2
  slice_tracker->Begin(130, track_1, StringId::Raw(2), StringId::Raw(2));
  SliceId out_slice2_id =
      slice_tracker->MaybeCloseStackAndGetTopmostSlice(track_1, 130).value();
  tracker.Begin(130, track_1, flow2_id);
  tracker.End(135, track_2, flow2_id, /* bind_enclosing = */ false,
              /* close_flow = */ false);
  slice_tracker->End(140, track_1, StringId::Raw(2), StringId::Raw(2));

  const auto& flows = context_.storage->flow_table();

  EXPECT_EQ(flows.row_count(), 0u);

  // close all pending flows
  slice_tracker->Begin(160, track_2, StringId::Raw(3), StringId::Raw(3));
  SliceId in_slice_id =
      slice_tracker->MaybeCloseStackAndGetTopmostSlice(track_2, 160).value();
  slice_tracker->End(170, track_2, StringId::Raw(3), StringId::Raw(3));

  EXPECT_EQ(flows.row_count(), 2u);

  auto f = flows[0];
  EXPECT_EQ(f.slice_out(), out_slice1_id);
  EXPECT_EQ(f.slice_in(), in_slice_id);

  f = flows[1];
  EXPECT_EQ(f.slice_out(), out_slice2_id);
  EXPECT_EQ(f.slice_in(), in_slice_id);
}

TEST_F(FlowTrackerTest, TwoFlowEventsSliceInSlice) {
  auto& slice_tracker = context_.slice_tracker;
  FlowTracker tracker(&context_);
  slice_tracker->SetOnSliceBeginCallback(
      [&tracker](TrackId track_id, SliceId slice_id) {
        tracker.ClosePendingEventsOnTrack(track_id, slice_id);
      });

  FlowId flow1_id = 1;
  FlowId flow2_id = 2;
  TrackId track_1(1);
  TrackId track_2(2);

  // start two nested slices
  slice_tracker->Begin(100, track_1, StringId::Raw(1), StringId::Raw(1));
  SliceId out_slice1_id =
      slice_tracker->MaybeCloseStackAndGetTopmostSlice(track_1, 100).value();
  slice_tracker->Begin(120, track_1, StringId::Raw(2), StringId::Raw(2));
  SliceId out_slice2_id =
      slice_tracker->MaybeCloseStackAndGetTopmostSlice(track_1, 120).value();

  tracker.Begin(120, track_1, flow1_id);

  slice_tracker->End(140, track_1, StringId::Raw(2), StringId::Raw(2));

  tracker.Begin(140, track_1, flow2_id);

  slice_tracker->End(150, track_1, StringId::Raw(1), StringId::Raw(1));

  slice_tracker->Begin(160, track_2, StringId::Raw(3), StringId::Raw(3));
  SliceId in_slice_id =
      slice_tracker->MaybeCloseStackAndGetTopmostSlice(track_2, 160).value();

  tracker.End(160, track_2, flow1_id, /* bind_enclosing = */ true,
              /* close_flow = */ false);
  tracker.End(160, track_2, flow2_id, /* bind_enclosing = */ true,
              /* close_flow = */ false);

  slice_tracker->End(170, track_2, StringId::Raw(3), StringId::Raw(3));

  const auto& flows = context_.storage->flow_table();
  EXPECT_EQ(flows.row_count(), 2u);

  auto f = flows[0];
  EXPECT_EQ(f.slice_out(), out_slice2_id);
  EXPECT_EQ(f.slice_in(), in_slice_id);

  f = flows[1];
  EXPECT_EQ(f.slice_out(), out_slice1_id);
  EXPECT_EQ(f.slice_in(), in_slice_id);
}

TEST_F(FlowTrackerTest, FlowEventsWithStep) {
  auto& slice_tracker = context_.slice_tracker;
  FlowTracker tracker(&context_);
  slice_tracker->SetOnSliceBeginCallback(
      [&tracker](TrackId track_id, SliceId slice_id) {
        tracker.ClosePendingEventsOnTrack(track_id, slice_id);
      });

  FlowId flow_id = 1;
  TrackId track_1(1);
  TrackId track_2(2);

  // flow begin inside slice1 on track1
  slice_tracker->Begin(100, track_1, StringId::Raw(1), StringId::Raw(1));
  SliceId out_slice1_id =
      slice_tracker->MaybeCloseStackAndGetTopmostSlice(track_1, 100).value();
  tracker.Begin(100, track_1, flow_id);
  slice_tracker->End(140, track_1, StringId::Raw(1), StringId::Raw(1));

  // flow step inside slice2 on track2
  slice_tracker->Begin(160, track_2, StringId::Raw(2), StringId::Raw(2));
  SliceId inout_slice2_id =
      slice_tracker->MaybeCloseStackAndGetTopmostSlice(track_2, 160).value();
  tracker.Step(160, track_2, flow_id);
  slice_tracker->End(170, track_2, StringId::Raw(2), StringId::Raw(2));

  // flow end inside slice3 on track3
  slice_tracker->Begin(180, track_1, StringId::Raw(3), StringId::Raw(3));
  SliceId in_slice_id =
      slice_tracker->MaybeCloseStackAndGetTopmostSlice(track_1, 180).value();
  tracker.End(180, track_1, flow_id, /* bind_enclosing = */ true,
              /* close_flow = */ false);
  slice_tracker->End(190, track_1, StringId::Raw(3), StringId::Raw(3));

  const auto& flows = context_.storage->flow_table();
  EXPECT_EQ(flows.row_count(), 2u);

  auto f = flows[0];
  EXPECT_EQ(f.slice_out(), out_slice1_id);
  EXPECT_EQ(f.slice_in(), inout_slice2_id);

  f = flows[1];
  EXPECT_EQ(f.slice_out(), inout_slice2_id);
  EXPECT_EQ(f.slice_in(), in_slice_id);
}

TEST_F(FlowTrackerTest, FlowDirectionCorrectedByTimestamp) {
  auto& slice_tracker = context_.slice_tracker;
  FlowTracker tracker(&context_);
  slice_tracker->SetOnSliceBeginCallback(
      [&tracker](TrackId track_id, SliceId slice_id) {
        tracker.ClosePendingEventsOnTrack(track_id, slice_id);
      });

  FlowId flow_id = 1;
  TrackId track_1(1);
  TrackId track_2(2);

  // Create first slice (ts=200) and begin flow from it
  slice_tracker->Begin(200, track_1, StringId::Raw(1), StringId::Raw(1));
  SliceId first_slice_id =
      slice_tracker->MaybeCloseStackAndGetTopmostSlice(track_1, 200).value();
  tracker.Begin(200, track_1, flow_id);
  slice_tracker->End(220, track_1, StringId::Raw(1), StringId::Raw(1));

  // Create second slice (ts=100) and step flow to it
  // This tests the scenario where Step() gets called with earlier timestamp
  slice_tracker->Begin(100, track_2, StringId::Raw(2), StringId::Raw(2));
  SliceId second_slice_id =
      slice_tracker->MaybeCloseStackAndGetTopmostSlice(track_2, 100).value();
  tracker.Step(100, track_2, flow_id);
  slice_tracker->End(120, track_2, StringId::Raw(2), StringId::Raw(2));

  // End flow in another slice (ts=300)
  slice_tracker->Begin(300, track_1, StringId::Raw(3), StringId::Raw(3));
  SliceId third_slice_id =
      slice_tracker->MaybeCloseStackAndGetTopmostSlice(track_1, 300).value();
  tracker.End(300, track_1, flow_id, /* bind_enclosing = */ true,
              /* close_flow = */ true);
  slice_tracker->End(320, track_1, StringId::Raw(3), StringId::Raw(3));

  const auto& flows = context_.storage->flow_table();
  EXPECT_EQ(flows.row_count(), 2u);

  // First flow should go from second_slice (ts=100) to first_slice (ts=200)
  // because flow direction is corrected by timestamp (100 -> 200)
  auto f = flows[0];
  EXPECT_EQ(f.slice_out(), second_slice_id);  // Earlier timestamp (100)
  EXPECT_EQ(f.slice_in(), first_slice_id);    // Later timestamp (200)

  // Second flow should go from second_slice (ts=100) to third_slice (ts=300)
  f = flows[1];
  EXPECT_EQ(f.slice_out(), second_slice_id);  // Earlier timestamp (100)
  EXPECT_EQ(f.slice_in(), third_slice_id);    // Later timestamp (300)
}

TEST_F(FlowTrackerTest, FlowEventsSkipEndedScopedAndInstantChildren) {
  auto& slice_tracker = context_.slice_tracker;
  FlowTracker tracker(&context_);

  FlowId flow_id = 1;
  TrackId track_1(1);
  TrackId track_2(2);

  // Multi-level skipping: Scoped parent on track_1 with Scoped child [110,
  // 140) and instant grandchild nested inside it at 120. Both remain on the
  // stack when Begin runs at 150.
  SliceId parent_1 =
      slice_tracker
          ->Scoped(100, track_1, StringId::Raw(1), StringId::Raw(1), 100)
          .value();
  slice_tracker->Scoped(110, track_1, StringId::Raw(2), StringId::Raw(2), 30);
  slice_tracker->Scoped(120, track_1, StringId::Raw(3), StringId::Raw(3), 0);
  tracker.Begin(150, track_1, flow_id);

  // Single ended Scoped child on track_2 (no instant).
  SliceId parent_2 =
      slice_tracker
          ->Scoped(160, track_2, StringId::Raw(4), StringId::Raw(4), 100)
          .value();
  slice_tracker->Scoped(170, track_2, StringId::Raw(5), StringId::Raw(5), 10);
  tracker.Step(200, track_2, flow_id);

  // Begin parent on track_1 with an earlier instant child.
  SliceId parent_3 =
      slice_tracker->Begin(300, track_1, StringId::Raw(6), StringId::Raw(6))
          .value();
  slice_tracker->Scoped(310, track_1, StringId::Raw(7), StringId::Raw(7), 0);
  tracker.End(330, track_1, flow_id, /* bind_enclosing = */ true,
              /* close_flow = */ true);
  slice_tracker->End(350, track_1, StringId::Raw(6), StringId::Raw(6));

  const auto& flows = context_.storage->flow_table();
  ASSERT_EQ(flows.row_count(), 2u);
  EXPECT_EQ(flows[0].slice_out(), parent_1);
  EXPECT_EQ(flows[0].slice_in(), parent_2);
  EXPECT_EQ(flows[1].slice_out(), parent_2);
  EXPECT_EQ(flows[1].slice_in(), parent_3);
}

TEST_F(FlowTrackerTest, FlowEventAfterAllSlicesEndedRecordsNoEnclosingSlice) {
  auto& slice_tracker = context_.slice_tracker;
  FlowTracker tracker(&context_);

  constexpr TrackId track_1(1);
  constexpr TrackId track_2(2);
  slice_tracker->Scoped(100, track_1, StringId::Raw(1), StringId::Raw(1), 20);
  tracker.Begin(120, track_1, /*flow_id=*/1);
  EXPECT_FALSE(tracker.IsActive(1));

  // When End(..., bind_enclosing=true) finds no open slice at ts:
  // close_flow=false keeps the flow active; close_flow=true erases it.
  slice_tracker->Scoped(200, track_1, StringId::Raw(2), StringId::Raw(2), 50);
  tracker.Begin(210, track_1, /*flow_id=*/2);
  EXPECT_TRUE(tracker.IsActive(2));

  slice_tracker->Scoped(215, track_2, StringId::Raw(3), StringId::Raw(3), 10);
  tracker.Step(225, track_2, /*flow_id=*/2);
  EXPECT_TRUE(tracker.IsActive(2));

  tracker.End(225, track_2, /*flow_id=*/2, /* bind_enclosing = */ true,
              /* close_flow = */ false);
  EXPECT_TRUE(tracker.IsActive(2));

  tracker.End(225, track_2, /*flow_id=*/2, /* bind_enclosing = */ true,
              /* close_flow = */ true);
  EXPECT_FALSE(tracker.IsActive(2));

  EXPECT_EQ(context_.storage->flow_table().row_count(), 0u);
  EXPECT_EQ(context_.stats_tracker->GetStats(stats::flow_no_enclosing_slice),
            4);
}

TEST_F(FlowTrackerTest, PendingEndWithoutStartRecordsStat) {
  auto& slice_tracker = context_.slice_tracker;
  FlowTracker tracker(&context_);
  slice_tracker->SetOnSliceBeginCallback(
      [&tracker](TrackId track_id, SliceId slice_id) {
        tracker.ClosePendingEventsOnTrack(track_id, slice_id);
      });

  constexpr TrackId track_1(1);
  constexpr TrackId track_2(2);

  // Begin arrives after track_1's slice has already ended -> no flow started.
  slice_tracker->Scoped(100, track_1, StringId::Raw(1), StringId::Raw(1), 20);
  tracker.Begin(130, track_1, /*flow_id=*/1);
  EXPECT_FALSE(tracker.IsActive(1));

  // Start a second, valid flow on an open slice on track_1.
  SliceId valid_out =
      slice_tracker
          ->Scoped(135, track_1, StringId::Raw(2), StringId::Raw(2), 20)
          .value();
  tracker.Begin(136, track_1, /*flow_id=*/2);
  EXPECT_TRUE(tracker.IsActive(2));

  // Queue pending Ends on track_2 (unmatched flow 1, then valid flow 2),
  // then start the next slice on track_2.
  tracker.End(140, track_2, /*flow_id=*/1, /* bind_enclosing = */ false,
              /* close_flow = */ false);
  tracker.End(141, track_2, /*flow_id=*/2, /* bind_enclosing = */ false,
              /* close_flow = */ false);
  SliceId valid_in =
      slice_tracker->Begin(150, track_2, StringId::Raw(3), StringId::Raw(3))
          .value();

  const auto& flows = context_.storage->flow_table();
  ASSERT_EQ(flows.row_count(), 1u);
  EXPECT_EQ(flows[0].slice_out(), valid_out);
  EXPECT_EQ(flows[0].slice_in(), valid_in);
  EXPECT_FALSE(tracker.IsActive(1));
  EXPECT_TRUE(tracker.IsActive(2));
  EXPECT_EQ(context_.stats_tracker->GetStats(stats::flow_no_enclosing_slice),
            1);
  EXPECT_EQ(context_.stats_tracker->GetStats(stats::flow_end_without_start), 1);
}

}  // namespace
}  // namespace trace_processor
}  // namespace perfetto
