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

#include "src/trace_processor/core/exec/top_k.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/string_view.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/column_view.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/pipeline.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/selection.h"
#include "src/trace_processor/core/exec/sort.h"
#include "src/trace_processor/core/exec/test_utils.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core::exec {
namespace {

// The ids `breaker` outputs of `source`, run as a plan runs it.
std::vector<uint32_t> RunOn(const Source& source, const Breaker* breaker) {
  test::AfterBreaker run(source, {}, breaker);
  std::vector<uint32_t> ids;
  base::Status status = run.Drain([&](const RowBatch& batch) {
    for (uint32_t id : test::ReadColumn<uint32_t>(batch, 0)) {
      ids.push_back(id);
    }
  });
  EXPECT_TRUE(status.ok()) << status.message();
  return ids;
}

std::vector<uint32_t> FirstSorted(const Source& source,
                                  FlexVector<SortKey> keys,
                                  uint32_t count) {
  ObjectArena arena;
  std::vector<uint32_t> ids =
      RunOn(source, arena.New<Sort>(SortSpec{std::move(keys)}));
  ids.resize(std::min<size_t>(count, ids.size()));
  return ids;
}

TEST(TopKTest, OutputsTheFirstRowsAsSortOrdersThem) {
  ObjectArena arena;
  constexpr uint32_t kRows = kMaxBatchRows * 5 + 7;
  std::vector<int64_t> values(kRows);
  for (uint32_t i = 0; i < kRows; ++i) {
    // Many ties, so the rows kept must be the ones a stable sort puts first.
    values[i] = (i * 7919) % 101;
  }
  test::ArraySource source(values);
  for (uint32_t count : {0u, 1u, 3u, kMaxBatchRows + 5, kRows, kRows + 10}) {
    for (bool descending : {false, true}) {
      EXPECT_EQ(RunOn(source, arena.New<TopK>(
                                  TopKSpec{{{1, descending}}, nullptr, count})),
                FirstSorted(source, {{1, descending}}, count))
          << "count " << count << " descending " << descending;
    }
  }
}

// Every row of a descending input comes before the cutoff, so it prunes on
// every batch.
TEST(TopKTest, OutputsTheFirstRowsOfADescendingInput) {
  ObjectArena arena;
  constexpr uint32_t kRows = kMaxBatchRows * 4;
  std::vector<int64_t> values(kRows);
  for (uint32_t i = 0; i < kRows; ++i) {
    values[i] = kRows - i;
  }
  test::ArraySource source(values);
  EXPECT_EQ(RunOn(source, arena.New<TopK>(TopKSpec{{{1, false}}, nullptr, 10})),
            FirstSorted(source, {{1, false}}, 10));
}

struct Column {
  StorageType type;
  const void* data;
  const BitVector* validity = nullptr;
};

// Adds to `ids` the ids `breaker` outputs from `rows` rows of an id column
// then `columns`. Returns whether it succeeded.
bool RunBatchesInto(const Breaker* breaker,
                    uint32_t rows,
                    base::Span<const Column> columns,
                    std::vector<uint32_t>* ids) {
  std::vector<RowBatch> batches((rows + kMaxBatchRows - 1) / kMaxBatchRows);
  std::vector<const RowBatch*> in;
  for (uint32_t at = 0, i = 0; at < rows; at += kMaxBatchRows, ++i) {
    RowBatch& batch = batches[i];
    batch.AddBorrowedColumn(ColumnView::Sequence(nullptr, at));
    for (const Column& column : columns) {
      batch.AddBorrowedColumn(
          ColumnView::Reference(column.type, column.data, column.validity, at));
    }
    batch.SetRowCount(std::min(kMaxBatchRows, rows - at));
    in.push_back(&batch);
  }
  test::BatchesSource source(std::move(in));
  test::AfterBreaker run(source, {}, breaker);
  return run
      .Drain([&](const RowBatch& batch) {
        for (uint32_t id : test::ReadColumn<uint32_t>(batch, 0)) {
          ids->push_back(id);
        }
      })
      .ok();
}

std::vector<uint32_t> RunBatches(const Breaker* breaker,
                                 uint32_t rows,
                                 base::Span<const Column> columns) {
  std::vector<uint32_t> ids;
  EXPECT_TRUE(RunBatchesInto(breaker, rows, columns, &ids));
  return ids;
}

// Strings, a few of them null, with many ties.
std::vector<StringPool::Id> Strings(StringPool& pool,
                                    uint32_t rows,
                                    BitVector* valid) {
  std::vector<StringPool::Id> strings(rows);
  *valid = BitVector::CreateWithSize(rows, true);
  for (uint32_t i = 0; i < rows; ++i) {
    if (i % 97 == 5) {
      strings[i] = StringPool::Id::Null();
      valid->clear(i);
      continue;
    }
    strings[i] = pool.InternString(
        base::StringView(std::to_string((rows - i) * 31 % 977)));
  }
  return strings;
}

// String keys are compared to the cutoff by their contents, nulls first
// ascending and last descending, as Sort orders them.
TEST(TopKTest, OutputsTheFirstStrings) {
  ObjectArena arena;
  StringPool pool;
  constexpr uint32_t kRows = kMaxBatchRows * 3;
  BitVector valid;
  std::vector<StringPool::Id> strings = Strings(pool, kRows, &valid);
  std::vector<Column> columns = {
      {StorageType{String{}}, strings.data(), &valid}};
  for (uint32_t count : {1u, 10u, 40u}) {
    for (bool descending : {false, true}) {
      auto sort = arena.New<Sort>(SortSpec{{{1, descending}}, &pool});
      std::vector<uint32_t> expected = RunBatches(sort, kRows, columns);
      expected.resize(count);
      auto top = arena.New<TopK>(TopKSpec{{{1, descending}}, &pool, count});
      EXPECT_EQ(RunBatches(top, kRows, columns), expected)
          << "count " << count << " descending " << descending;
    }
  }
}

// With a string key and a number key, each is compared to the cutoff's in
// turn.
TEST(TopKTest, OutputsTheFirstRowsByStringAndNumberKeys) {
  ObjectArena arena;
  StringPool pool;
  constexpr uint32_t kRows = kMaxBatchRows * 6;
  BitVector valid;
  std::vector<StringPool::Id> strings = Strings(pool, kRows, &valid);
  std::vector<int64_t> numbers(kRows);
  for (uint32_t i = 0; i < kRows; ++i) {
    numbers[i] = (i * 7919) % 13;
  }
  std::vector<Column> columns = {
      {StorageType{String{}}, strings.data(), &valid},
      {StorageType{Int64{}}, numbers.data()}};
  std::vector<std::vector<SortKey>> orders = {{{1, false}, {2, true}},
                                              {{2, false}, {1, true}},
                                              {{1, true}, {2, false}}};
  for (const std::vector<SortKey>& keys : orders) {
    for (uint32_t count : {1u, 50u, 3000u}) {
      auto sort =
          arena.New<Sort>(SortSpec{FlexVector<SortKey>::CopyOf(keys), &pool});
      std::vector<uint32_t> expected = RunBatches(sort, kRows, columns);
      expected.resize(count);
      auto top = arena.New<TopK>(
          TopKSpec{FlexVector<SortKey>::CopyOf(keys), &pool, count});
      EXPECT_EQ(RunBatches(top, kRows, columns), expected)
          << "count " << count << " first key " << keys[0].column;
    }
  }
}

// Pruning appends the rows kept again, with a column no later step reads
// held as nulls.
TEST(TopKTest, PrunesRowsWithAColumnNotHeld) {
  ObjectArena arena;
  constexpr uint32_t kRows = kMaxBatchRows * 4;
  std::vector<int64_t> keys(kRows);
  for (uint32_t i = 0; i < kRows; ++i) {
    keys[i] = (i * 7919) % 1009;
  }
  std::vector<Column> columns = {{StorageType{Int64{}}, keys.data()},
                                 {StorageType{Int64{}}, keys.data()}};
  auto sort = arena.New<Sort>(SortSpec{{{1, false}}});
  std::vector<uint32_t> expected = RunBatches(sort, kRows, columns);
  expected.resize(5);
  auto top = arena.New<TopK>(TopKSpec{{{1, false}}, nullptr, 5});
  top->SetUnreadColumns(test::Bits({false, false, true}));
  EXPECT_EQ(RunBatches(top, kRows, columns), expected);
}

// No row is output, but a key which cannot be sorted by is still an error.
TEST(TopKTest, ChecksTheKeysWhenOutputtingNoRows) {
  ObjectArena arena;
  StringPool pool;
  std::vector<StringPool::Id> strings(4, pool.InternString("a"));
  // Without a pool, a string key cannot be sorted by.
  auto top = arena.New<TopK>(TopKSpec{{{1, false}}, nullptr, 0});
  std::vector<uint32_t> ids;
  Column columns[] = {{StorageType{String{}}, strings.data()}};
  EXPECT_FALSE(RunBatchesInto(top, 4, columns, &ids));
}

}  // namespace
}  // namespace perfetto::trace_processor::core::exec
