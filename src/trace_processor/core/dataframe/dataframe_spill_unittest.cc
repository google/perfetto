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

#include <algorithm>
#include <cstdint>
#include <numeric>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include "perfetto/ext/base/status_or.h"
#include "perfetto/ext/base/string_view.h"
#include "src/base/test/status_matchers.h"
#include "src/trace_processor/containers/null_term_string_view.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/duplicate_types.h"
#include "src/trace_processor/core/common/filter_value_cast.h"
#include "src/trace_processor/core/common/null_types.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/common/sort_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/dataframe/arrow_serializer.h"
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/dataframe/dataframe_extensions.h"
#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/core/dataframe/typed_cursor.h"
#include "src/trace_processor/core/dataframe/types.h"
#include "src/trace_processor/core/exec/dataframe_scannable.h"
#include "src/trace_processor/core/memory/memory_budget.h"
#include "src/trace_processor/core/util/range.h"
#include "src/trace_processor/local_file_system.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core::dataframe {
namespace {

constexpr auto kSpillSpec = CreateTypedDataframeSpec(
    {"id", "ts", "val", "sparse_val", "name", "set_id"},
    CreateTypedColumnSpec(Id{}, NonNull{}, IdSorted{}, NoDuplicates{}),
    CreateTypedColumnSpec(Int64{}, NonNull{}, Sorted{}, HasDuplicates{}),
    CreateTypedColumnSpec(Int64{}, Nullable{}, Unsorted{}, HasDuplicates{}),
    CreateTypedColumnSpec(Uint32{}, Nullable{}, Unsorted{}, HasDuplicates{}),
    CreateTypedColumnSpec(String{}, Nullable{}, Unsorted{}, HasDuplicates{}),
    CreateTypedColumnSpec(Uint32{}, NonNull{}, SetIdSorted{}, HasDuplicates{}));

struct CaptureCell : public CellCallback {
  std::optional<int64_t> i64;
  std::optional<uint32_t> u32;
  std::optional<std::string> str;
  bool is_null = false;

  void OnCell(int64_t v) { i64 = v; }
  void OnCell(double) {}
  void OnCell(NullTermStringView v) { str = v.ToStdString(); }
  void OnCell(std::nullptr_t) { is_null = true; }
  void OnCell(uint32_t v) { u32 = v; }
  void OnCell(int32_t) {}
};

TEST(DataframeSpillTest, InsertMutateScanSortedIndexAndArrowRoundTrip) {
  StringPool pool;
  // Tight 48 KB budget forces multiple 2048-row chunks to spill during insert.
  core::MemoryBudget budget(48u * 1024u, io::CreateLocalFileSystem());
  Dataframe df = Dataframe::CreateFromTypedSpec(kSpillSpec, &pool, &budget);

  constexpr uint32_t kRows = 10000;
  std::vector<StringPool::Id> names;
  names.reserve(16);
  for (uint32_t i = 0; i < 16; ++i) {
    std::string s = "name_" + std::to_string(i);
    names.push_back(pool.InternString(base::StringView(s)));
  }

  for (uint32_t r = 0; r < kRows; ++r) {
    int64_t ts = static_cast<int64_t>(r) * 10;
    std::optional<int64_t> val =
        (r % 3 == 0) ? std::nullopt : std::make_optional<int64_t>(r * 7);
    // < 50% non-null so finished chunks compact to sparse before spilling.
    std::optional<uint32_t> sparse_val =
        (r % 10 == 0) ? std::make_optional<uint32_t>(r + 100) : std::nullopt;
    std::optional<StringPool::Id> name =
        (r % 5 == 0) ? std::nullopt : std::make_optional(names[r % 16]);
    uint32_t set_id = (r / 4) * 4;
    df.InsertUnchecked(kSpillSpec, std::monostate{}, ts, val, sparse_val, name,
                       set_id);
  }

  EXPECT_GT(budget.evicted_count(), 0u);
  EXPECT_GT(budget.disk_bytes_written(), 0u);
  EXPECT_TRUE(df.column(1).HasSpilledChunks());
  EXPECT_TRUE(df.column(3).HasSpilledChunks());

  // Mutate cells in spilled dense and sparse chunks via SetCellUnchecked.
  df.SetCellUnchecked<1>(kSpillSpec, 5, 55);
  df.SetCellUnchecked<2>(kSpillSpec, 3, std::make_optional<int64_t>(9999));
  df.SetCellUnchecked<3>(kSpillSpec, 7, std::make_optional<uint32_t>(777));
  df.SetCellUnchecked<3>(kSpillSpec, 10, std::nullopt);
  df.SetCellUnchecked<4>(kSpillSpec, 5, std::make_optional(names[0]));
  // Restore ts[5] so ts remains sorted for sorted-scan tests below.
  df.SetCellUnchecked<1>(kSpillSpec, 5, 50);

  // Verify O(1) GetCellUnchecked and GetCell across all rows (spilled +
  // resident).
  for (uint32_t r = 0; r < kRows; ++r) {
    EXPECT_EQ(df.GetCellUnchecked<1>(kSpillSpec, r),
              static_cast<int64_t>(r) * 10);
    if (r == 3) {
      EXPECT_EQ(df.GetCellUnchecked<2>(kSpillSpec, r), 9999);
    } else if (r % 3 == 0) {
      EXPECT_EQ(df.GetCellUnchecked<2>(kSpillSpec, r), std::nullopt);
    } else {
      EXPECT_EQ(df.GetCellUnchecked<2>(kSpillSpec, r),
                static_cast<int64_t>(r) * 7);
    }
    if (r == 7) {
      EXPECT_EQ(df.GetCellUnchecked<3>(kSpillSpec, r), 777u);
    } else if (r == 10 || r % 10 != 0) {
      EXPECT_EQ(df.GetCellUnchecked<3>(kSpillSpec, r), std::nullopt);
    } else {
      EXPECT_EQ(df.GetCellUnchecked<3>(kSpillSpec, r), r + 100);
    }
  }

  CaptureCell cell;
  df.GetCell(100, 1, cell);
  EXPECT_EQ(cell.i64, 1000);
  CaptureCell null_cell;
  df.GetCell(10, 3, null_cell);
  EXPECT_TRUE(null_cell.is_null);

  df.Finalize();

  // Build an index on the nullable string column (column 4) while spilled.
  uint32_t index_cols[] = {4};
  base::StatusOr<Index> idx = BuildIndex(df, index_cols, index_cols + 1);
  ASSERT_OK(idx.status());
  Dataframe indexed = df.AddIndex(std::move(*idx));
  core::exec::DataframeScannable scannable(&indexed);

  // 1. Full forward scan + reverse sort.
  {
    TypedCursor cursor(&scannable, {},
                       {SortSpec{0, SortDirection::kDescending}},
                       {0, 1, 2, 3, 4});
    cursor.ExecuteUnchecked();
    uint32_t count = 0;
    for (; !cursor.Eof(); cursor.Next()) {
      uint32_t expected_r = kRows - 1 - count;
      EXPECT_EQ(cursor.GetCellUnchecked<0>(kSpillSpec), expected_r);
      EXPECT_EQ(cursor.GetCellUnchecked<1>(kSpillSpec),
                static_cast<int64_t>(expected_r) * 10);
      ++count;
    }
    EXPECT_EQ(count, kRows);
  }

  // 2. Sorted range scan on spilled `ts` column (column 1).
  {
    TypedCursor cursor(&scannable,
                       {FilterSpec{1, 0, Ge{}, {}}, FilterSpec{1, 1, Le{}, {}}},
                       {}, {0, 1});
    cursor.SetFilterValueUnchecked(0, int64_t{20000});
    cursor.SetFilterValueUnchecked(1, int64_t{25000});
    cursor.ExecuteUnchecked();
    uint32_t count = 0;
    for (; !cursor.Eof(); cursor.Next()) {
      uint32_t expected_r = 2000 + count;
      EXPECT_EQ(cursor.GetCellUnchecked<0>(kSpillSpec), expected_r);
      EXPECT_EQ(cursor.GetCellUnchecked<1>(kSpillSpec),
                static_cast<int64_t>(expected_r) * 10);
      ++count;
    }
    EXPECT_EQ(count, 501u);
  }

  // 3. SetIdSorted equality scan on spilled `set_id` column (column 5).
  {
    TypedCursor cursor(&scannable, {FilterSpec{5, 0, Eq{}, {}}}, {}, {0, 5});
    cursor.SetFilterValueUnchecked(0, uint32_t{400});
    cursor.ExecuteUnchecked();
    std::vector<uint32_t> matched;
    for (; !cursor.Eof(); cursor.Next()) {
      matched.push_back(cursor.GetCellUnchecked<0>(kSpillSpec));
    }
    EXPECT_EQ(matched, (std::vector<uint32_t>{400, 401, 402, 403}));
  }

  // 4. IndexScan equality on spilled nullable string column (column 4).
  {
    TypedCursor cursor(&scannable, {FilterSpec{4, 0, Eq{}, {}}}, {}, {0, 4});
    cursor.SetFilterValueUnchecked(0, "name_3");
    cursor.ExecuteUnchecked();
    uint32_t count = 0;
    for (; !cursor.Eof(); cursor.Next()) {
      uint32_t r = cursor.GetCellUnchecked<0>(kSpillSpec);
      EXPECT_EQ(r % 16, 3u);
      EXPECT_NE(r % 5, 0u);
      ++count;
    }
    EXPECT_GT(count, 400u);
  }

  // 5. ArrowSerializer works cleanly over spilled chunks.
  {
    ArrowSerializer serializer(ArrowSerializer::IdColumnMode::kInclude,
                               ArrowCompression::kNone);
    base::StatusOr<size_t> expected_size = serializer.Prepare(indexed, pool);
    ASSERT_OK(expected_size.status());
    size_t total_bytes = 0;
    ASSERT_OK(serializer.Write(indexed, pool, [&](const uint8_t*, size_t n) {
      total_bytes += n;
      return base::OkStatus();
    }));
    EXPECT_EQ(total_bytes, *expected_size);
  }
}

TEST(DataframeSpillTest, ClearAndDestroyReleaseAllBudgetBytes) {
  StringPool pool;
  core::MemoryBudget budget(32u * 1024u, io::CreateLocalFileSystem());
  {
    Dataframe df = Dataframe::CreateFromTypedSpec(kSpillSpec, &pool, &budget);
    for (uint32_t r = 0; r < 6000; ++r) {
      df.InsertUnchecked(kSpillSpec, std::monostate{}, static_cast<int64_t>(r),
                         std::make_optional<int64_t>(r), std::nullopt,
                         std::nullopt, r);
    }
    EXPECT_GT(budget.resident_bytes(), 0u);
    EXPECT_GT(budget.evicted_count(), 0u);

    df.Clear();
    EXPECT_EQ(budget.resident_bytes(), 0u);
    EXPECT_EQ(budget.read_cache_bytes(), 0u);

    // Re-populating after Clear works cleanly.
    for (uint32_t r = 0; r < 5000; ++r) {
      df.InsertUnchecked(kSpillSpec, std::monostate{},
                         static_cast<int64_t>(r) * 2, std::nullopt,
                         std::nullopt, std::nullopt, r);
    }
    EXPECT_EQ(df.GetCellUnchecked<1>(kSpillSpec, 10), 20);
  }
  EXPECT_EQ(budget.resident_bytes(), 0u);
  EXPECT_EQ(budget.read_cache_bytes(), 0u);
}

constexpr auto kSortedSearchSpec = CreateTypedDataframeSpec(
    {"id", "val", "str"},
    CreateTypedColumnSpec(Id{}, NonNull{}, IdSorted{}, NoDuplicates{}),
    CreateTypedColumnSpec(Int64{}, NonNull{}, Sorted{}, HasDuplicates{}),
    CreateTypedColumnSpec(String{}, NonNull{}, Sorted{}, HasDuplicates{}));

TEST(DataframeSpillTest, ColumnSearchSortedFuzzResidentAndSpilled) {
  constexpr uint32_t kRows = 20000;  // ~10 chunks of 2048 rows
  std::mt19937 rng(42);

  std::vector<int64_t> nums(kRows);
  for (uint32_t i = 0; i < kRows; ++i) {
    // Mix of duplicates, runs spanning chunk boundaries, and gaps.
    nums[i] = static_cast<int64_t>(rng() % 500) * 10;
  }
  std::sort(nums.begin(), nums.end());

  std::vector<std::string> strs(kRows);
  for (uint32_t i = 0; i < kRows; ++i) {
    uint32_t k = rng() % 300;
    char buf[16];
    snprintf(buf, sizeof(buf), "str_%04u", k);
    strs[i] = buf;
  }
  std::sort(strs.begin(), strs.end());

  for (bool spilled : {false, true}) {
    StringPool pool;
    std::optional<core::MemoryBudget> budget;
    if (spilled) {
      budget.emplace(32u * 1024u, io::CreateLocalFileSystem());
    }
    Dataframe df = Dataframe::CreateFromTypedSpec(kSortedSearchSpec, &pool,
                                                  budget ? &*budget : nullptr);
    for (uint32_t i = 0; i < kRows; ++i) {
      df.InsertUnchecked(kSortedSearchSpec, std::monostate{}, nums[i],
                         pool.InternString(base::StringView(strs[i])));
    }
    df.Finalize();
    if (spilled) {
      ASSERT_TRUE(df.column(1).HasSpilledChunks());
      ASSERT_TRUE(df.column(2).HasSpilledChunks());
    }

    const RangeOp ops[] = {Eq{}, Lt{}, Le{}, Gt{}, Ge{}};
    for (uint32_t trial = 0; trial < 200; ++trial) {
      uint32_t b = rng() % kRows;
      uint32_t e = b + (rng() % (kRows - b + 1));
      int64_t q = static_cast<int64_t>(rng() % 520) * 10 - 50;
      for (RangeOp op : ops) {
        Range got = df.column(1).SearchSorted(
            op, filter::CastFilterValueResult::Value(q), &pool, {b, e});
        auto lb = static_cast<uint32_t>(
            std::lower_bound(nums.begin() + b, nums.begin() + e, q) -
            nums.begin());
        auto ub = static_cast<uint32_t>(
            std::upper_bound(nums.begin() + b, nums.begin() + e, q) -
            nums.begin());
        Range expected;
        if (op.Is<Eq>()) {
          expected = {lb, ub};
        } else if (op.Is<Lt>()) {
          expected = {b, lb};
        } else if (op.Is<Le>()) {
          expected = {b, ub};
        } else if (op.Is<Gt>()) {
          expected = {ub, e};
        } else {
          expected = {lb, e};
        }
        if (expected.empty()) {
          ASSERT_TRUE(got.empty()) << "spilled=" << spilled;
        } else {
          ASSERT_EQ(got.b, expected.b) << "spilled=" << spilled;
          ASSERT_EQ(got.e, expected.e) << "spilled=" << spilled;
        }
      }

      uint32_t sk = rng() % 310;
      char buf[16];
      snprintf(buf, sizeof(buf), "str_%04u", sk);
      std::string sq(buf);
      for (RangeOp op : ops) {
        Range got = df.column(2).SearchSorted(
            op, filter::CastFilterValueResult::Value(sq.c_str()), &pool,
            {b, e});
        auto lb = static_cast<uint32_t>(
            std::lower_bound(strs.begin() + b, strs.begin() + e, sq) -
            strs.begin());
        auto ub = static_cast<uint32_t>(
            std::upper_bound(strs.begin() + b, strs.begin() + e, sq) -
            strs.begin());
        Range expected;
        if (op.Is<Eq>()) {
          expected = {lb, ub};
        } else if (op.Is<Lt>()) {
          expected = {b, lb};
        } else if (op.Is<Le>()) {
          expected = {b, ub};
        } else if (op.Is<Gt>()) {
          expected = {ub, e};
        } else {
          expected = {lb, e};
        }
        if (expected.empty()) {
          ASSERT_TRUE(got.empty()) << "spilled=" << spilled;
        } else {
          ASSERT_EQ(got.b, expected.b) << "spilled=" << spilled;
          ASSERT_EQ(got.e, expected.e) << "spilled=" << spilled;
        }
      }
    }

    // Verify coarse chunk-bounds binary search avoids reading non-boundary
    // chunks from disk: searching for an out-of-range value reads 0 chunks,
    // and searching for an in-range value reads at most 1 chunk.
    if (spilled) {
      uint64_t misses_before = budget->read_cache_misses();
      Range low_miss = df.column(1).SearchSorted(
          Eq{}, filter::CastFilterValueResult::Value(int64_t{-1000}), &pool,
          {0, kRows});
      EXPECT_EQ(low_miss.b, 0u);
      EXPECT_EQ(low_miss.e, 0u);
      Range high_miss = df.column(1).SearchSorted(
          Eq{}, filter::CastFilterValueResult::Value(int64_t{999999}), &pool,
          {0, kRows});
      EXPECT_EQ(high_miss.b, kRows);
      EXPECT_EQ(high_miss.e, kRows);
      EXPECT_EQ(budget->read_cache_misses(), misses_before);
    }
  }
}

TEST(DataframeSpillTest, ColumnSearchIndexEqualFuzzResidentAndSpilled) {
  constexpr uint32_t kRows = 12000;
  std::mt19937 rng(123);

  std::vector<std::optional<uint32_t>> vals(kRows);
  for (uint32_t i = 0; i < kRows; ++i) {
    // ~20% non-null so finished chunks compact to sparse.
    if (rng() % 5 == 0) {
      vals[i] = static_cast<uint32_t>(rng() % 100);
    }
  }

  // Permutation sorting rows with NULLs first, then ascending value, then row.
  std::vector<uint32_t> perm(kRows);
  std::iota(perm.begin(), perm.end(), 0u);
  std::stable_sort(perm.begin(), perm.end(), [&](uint32_t a, uint32_t b) {
    if (!vals[a].has_value() && !vals[b].has_value())
      return false;
    if (!vals[a].has_value())
      return true;
    if (!vals[b].has_value())
      return false;
    return *vals[a] < *vals[b];
  });

  for (bool spilled : {false, true}) {
    StringPool pool;
    std::optional<core::MemoryBudget> budget;
    if (spilled) {
      budget.emplace(16u * 1024u, io::CreateLocalFileSystem());
    }
    Dataframe df = Dataframe::CreateFromTypedSpec(kSpillSpec, &pool,
                                                  budget ? &*budget : nullptr);
    for (uint32_t i = 0; i < kRows; ++i) {
      df.InsertUnchecked(kSpillSpec, std::monostate{}, static_cast<int64_t>(i),
                         std::nullopt, vals[i], std::nullopt, i);
    }
    df.Finalize();
    if (spilled) {
      ASSERT_TRUE(df.column(3).HasSpilledChunks());
    }

    base::Span<const uint32_t> entries(perm.data(), perm.data() + perm.size());
    for (uint32_t target = 0; target < 105; ++target) {
      base::Span<const uint32_t> got = df.column(3).SearchIndexEqual(
          filter::CastFilterValueResult::Value(target), &pool, entries);
      std::vector<uint32_t> expected;
      for (uint32_t r : perm) {
        if (vals[r].has_value() && *vals[r] == target) {
          expected.push_back(r);
        }
      }
      ASSERT_EQ(std::vector<uint32_t>(got.b, got.e), expected)
          << "spilled=" << spilled << " target=" << target;
    }
  }
}

}  // namespace
}  // namespace perfetto::trace_processor::core::dataframe
