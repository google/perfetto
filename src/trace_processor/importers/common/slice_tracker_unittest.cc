/*
 * Copyright (C) 2018 The Android Open Source Project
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

#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <ostream>
#include <tuple>
#include <vector>

#include "src/trace_processor/importers/common/args_tracker.h"
#include "src/trace_processor/importers/common/args_translation_table.h"
#include "src/trace_processor/importers/common/global_stats_tracker.h"
#include "src/trace_processor/importers/common/import_logs_tracker.h"
#include "src/trace_processor/importers/common/machine_tracker.h"
#include "src/trace_processor/importers/common/slice_tracker.h"
#include "src/trace_processor/importers/common/slice_translation_table.h"
#include "src/trace_processor/importers/common/stats_tracker.h"
#include "src/trace_processor/storage/stats.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/slice_tables_py.h"
#include "src/trace_processor/types/trace_processor_context.h"
#include "src/trace_processor/types/variadic.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor {
namespace {

using ::testing::ElementsAre;
using ::testing::Eq;

struct SliceInfo {
  int64_t start;
  int64_t duration;

  bool operator==(const SliceInfo& other) const {
    return std::tie(start, duration) == std::tie(other.start, other.duration);
  }
};

inline void PrintTo(const SliceInfo& info, ::std::ostream* os) {
  *os << "SliceInfo{" << info.start << ", " << info.duration << "}";
}

std::vector<SliceInfo> ToSliceInfo(const tables::SliceTable& slices) {
  std::vector<SliceInfo> infos;
  for (auto it = slices.IterateRows(); it; ++it) {
    infos.emplace_back(SliceInfo{it.ts(), it.dur()});
  }
  return infos;
}

class SliceTrackerTest : public ::testing::Test {
 public:
  SliceTrackerTest() {
    context_.storage = std::make_unique<TraceStorage>();
    context_.args_tracker =
        std::make_unique<ArgsTracker>(context_.storage.get());
    context_.global_stats_tracker =
        std::make_unique<GlobalStatsTracker>(context_.storage.get());
    context_.machine_tracker =
        std::make_unique<MachineTracker>(&context_, kDefaultMachineId);
    context_.args_translation_table =
        std::make_unique<ArgsTranslationTable>(context_.storage.get());
    context_.slice_translation_table =
        std::make_unique<SliceTranslationTable>(context_.storage.get());
    context_.trace_state =
        TraceProcessorContextPtr<TraceProcessorContext::TraceState>::MakeRoot(
            TraceProcessorContext::TraceState{TraceId{0}});
    context_.stats_tracker = std::make_unique<StatsTracker>(&context_);
    context_.import_logs_tracker = std::make_unique<ImportLogsTracker>(
        &context_, tables::TraceFileTable::Id{0});
  }

 protected:
  TraceProcessorContext context_;
};

TEST_F(SliceTrackerTest, OneSliceDetailed) {
  SliceTracker tracker(&context_);

  constexpr TrackId track{22u};
  tracker.Begin(2 /*ts*/, track, kNullStringId /*cat*/,
                StringId::Raw(1) /*name*/);
  tracker.End(10 /*ts*/, track, kNullStringId /*cat*/,
              StringId::Raw(1) /*name*/);

  const auto& slices = context_.storage->slice_table();
  EXPECT_EQ(slices.row_count(), 1u);
  EXPECT_EQ(slices[0].ts(), 2);
  EXPECT_EQ(slices[0].dur(), 8);
  EXPECT_EQ(slices[0].track_id(), track);
  EXPECT_EQ(slices[0].category().value_or(kNullStringId).raw_id(), 0u);
  EXPECT_EQ(slices[0].name().value_or(kNullStringId).raw_id(), 1u);
  EXPECT_EQ(slices[0].depth(), 0u);
  EXPECT_EQ(slices[0].arg_set_id(), std::nullopt);
}

TEST_F(SliceTrackerTest, OneSliceDetailedWithTranslatedName) {
  SliceTracker tracker(&context_);

  const StringId raw_name = context_.storage->InternString("raw_name");
  const StringId mapped_name = context_.storage->InternString("mapped_name");
  context_.slice_translation_table->AddNameTranslationRule("raw_name",
                                                           "mapped_name");

  constexpr TrackId track{22u};
  tracker.Begin(2 /*ts*/, track, kNullStringId /*cat*/, raw_name /*name*/);
  tracker.End(10 /*ts*/, track, kNullStringId /*cat*/, raw_name /*name*/);

  const auto& slices = context_.storage->slice_table();
  EXPECT_EQ(slices.row_count(), 1u);
  EXPECT_EQ(slices[0].ts(), 2);
  EXPECT_EQ(slices[0].dur(), 8);
  EXPECT_EQ(slices[0].track_id(), track);
  EXPECT_EQ(slices[0].category().value_or(kNullStringId).raw_id(), 0u);
  EXPECT_EQ(slices[0].name().value_or(kNullStringId).raw_id(),
            mapped_name.raw_id());
  EXPECT_EQ(slices[0].depth(), 0u);
  EXPECT_EQ(slices[0].arg_set_id(), std::nullopt);
}

TEST_F(SliceTrackerTest, NegativeTimestamps) {
  SliceTracker tracker(&context_);

  constexpr TrackId track{22u};
  tracker.Begin(-1000 /*ts*/, track, kNullStringId /*cat*/,
                StringId::Raw(1) /*name*/);
  tracker.End(-501 /*ts*/, track, kNullStringId /*cat*/,
              StringId::Raw(1) /*name*/);

  const auto& slices = context_.storage->slice_table();
  EXPECT_EQ(slices.row_count(), 1u);

  auto rr = slices[0];
  EXPECT_EQ(rr.ts(), -1000);
  EXPECT_EQ(rr.dur(), 499);
  EXPECT_EQ(rr.track_id(), track);
  EXPECT_EQ(rr.category().value_or(kNullStringId).raw_id(), 0u);
  EXPECT_EQ(rr.name().value_or(kNullStringId).raw_id(), 1u);
  EXPECT_EQ(rr.depth(), 0u);
  EXPECT_EQ(rr.arg_set_id(), std::nullopt);
}

TEST_F(SliceTrackerTest, OneSliceWithArgs) {
  SliceTracker tracker(&context_);

  constexpr TrackId track{22u};
  tracker.Begin(2 /*ts*/, track, kNullStringId /*cat*/,
                StringId::Raw(1) /*name*/, [](ArgsInserter& inserter) {
                  inserter.AddArg(/*flat_key=*/StringId::Raw(1),
                                  /*key=*/StringId::Raw(2),
                                  /*v=*/Variadic::Integer(10));
                });
  tracker.End(10 /*ts*/, track, kNullStringId /*cat*/,
              StringId::Raw(1) /*name*/, [](ArgsInserter& inserter) {
                inserter.AddArg(/*flat_key=*/StringId::Raw(3),
                                /*key=*/StringId::Raw(4),
                                /*v=*/Variadic::Integer(20));
              });

  const auto& slices = context_.storage->slice_table();
  EXPECT_EQ(slices.row_count(), 1u);

  auto sr = slices[0];
  EXPECT_EQ(sr.ts(), 2);
  EXPECT_EQ(sr.dur(), 8);
  EXPECT_EQ(sr.track_id(), track);
  EXPECT_EQ(sr.category().value_or(kNullStringId).raw_id(), 0u);
  EXPECT_EQ(sr.name().value_or(kNullStringId).raw_id(), 1u);
  EXPECT_EQ(sr.depth(), 0u);
  auto set_id = sr.arg_set_id();

  const auto& args = context_.storage->arg_table();
  auto ar0 = args[0];
  auto ar1 = args[1];
  EXPECT_EQ(ar0.arg_set_id(), set_id);
  EXPECT_EQ(ar0.flat_key().raw_id(), 1u);
  EXPECT_EQ(ar0.key().raw_id(), 2u);
  EXPECT_EQ(ar0.int_value(), 10);
  EXPECT_EQ(ar1.arg_set_id(), set_id);
  EXPECT_EQ(ar1.flat_key().raw_id(), 3u);
  EXPECT_EQ(ar1.key().raw_id(), 4u);
  EXPECT_EQ(ar1.int_value(), 20);
}

TEST_F(SliceTrackerTest, OneSliceWithArgsWithTranslatedName) {
  SliceTracker tracker(&context_);

  const StringId raw_name = context_.storage->InternString("raw_name");
  const StringId mapped_name = context_.storage->InternString("mapped_name");
  context_.slice_translation_table->AddNameTranslationRule("raw_name",
                                                           "mapped_name");

  constexpr TrackId track{22u};
  tracker.Begin(2 /*ts*/, track, kNullStringId /*cat*/, raw_name /*name*/,
                [](ArgsInserter& inserter) {
                  inserter.AddArg(/*flat_key=*/StringId::Raw(1),
                                  /*key=*/StringId::Raw(2),
                                  /*v=*/Variadic::Integer(10));
                });
  tracker.End(10 /*ts*/, track, kNullStringId /*cat*/, raw_name /*name*/,
              [](ArgsInserter& inserter) {
                inserter.AddArg(/*flat_key=*/StringId::Raw(3),
                                /*key=*/StringId::Raw(4),
                                /*v=*/Variadic::Integer(20));
              });

  const auto& slices = context_.storage->slice_table();
  EXPECT_EQ(slices.row_count(), 1u);

  auto sr = slices[0];
  EXPECT_EQ(sr.ts(), 2);
  EXPECT_EQ(sr.dur(), 8);
  EXPECT_EQ(sr.track_id(), track);
  EXPECT_EQ(sr.category().value_or(kNullStringId).raw_id(), 0u);
  EXPECT_EQ(sr.name().value_or(kNullStringId).raw_id(), mapped_name.raw_id());
  EXPECT_EQ(sr.depth(), 0u);
  auto set_id = sr.arg_set_id();

  const auto& args = context_.storage->arg_table();
  auto ar0 = args[0];
  auto ar1 = args[1];
  EXPECT_EQ(ar0.arg_set_id(), set_id);
  EXPECT_EQ(ar0.flat_key().raw_id(), 1u);
  EXPECT_EQ(ar0.key().raw_id(), 2u);
  EXPECT_EQ(ar0.int_value(), 10);
  EXPECT_EQ(ar1.arg_set_id(), set_id);
  EXPECT_EQ(ar1.flat_key().raw_id(), 3u);
  EXPECT_EQ(ar1.key().raw_id(), 4u);
  EXPECT_EQ(ar1.int_value(), 20);
}

TEST_F(SliceTrackerTest, TwoSliceDetailed) {
  SliceTracker tracker(&context_);

  constexpr TrackId track{22u};
  tracker.Begin(2 /*ts*/, track, kNullStringId /*cat*/,
                StringId::Raw(1) /*name*/);
  tracker.Begin(3 /*ts*/, track, kNullStringId /*cat*/,
                StringId::Raw(2) /*name*/);
  tracker.End(5 /*ts*/, track);
  tracker.End(10 /*ts*/, track);

  const auto& slices = context_.storage->slice_table();

  EXPECT_EQ(slices.row_count(), 2u);

  auto sr0 = slices[0];
  EXPECT_EQ(sr0.ts(), 2);
  EXPECT_EQ(sr0.dur(), 8);
  EXPECT_EQ(sr0.track_id(), track);
  EXPECT_EQ(sr0.category().value_or(kNullStringId).raw_id(), 0u);
  EXPECT_EQ(sr0.name().value_or(kNullStringId).raw_id(), 1u);
  EXPECT_EQ(sr0.depth(), 0u);

  auto sr1 = slices[1];
  EXPECT_EQ(sr1.ts(), 3);
  EXPECT_EQ(sr1.dur(), 2);
  EXPECT_EQ(sr1.track_id(), track);
  EXPECT_EQ(sr1.category().value_or(kNullStringId).raw_id(), 0u);
  EXPECT_EQ(sr1.name().value_or(kNullStringId).raw_id(), 2u);
  EXPECT_EQ(sr1.depth(), 1u);
}

TEST_F(SliceTrackerTest, Scoped) {
  SliceTracker tracker(&context_);

  constexpr TrackId track{22u};
  tracker.Begin(0 /*ts*/, track, kNullStringId, kNullStringId);
  tracker.Begin(1 /*ts*/, track, kNullStringId, kNullStringId);
  tracker.Scoped(2 /*ts*/, track, kNullStringId, kNullStringId, 6);
  tracker.End(9 /*ts*/, track);
  tracker.End(10 /*ts*/, track);

  auto slices = ToSliceInfo(context_.storage->slice_table());
  EXPECT_THAT(slices,
              ElementsAre(SliceInfo{0, 10}, SliceInfo{1, 8}, SliceInfo{2, 6}));
}

TEST_F(SliceTrackerTest, ScopedWithTranslatedName) {
  SliceTracker tracker(&context_);

  const StringId raw_name = context_.storage->InternString("raw_name");
  context_.slice_translation_table->AddNameTranslationRule("raw_name",
                                                           "mapped_name");

  constexpr TrackId track{22u};
  tracker.Begin(0 /*ts*/, track, kNullStringId, raw_name);
  tracker.Begin(1 /*ts*/, track, kNullStringId, raw_name);
  tracker.Scoped(2 /*ts*/, track, kNullStringId, raw_name, 6);
  tracker.End(9 /*ts*/, track);
  tracker.End(10 /*ts*/, track);

  auto slices = ToSliceInfo(context_.storage->slice_table());
  EXPECT_THAT(slices,
              ElementsAre(SliceInfo{0, 10}, SliceInfo{1, 8}, SliceInfo{2, 6}));
}

TEST_F(SliceTrackerTest, ParentId) {
  SliceTracker tracker(&context_);

  constexpr TrackId track{22u};
  tracker.Begin(100, track, kNullStringId, kNullStringId);
  tracker.Begin(101, track, kNullStringId, kNullStringId);
  tracker.Begin(102, track, kNullStringId, kNullStringId);
  tracker.End(103, track);
  tracker.End(150, track);
  tracker.End(200, track);

  SliceId parent = context_.storage->slice_table()[0].id();
  SliceId child = context_.storage->slice_table()[1].id();

  std::vector<std::optional<SliceId>> parent_ids;
  for (auto it = context_.storage->slice_table().IterateRows(); it; ++it) {
    parent_ids.push_back(it.parent_id());
  }
  EXPECT_THAT(parent_ids, ElementsAre(std::nullopt, parent, child));
}

TEST_F(SliceTrackerTest, IgnoreMismatchedEnds) {
  SliceTracker tracker(&context_);

  constexpr TrackId track{22u};
  tracker.Begin(2 /*ts*/, track, StringId::Raw(5) /*cat*/,
                StringId::Raw(1) /*name*/);
  tracker.End(3 /*ts*/, track, StringId::Raw(1) /*cat*/,
              StringId::Raw(1) /*name*/);
  tracker.End(4 /*ts*/, track, kNullStringId /*cat*/,
              StringId::Raw(2) /*name*/);
  tracker.End(5 /*ts*/, track, StringId::Raw(5) /*cat*/,
              StringId::Raw(1) /*name*/);

  auto slices = ToSliceInfo(context_.storage->slice_table());
  EXPECT_THAT(slices, ElementsAre(SliceInfo{2, 3}));
}

TEST_F(SliceTrackerTest, ZeroLengthScoped) {
  SliceTracker tracker(&context_);

  // Bug scenario: the second zero-length scoped slice prevents the first slice
  // from being closed, leading to an inconsistency when we try to insert the
  // final slice and it doesn't intersect with the still pending first slice.
  constexpr TrackId track{22u};
  tracker.Scoped(2 /*ts*/, track, kNullStringId /*cat*/,
                 StringId::Raw(1) /*name*/, 10 /* dur */);
  tracker.Scoped(2 /*ts*/, track, kNullStringId /*cat*/,
                 StringId::Raw(1) /*name*/, 0 /* dur */);
  tracker.Scoped(12 /*ts*/, track, kNullStringId /*cat*/,
                 StringId::Raw(1) /*name*/, 1 /* dur */);
  tracker.Scoped(13 /*ts*/, track, kNullStringId /*cat*/,
                 StringId::Raw(1) /*name*/, 1 /* dur */);

  auto slices = ToSliceInfo(context_.storage->slice_table());
  EXPECT_THAT(slices, ElementsAre(SliceInfo{2, 10}, SliceInfo{2, 0},
                                  SliceInfo{12, 1}, SliceInfo{13, 1}));
}

TEST_F(SliceTrackerTest, DifferentTracks) {
  SliceTracker tracker(&context_);

  constexpr TrackId track_a{22u};
  constexpr TrackId track_b{23u};
  tracker.Begin(0 /*ts*/, track_a, kNullStringId, kNullStringId);
  tracker.Scoped(2 /*ts*/, track_b, kNullStringId, kNullStringId, 6);
  tracker.Scoped(3 /*ts*/, track_b, kNullStringId, kNullStringId, 4);
  tracker.End(10 /*ts*/, track_a);
  tracker.FlushPendingSlices();

  const auto& table = context_.storage->slice_table();
  auto slices = ToSliceInfo(table);
  EXPECT_THAT(slices,
              ElementsAre(SliceInfo{0, 10}, SliceInfo{2, 6}, SliceInfo{3, 4}));

  EXPECT_EQ(table[0].track_id(), track_a);
  EXPECT_EQ(table[1].track_id(), track_b);
  EXPECT_EQ(table[2].track_id(), track_b);
  EXPECT_EQ(table[0].depth(), 0u);
  EXPECT_EQ(table[1].depth(), 0u);
  EXPECT_EQ(table[2].depth(), 1u);
}

TEST_F(SliceTrackerTest, EndEventOutOfOrder) {
  SliceTracker tracker(&context_);

  // Intern real strings rather than passing raw StringIds: this test
  // exercises the out-of-order branch in MaybeCloseStack which DLOGs the
  // slice name through TraceStorage::GetString. Raw / unregistered ids
  // trip the NullTermStringView CHECK in debug builds because
  // StringPool::Get returns a view into arbitrary arena memory.
  const StringId cat_a = context_.storage->InternString("cat_a");
  const StringId cat_b = context_.storage->InternString("cat_b");
  const StringId cat_c = context_.storage->InternString("cat_c");
  const StringId name_a = context_.storage->InternString("name_a");
  const StringId name_b = context_.storage->InternString("name_b");
  const StringId name_c = context_.storage->InternString("name_c");

  constexpr TrackId track{22u};
  tracker.Scoped(50 /*ts*/, track, cat_a, name_a, 100 /*dur*/);
  tracker.Begin(100 /*ts*/, track, cat_b, name_b);

  // This slice should now have depth 0.
  tracker.Scoped(450 /*ts*/, track, cat_b, name_b, 100 /*dur*/);

  // This slice should be ignored.
  tracker.End(500 /*ts*/, track, cat_b, name_b);

  tracker.Begin(800 /*ts*/, track, cat_c, name_c);
  // Null cat and name matches everything.
  tracker.End(1000 /*ts*/, track, kNullStringId /*cat*/,
              kNullStringId /*name*/);

  // Slice will not close if category is different.
  tracker.Begin(1100 /*ts*/, track, cat_a, name_a);
  tracker.End(1200 /*ts*/, track, cat_b, name_a);

  // Slice will not close if name is different.
  tracker.Begin(1300 /*ts*/, track, cat_a, name_a);
  tracker.End(1400 /*ts*/, track, cat_a, name_b);

  tracker.FlushPendingSlices();

  const auto& st = context_.storage->slice_table();
  auto slices = ToSliceInfo(st);
  EXPECT_THAT(slices, ElementsAre(SliceInfo{50, 100}, SliceInfo{100, 50},
                                  SliceInfo{450, 100}, SliceInfo{800, 200},
                                  SliceInfo{1100, -1}, SliceInfo{1300, 0 - 1}));

  EXPECT_EQ(st[0].depth(), 0u);
  EXPECT_EQ(st[1].depth(), 1u);
  EXPECT_EQ(st[2].depth(), 0u);
  EXPECT_EQ(st[3].depth(), 0u);
}

TEST_F(SliceTrackerTest, MaybeCloseStackAndGetTopmostSlice) {
  SliceTracker tracker(&context_);

  TrackId track{1u};
  TrackId track2{2u};

  EXPECT_EQ(tracker.MaybeCloseStackAndGetTopmostSlice(track, 100),
            std::nullopt);

  SliceId slice1 =
      tracker.Begin(100, track, StringId::Raw(11), StringId::Raw(11)).value();

  EXPECT_EQ(tracker.MaybeCloseStackAndGetTopmostSlice(track, 100).value(),
            slice1);

  SliceId slice2 =
      tracker.Begin(120, track, StringId::Raw(22), StringId::Raw(22)).value();

  EXPECT_EQ(tracker.MaybeCloseStackAndGetTopmostSlice(track, 120).value(),
            slice2);

  EXPECT_EQ(tracker.MaybeCloseStackAndGetTopmostSlice(track2, 120),
            std::nullopt);

  tracker.End(140, track, StringId::Raw(22), StringId::Raw(22));

  EXPECT_EQ(tracker.MaybeCloseStackAndGetTopmostSlice(track, 140).value(),
            slice1);

  tracker.End(330, track, StringId::Raw(11), StringId::Raw(11));

  EXPECT_EQ(tracker.MaybeCloseStackAndGetTopmostSlice(track, 330),
            std::nullopt);
}

TEST_F(SliceTrackerTest, MaybeCloseStackAndGetTopmostSliceWithTimestamps) {
  SliceTracker tracker(&context_);

  constexpr TrackId track{1u};
  SliceId pending_parent =
      tracker.Begin(100, track, kNullStringId, StringId::Raw(1)).value();
  StringId arg_key = context_.storage->InternString("child_arg");
  SliceId scoped_child =
      tracker
          .Scoped(120, track, kNullStringId, StringId::Raw(2), 30,
                  [arg_key](ArgsInserter& inserter) {
                    inserter.AddArg(arg_key, arg_key, Variadic::Integer(42));
                  })
          .value();

  // Start boundary (inclusive) -> returns child; args remain uncommitted until
  // StackPop.
  EXPECT_EQ(tracker.MaybeCloseStackAndGetTopmostSlice(track, 120),
            scoped_child);
  EXPECT_EQ(tracker.MaybeCloseStackAndGetTopmostSlice(track, 149),
            scoped_child);
  EXPECT_EQ(context_.storage->slice_table()[scoped_child].arg_set_id(),
            std::nullopt);
  // End boundary (half-open) -> pops child (committing its args), returns
  // pending parent.
  EXPECT_EQ(tracker.MaybeCloseStackAndGetTopmostSlice(track, 150),
            pending_parent);
  EXPECT_TRUE(
      context_.storage->slice_table()[scoped_child].arg_set_id().has_value());
  EXPECT_EQ(tracker.MaybeCloseStackAndGetTopmostSlice(track, 200),
            pending_parent);

  tracker.End(300, track);
  EXPECT_EQ(tracker.MaybeCloseStackAndGetTopmostSlice(track, 300),
            std::nullopt);

  // Nest instant (dur == 0) inside Scoped child inside Scoped parent so all
  // three remain on slice_stack simultaneously.
  SliceId scoped_parent =
      tracker.Scoped(1000, track, kNullStringId, StringId::Raw(3), 100).value();
  SliceId nested_child =
      tracker.Scoped(1010, track, kNullStringId, StringId::Raw(4), 30).value();
  SliceId instant_grandchild =
      tracker.Scoped(1020, track, kNullStringId, StringId::Raw(5), 0).value();

  // Instant slice is open at its exact timestamp, closed strictly after.
  EXPECT_EQ(tracker.MaybeCloseStackAndGetTopmostSlice(track, 1020),
            instant_grandchild);
  EXPECT_EQ(tracker.MaybeCloseStackAndGetTopmostSlice(track, 1030),
            nested_child);
  // At/after nested child's end_ts (1040) -> closes instant + child -> parent.
  EXPECT_EQ(tracker.MaybeCloseStackAndGetTopmostSlice(track, 1040),
            scoped_parent);
  EXPECT_EQ(tracker.MaybeCloseStackAndGetTopmostSlice(track, 1050),
            scoped_parent);
  // All slices expired at/after parent's end_ts.
  EXPECT_EQ(tracker.MaybeCloseStackAndGetTopmostSlice(track, 1100),
            std::nullopt);
  EXPECT_EQ(tracker.MaybeCloseStackAndGetTopmostSlice(track, 1200),
            std::nullopt);

  // An unclosed Begin nested inside an expired Scoped parent is truncated and
  // popped consistently with MaybeCloseStack.
  constexpr TrackId track2{2u};
  StringId parent_name = context_.storage->InternString("parent");
  StringId child_name = context_.storage->InternString("child");
  tracker.Scoped(2000, track2, kNullStringId, parent_name, 100);
  SliceId unclosed_child =
      tracker.Begin(2020, track2, kNullStringId, child_name).value();
  EXPECT_EQ(tracker.MaybeCloseStackAndGetTopmostSlice(track2, 2050),
            unclosed_child);
  EXPECT_EQ(tracker.MaybeCloseStackAndGetTopmostSlice(track2, 2150),
            std::nullopt);
  EXPECT_EQ(context_.stats_tracker->GetStats(stats::misplaced_end_event), 1);
  EXPECT_EQ(context_.storage->slice_table()[unclosed_child.value].dur(), 80);

  // Near INT64_MAX: end_ts = start_ts + dur would overflow signed int64_t.
  constexpr TrackId track3{3u};
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  SliceId max_slice =
      tracker.Scoped(kMax - 10, track3, kNullStringId, StringId::Raw(7), 20)
          .value();
  EXPECT_EQ(tracker.MaybeCloseStackAndGetTopmostSlice(track3, kMax), max_slice);

  // Partial overlap vs nesting near INT64_MAX (both ends > INT64_MAX).
  constexpr TrackId track4{4u};
  StringId outer_max = context_.storage->InternString("outer_max");
  StringId nested_max = context_.storage->InternString("nested_max");
  StringId overlap_max = context_.storage->InternString("overlap_max");
  tracker.Scoped(kMax - 15, track4, kNullStringId, outer_max, 20);
  EXPECT_TRUE(tracker.Scoped(kMax - 5, track4, kNullStringId, nested_max, 8)
                  .has_value());
  EXPECT_FALSE(tracker.Scoped(kMax - 4, track4, kNullStringId, overlap_max, 15)
                   .has_value());
}

TEST_F(SliceTrackerTest, OnSliceBeginCallback) {
  SliceTracker tracker(&context_);

  TrackId track1{1u};
  TrackId track2{2u};

  std::vector<TrackId> track_records;
  std::vector<SliceId> slice_records;
  tracker.SetOnSliceBeginCallback([&](TrackId track_id, SliceId slice_id) {
    track_records.emplace_back(track_id);
    slice_records.emplace_back(slice_id);
  });

  EXPECT_TRUE(track_records.empty());
  EXPECT_TRUE(slice_records.empty());

  tracker.Begin(100, track1, StringId::Raw(11), StringId::Raw(11));
  SliceId slice1 = context_.storage->slice_table()[0].id();
  EXPECT_THAT(track_records, ElementsAre(TrackId{1u}));
  EXPECT_THAT(slice_records, ElementsAre(slice1));

  tracker.Begin(120, track2, StringId::Raw(22), StringId::Raw(22));
  SliceId slice2 = context_.storage->slice_table()[1].id();
  EXPECT_THAT(track_records, ElementsAre(TrackId{1u}, TrackId{2u}));
  EXPECT_THAT(slice_records, ElementsAre(slice1, slice2));

  tracker.Begin(330, track1, StringId::Raw(33), StringId::Raw(33));
  SliceId slice3 = context_.storage->slice_table()[2].id();
  EXPECT_THAT(track_records,
              ElementsAre(TrackId{1u}, TrackId{2u}, TrackId{1u}));
  EXPECT_THAT(slice_records, ElementsAre(slice1, slice2, slice3));
}

TEST_F(SliceTrackerTest, MaxDepthExceeded) {
  SliceTracker tracker(&context_);

  constexpr TrackId track{1u};
  StringId parent_name_id = context_.storage->InternString("parent_slice");
  StringId current_name_id = context_.storage->InternString("current_slice");
  StringId parent_key = context_.storage->InternString("parent_slice_name");
  StringId current_key = context_.storage->InternString("current_slice_name");

  for (uint32_t i = 0; i < SliceTracker::kMaxDepth; ++i) {
    tracker.Begin(100 + i, track, kNullStringId, parent_name_id);
  }

  EXPECT_EQ(context_.storage->slice_table().row_count(),
            SliceTracker::kMaxDepth);
  EXPECT_EQ(context_.stats_tracker->GetStats(stats::slice_max_depth_exceeded),
            0);

  // (kMaxDepth + 1)th slice exceeds kMaxDepth
  tracker.Begin(1000, track, kNullStringId, current_name_id);

  // Exceeded slice should be dropped, row count remains kMaxDepth
  EXPECT_EQ(context_.storage->slice_table().row_count(),
            SliceTracker::kMaxDepth);
  EXPECT_EQ(context_.stats_tracker->GetStats(stats::slice_max_depth_exceeded),
            1);

  // Verify import logs and args
  const auto& logs = context_.storage->trace_import_logs_table();
  EXPECT_EQ(logs.row_count(), 1u);
  EXPECT_TRUE(logs[0].arg_set_id().has_value());

  bool found_parent = false;
  bool found_current = false;
  const auto& args = context_.storage->arg_table();
  for (auto it = args.IterateRows(); it; ++it) {
    if (it.key() == parent_key && it.string_value() == parent_name_id) {
      found_parent = true;
    }
    if (it.key() == current_key && it.string_value() == current_name_id) {
      found_current = true;
    }
  }
  EXPECT_TRUE(found_parent);
  EXPECT_TRUE(found_current);
}

}  // namespace
}  // namespace perfetto::trace_processor
