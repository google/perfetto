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

#include "src/trace_processor/importers/common/track_tracker.h"

#include <cstdint>
#include <optional>

#include "perfetto/trace_processor/basic_types.h"
#include "src/trace_processor/importers/common/packet_source.h"
#include "src/trace_processor/sorter/trace_sorter.h"
#include "src/trace_processor/types/trace_processor_context.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor {
namespace {

// Claims: contexts forked like a real multi-trace import, all on machine 0.
class TrackTrackerClaimTest : public ::testing::Test {
 public:
  TrackTrackerClaimTest() {
    // A real multi-trace load is always in full sort; forking a second trace
    // onto a machine requires it.
    root_.sorter->SetSortingMode(TraceSorter::SortingMode::kFullSort);
  }

 protected:
  TraceProcessorContext* Fork(uint32_t trace) {
    return root_.ForkContextForTrace(TraceId(trace), /*raw_machine_id=*/0);
  }

  TraceProcessorContext root_ =
      TraceProcessorContext::CreateRootContext(Config());
};

constexpr TrackId kTrack{5};

// With several traces on a machine, a claiming write that can't be placed in
// its trace's window is dropped and stores no claim. Correct plumbing never
// gets here; these guard against a sink or tokenizer that was missed.
TEST_F(TrackTrackerClaimTest, ClaimFailsClosed) {
  TrackTracker* a = Fork(0)->track_tracker.get();
  TrackTracker* b = Fork(1)->track_tracker.get();
  a->OnPacketTokenized(PacketSource::kFtrace, 10);
  a->OnPacketTokenized(PacketSource::kFtrace, 95);
  b->OnPacketTokenized(PacketSource::kFtrace, 60);
  // What the tokenize->parse boundary decides for this machine.
  a->SetMultiTrace(true);
  b->SetMultiTrace(true);

  // No active source: a write outside dispatch.
  EXPECT_EQ(a->ClaimTrack(kTrack, 10), std::nullopt);
  EXPECT_EQ(a->FindClaimForTesting(kTrack), nullptr);

  // A source that tokenized nothing in this trace.
  {
    TrackTracker::ScopedActiveSource src(a, PacketSource::kTrackEvent);
    EXPECT_EQ(a->ClaimTrack(kTrack, 10), std::nullopt);
    EXPECT_EQ(a->FindClaimForTesting(kTrack), nullptr);
  }

  // A write after the trace's own window for that source.
  {
    TrackTracker::ScopedActiveSource src(a, PacketSource::kFtrace);
    EXPECT_EQ(a->ClaimTrack(kTrack, 96), std::nullopt);
    EXPECT_EQ(a->FindClaimForTesting(kTrack), nullptr);
  }
}

// Tokenize-before-parse: a second trace may only join a machine in full sort,
// before any event was extracted.
TEST(TrackTrackerForkTest, SecondTraceOnMachineNeedsFullSort) {
  TraceProcessorContext root =
      TraceProcessorContext::CreateRootContext(Config());
  root.ForkContextForTrace(TraceId(0), 0);
  // The root sorter is still in kDefault.
  EXPECT_DEATH_IF_SUPPORTED(root.ForkContextForTrace(TraceId(1), 0), "");
  // A second machine is fine.
  EXPECT_NE(root.ForkContextForTrace(TraceId(1), 1), nullptr);
}

}  // namespace
}  // namespace perfetto::trace_processor
