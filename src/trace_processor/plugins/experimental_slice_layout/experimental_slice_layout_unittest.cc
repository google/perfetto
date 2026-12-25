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

#include "src/trace_processor/plugins/experimental_slice_layout/experimental_slice_layout_impl.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "perfetto/base/compiler.h"
#include "perfetto/trace_processor/basic_types.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/exec/dataframe_scannable.h"
#include "src/trace_processor/plugins/experimental_slice_layout/tables_py.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/slice_tables_py.h"
#include "src/trace_processor/tables/track_tables_py.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor {
namespace {

std::string ToVis(const tables::SliceTable& slice,
                  const dataframe::Dataframe& table) {
  constexpr auto kSpec = tables::ExperimentalSliceLayoutTable::kSpec;
  using CI = tables::ExperimentalSliceLayoutTable::ColumnIndex;
  std::vector<std::string> lines;
  for (uint32_t i = 0; i < table.row_count(); ++i) {
    auto layout_depth = table.GetCellUnchecked<CI::layout_depth>(kSpec, i);
    auto rr = slice[SliceId(table.GetCellUnchecked<CI::id>(kSpec, i))];
    int64_t ts = rr.ts();
    int64_t dur = rr.dur();
    for (int64_t j = 0; j < dur; ++j) {
      auto y = static_cast<size_t>(layout_depth);
      auto x = static_cast<size_t>(ts + j);
      while (lines.size() <= y) {
        lines.emplace_back("");
      }
      if (lines[y].size() <= x) {
        lines[y].resize(x + 1, ' ');
      }
      lines[y][x] = '#';
    }
  }

  std::string output;
  output += "\n";
  for (const std::string& line : lines) {
    output += line;
    output += "\n";
  }
  return output;
}

void ExpectOutput(const tables::SliceTable& slices,
                  const dataframe::Dataframe& table,
                  const std::string& expected) {
  const auto& actual = ToVis(slices, table);
  EXPECT_EQ(actual, expected)
      << "Actual:" << actual << "\nExpected:" << expected;
}

tables::SliceTable::Id Insert(tables::SliceTable* table,
                              int64_t ts,
                              int64_t dur,
                              uint32_t track_id,
                              StringId name,
                              std::optional<tables::SliceTable::Id> parent_id) {
  tables::SliceTable::Row row;
  row.ts = ts;
  row.dur = dur;
  row.depth = 0;
  std::optional<tables::SliceTable::Id> id = parent_id;
  while (id) {
    row.depth++;
    id = (*table)[id.value().value].parent_id();
  }
  row.track_id = tables::TrackTable::Id{track_id};
  row.name = name;
  row.parent_id = parent_id;
  return table->Insert(row).id;
}

struct LayoutRunner {
  LayoutRunner(StringPool* pool, const tables::SliceTable& slice_table)
      : scannable(&slice_table.dataframe()), cursor(pool, scannable, &cache) {}

  core::exec::DataframeScannable scannable;
  std::unordered_map<StringPool::Id,
                     std::vector<ExperimentalSliceLayout::CachedRow>>
      cache;
  ExperimentalSliceLayout::Cursor cursor;
};

TEST(ExperimentalSliceLayoutTest, SingleRow) {
  StringPool pool;
  tables::SliceTable slice_table(&pool);
  StringId name = pool.InternString("SingleRow");

  Insert(&slice_table, 1 /*ts*/, 5 /*dur*/, 1 /*track_id*/, name,
         std::nullopt /*parent*/);

  LayoutRunner runner(&pool, slice_table);
  auto* cursor = &runner.cursor;
  bool res = cursor->Run({SqlValue::String("1")});
  EXPECT_TRUE(res);
  ExpectOutput(slice_table, *cursor->dataframe(), R"(
 #####
)");
}

TEST(ExperimentalSliceLayoutTest, DoubleRow) {
  StringPool pool;
  tables::SliceTable slice_table(&pool);
  StringId name = pool.InternString("SingleRow");

  auto id = Insert(&slice_table, 1 /*ts*/, 5 /*dur*/, 1 /*track_id*/, name,
                   std::nullopt);
  Insert(&slice_table, 1 /*ts*/, 5 /*dur*/, 1 /*track_id*/, name, id);

  LayoutRunner runner(&pool, slice_table);
  auto* cursor = &runner.cursor;
  bool res = cursor->Run({SqlValue::String("1")});
  EXPECT_TRUE(res);
  ExpectOutput(slice_table, *cursor->dataframe(), R"(
 #####
 #####
)");
}

TEST(ExperimentalSliceLayoutTest, MultipleRows) {
  StringPool pool;
  tables::SliceTable slice_table(&pool);
  StringId name = pool.InternString("MultipleRows");

  auto a = Insert(&slice_table, 1 /*ts*/, 5 /*dur*/, 1 /*track_id*/, name,
                  std::nullopt);
  auto b = Insert(&slice_table, 1 /*ts*/, 4 /*dur*/, 1 /*track_id*/, name, a);
  auto c = Insert(&slice_table, 1 /*ts*/, 3 /*dur*/, 1 /*track_id*/, name, b);
  auto d = Insert(&slice_table, 1 /*ts*/, 2 /*dur*/, 1 /*track_id*/, name, c);
  auto e = Insert(&slice_table, 1 /*ts*/, 1 /*dur*/, 1 /*track_id*/, name, d);
  base::ignore_result(e);

  LayoutRunner runner(&pool, slice_table);
  auto* cursor = &runner.cursor;
  bool res = cursor->Run({SqlValue::String("1")});
  EXPECT_TRUE(res);
  ExpectOutput(slice_table, *cursor->dataframe(), R"(
 #####
 ####
 ###
 ##
 #
)");
}

TEST(ExperimentalSliceLayoutTest, MultipleTracks) {
  StringPool pool;
  tables::SliceTable slice_table(&pool);
  StringId name1 = pool.InternString("Slice1");
  StringId name2 = pool.InternString("Slice2");
  StringId name3 = pool.InternString("Slice3");
  StringId name4 = pool.InternString("Track4");

  auto a = Insert(&slice_table, 1 /*ts*/, 4 /*dur*/, 1 /*track_id*/, name1,
                  std::nullopt);
  auto b = Insert(&slice_table, 1 /*ts*/, 2 /*dur*/, 1 /*track_id*/, name2, a);
  auto x = Insert(&slice_table, 4 /*ts*/, 4 /*dur*/, 2 /*track_id*/, name3,
                  std::nullopt);
  auto y = Insert(&slice_table, 4 /*ts*/, 2 /*dur*/, 2 /*track_id*/, name4, x);
  base::ignore_result(b);
  base::ignore_result(y);

  LayoutRunner runner(&pool, slice_table);
  auto* cursor = &runner.cursor;
  bool res = cursor->Run({SqlValue::String("1,2")});
  EXPECT_TRUE(res);
  ExpectOutput(slice_table, *cursor->dataframe(), R"(
 ####
 ##
    ####
    ##
)");
}

TEST(ExperimentalSliceLayoutTest, MultipleTracksWithGap) {
  StringPool pool;
  tables::SliceTable slice_table(&pool);
  StringId name1 = pool.InternString("Slice1");
  StringId name2 = pool.InternString("Slice2");
  StringId name3 = pool.InternString("Slice3");
  StringId name4 = pool.InternString("Slice4");
  StringId name5 = pool.InternString("Slice5");
  StringId name6 = pool.InternString("Slice6");

  auto a = Insert(&slice_table, 0 /*ts*/, 4 /*dur*/, 1 /*track_id*/, name1,
                  std::nullopt);
  auto b = Insert(&slice_table, 0 /*ts*/, 2 /*dur*/, 1 /*track_id*/, name2, a);
  auto p = Insert(&slice_table, 3 /*ts*/, 4 /*dur*/, 2 /*track_id*/, name3,
                  std::nullopt);
  auto q = Insert(&slice_table, 3 /*ts*/, 2 /*dur*/, 2 /*track_id*/, name4, p);
  auto x = Insert(&slice_table, 5 /*ts*/, 4 /*dur*/, 1 /*track_id*/, name5,
                  std::nullopt);
  auto y = Insert(&slice_table, 5 /*ts*/, 2 /*dur*/, 1 /*track_id*/, name6, x);
  base::ignore_result(b);
  base::ignore_result(q);
  base::ignore_result(y);

  LayoutRunner runner(&pool, slice_table);
  auto* cursor = &runner.cursor;
  bool res = cursor->Run({SqlValue::String("1,2")});
  EXPECT_TRUE(res);
  ExpectOutput(slice_table, *cursor->dataframe(), R"(
#### ####
##   ##
   ####
   ##
)");
}

TEST(ExperimentalSliceLayoutTest, PreviousGroupFullyNested) {
  StringPool pool;
  tables::SliceTable slice_table(&pool);
  StringId name = pool.InternString("Slice");

  // This test ensures that our bounding box logic works when the bounding box
  // of an earlier group is nested inside bounding box of a later group.
  // In that case, we should still layout in a way which avoids overlaps.
  // Because groups are placed tallest first, group 3 claims the top rows and
  // the shorter group 2 settles below it.

  auto a = Insert(&slice_table, 0 /*ts*/, 1 /*dur*/, 1 /*track_id*/, name,
                  std::nullopt);
  base::ignore_result(a);

  // Group 2 has a depth of 2 so it theoretically "nests" inside a group of
  // depth 4.
  auto c = Insert(&slice_table, 0 /*ts*/, 10 /*dur*/, 2 /*track_id*/, name,
                  std::nullopt);
  auto d = Insert(&slice_table, 0 /*ts*/, 9 /*dur*/, 2 /*track_id*/, name, c);
  base::ignore_result(d);

  // Group 3 has a depth of 4 so it could cause group 2 to "nest" if our
  // layout algorithm did not work correctly.
  auto p = Insert(&slice_table, 3 /*ts*/, 4 /*dur*/, 3 /*track_id*/, name,
                  std::nullopt);
  auto q = Insert(&slice_table, 3 /*ts*/, 3 /*dur*/, 3 /*track_id*/, name, p);
  auto r = Insert(&slice_table, 3 /*ts*/, 2 /*dur*/, 3 /*track_id*/, name, q);
  auto s = Insert(&slice_table, 3 /*ts*/, 1 /*dur*/, 3 /*track_id*/, name, r);
  base::ignore_result(s);

  LayoutRunner runner(&pool, slice_table);
  auto* cursor = &runner.cursor;
  bool res = cursor->Run({SqlValue::String("1,2,3")});
  EXPECT_TRUE(res);
  ExpectOutput(slice_table, *cursor->dataframe(), R"(
#  ####
   ###
   ##
   #
##########
#########
)");
}

TEST(ExperimentalSliceLayoutTest, WideShallowGroupDoesNotWedgeTree) {
  StringPool pool;
  tables::SliceTable slice_table(&pool);
  StringId name = pool.InternString("Slice");

  // Regression test for a wide, shallow overflow slice (e.g. a PyTorch
  // 'ProfilerStep') that spans a deep call tree. It must not be wedged between
  // the tree's root and its children (which would push the whole tree down);
  // tallest-first placement keeps the tree at its natural depth and drops the
  // wide slice below it.
  auto wide = Insert(&slice_table, 0 /*ts*/, 20 /*dur*/, 1 /*track_id*/, name,
                     std::nullopt);
  base::ignore_result(wide);

  auto t0 = Insert(&slice_table, 2 /*ts*/, 10 /*dur*/, 2 /*track_id*/, name,
                   std::nullopt);
  auto t1 = Insert(&slice_table, 2 /*ts*/, 8 /*dur*/, 2 /*track_id*/, name, t0);
  auto t2 = Insert(&slice_table, 2 /*ts*/, 6 /*dur*/, 2 /*track_id*/, name, t1);
  auto t3 = Insert(&slice_table, 2 /*ts*/, 4 /*dur*/, 2 /*track_id*/, name, t2);
  base::ignore_result(t3);

  LayoutRunner runner(&pool, slice_table);
  auto* cursor = &runner.cursor;
  bool res = cursor->Run({SqlValue::String("1,2")});
  EXPECT_TRUE(res);
  ExpectOutput(slice_table, *cursor->dataframe(), R"(
  ##########
  ########
  ######
  ####
####################
)");
}

TEST(ExperimentalSliceLayoutTest, FilterOutTracks) {
  StringPool pool;
  tables::SliceTable slice_table(&pool);
  StringId name1 = pool.InternString("Slice1");
  StringId name2 = pool.InternString("Slice2");
  StringId name3 = pool.InternString("Slice3");
  StringId name4 = pool.InternString("Slice4");
  StringId name5 = pool.InternString("Slice5");

  auto a = Insert(&slice_table, 0 /*ts*/, 4 /*dur*/, 1 /*track_id*/, name1,
                  std::nullopt);
  auto b = Insert(&slice_table, 0 /*ts*/, 2 /*dur*/, 1 /*track_id*/, name2, a);
  auto p = Insert(&slice_table, 3 /*ts*/, 4 /*dur*/, 2 /*track_id*/, name3,
                  std::nullopt);
  auto q = Insert(&slice_table, 3 /*ts*/, 2 /*dur*/, 2 /*track_id*/, name4, p);
  // This slice should be ignored as it's not in the filter below:
  Insert(&slice_table, 0 /*ts*/, 9 /*dur*/, 3 /*track_id*/, name5,
         std::nullopt);
  base::ignore_result(b);
  base::ignore_result(q);

  LayoutRunner runner(&pool, slice_table);
  auto* cursor = &runner.cursor;
  bool res = cursor->Run({SqlValue::String("1,2")});
  EXPECT_TRUE(res);
  ExpectOutput(slice_table, *cursor->dataframe(), R"(
####
##
   ####
   ##
)");
}

TEST(ExperimentalSliceLayoutTest, SameStartLongerSpanPlacedAboveShorter) {
  StringPool pool;
  tables::SliceTable slice_table(&pool);
  StringId name = pool.InternString("Slice");

  // Shorter slices arrive first (lower slice ids) on track 1; the enclosing
  // span arrives later on track 2 with the exact same start timestamp.
  Insert(&slice_table, 1 /*ts*/, 2 /*dur*/, 1 /*track_id*/, name, std::nullopt);
  Insert(&slice_table, 4 /*ts*/, 2 /*dur*/, 1 /*track_id*/, name, std::nullopt);
  Insert(&slice_table, 1 /*ts*/, 5 /*dur*/, 2 /*track_id*/, name, std::nullopt);

  LayoutRunner runner(&pool, slice_table);
  auto* cursor = &runner.cursor;
  bool res = cursor->Run({SqlValue::String("1,2")});
  EXPECT_TRUE(res);
  ExpectOutput(slice_table, *cursor->dataframe(), R"(
 #####
 ## ##
)");
}

TEST(ExperimentalSliceLayoutTest, SameStartThreeWayTieOrderedLongestFirst) {
  StringPool pool;
  tables::SliceTable slice_table(&pool);
  StringId name = pool.InternString("Slice");

  // Three groups with the same start timestamp arriving shortest-to-longest.
  Insert(&slice_table, 1 /*ts*/, 2 /*dur*/, 1 /*track_id*/, name, std::nullopt);
  Insert(&slice_table, 1 /*ts*/, 4 /*dur*/, 2 /*track_id*/, name, std::nullopt);
  Insert(&slice_table, 1 /*ts*/, 6 /*dur*/, 3 /*track_id*/, name, std::nullopt);

  LayoutRunner runner(&pool, slice_table);
  auto* cursor = &runner.cursor;
  bool res = cursor->Run({SqlValue::String("1,2,3")});
  EXPECT_TRUE(res);
  ExpectOutput(slice_table, *cursor->dataframe(), R"(
 ######
 ####
 ##
)");
}

TEST(ExperimentalSliceLayoutTest, SameStartTallestStillBeatsLonger) {
  StringPool pool;
  tables::SliceTable slice_table(&pool);
  StringId name = pool.InternString("Slice");

  // A longer shallow slice starting at the same timestamp must still lose to a
  // taller call tree.
  Insert(&slice_table, 1 /*ts*/, 10 /*dur*/, 1 /*track_id*/, name,
         std::nullopt);
  auto t0 = Insert(&slice_table, 1 /*ts*/, 4 /*dur*/, 2 /*track_id*/, name,
                   std::nullopt);
  Insert(&slice_table, 1 /*ts*/, 2 /*dur*/, 2 /*track_id*/, name, t0);

  LayoutRunner runner(&pool, slice_table);
  auto* cursor = &runner.cursor;
  bool res = cursor->Run({SqlValue::String("1,2")});
  EXPECT_TRUE(res);
  ExpectOutput(slice_table, *cursor->dataframe(), R"(
 ####
 ##
 ##########
)");
}

TEST(ExperimentalSliceLayoutTest, SameStartIncompleteSpanPlacedAboveFinite) {
  StringPool pool;
  tables::SliceTable slice_table(&pool);
  StringId name = pool.InternString("Slice");

  auto finite_id = Insert(&slice_table, 1 /*ts*/, 5 /*dur*/, 1 /*track_id*/,
                          name, std::nullopt);
  auto incomplete_id = Insert(&slice_table, 1 /*ts*/, -1 /*dur*/,
                              2 /*track_id*/, name, std::nullopt);

  LayoutRunner runner(&pool, slice_table);
  auto* cursor = &runner.cursor;
  ASSERT_TRUE(cursor->Run({SqlValue::String("1,2")}));

  constexpr auto kSpec = tables::ExperimentalSliceLayoutTable::kSpec;
  using CI = tables::ExperimentalSliceLayoutTable::ColumnIndex;
  const auto& df = *cursor->dataframe();
  ASSERT_EQ(df.row_count(), 2u);
  std::optional<uint32_t> finite_depth;
  std::optional<uint32_t> incomplete_depth;
  for (uint32_t i = 0; i < df.row_count(); ++i) {
    SliceId id(df.GetCellUnchecked<CI::id>(kSpec, i));
    uint32_t depth = df.GetCellUnchecked<CI::layout_depth>(kSpec, i);
    if (id == finite_id) {
      finite_depth = depth;
    } else if (id == incomplete_id) {
      incomplete_depth = depth;
    }
  }
  EXPECT_EQ(incomplete_depth, 0u);
  EXPECT_EQ(finite_depth, 1u);
}

}  // namespace
}  // namespace perfetto::trace_processor
