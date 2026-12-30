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
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/string_view.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/limit.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/pipeline.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/sort.h"
#include "src/trace_processor/core/exec/test_utils.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core::exec {
namespace {

FlexVector<Pipeline::Step> Limited(ObjectArena& arena,
                                   std::optional<uint64_t> limit,
                                   uint64_t offset) {
  FlexVector<Pipeline::Step> steps;
  steps.push_back(arena.New<Limit>(limit, offset));
  return steps;
}

std::vector<int64_t> Read(RowCursor& cursor) {
  std::vector<int64_t> values;
  for (bool more = cursor.Open(); more; more = cursor.Next()) {
    values.push_back(cursor.Value<int64_t>(1));
  }
  return values;
}

// The rows kept span batches, and each run counts from the first row.
TEST(LimitTest, KeepsTheRowsAfterTheOffset) {
  ObjectArena arena;
  test::ArraySource source(test::Sequence(5000));
  Pipeline pipeline(source, Limited(arena, 2000, 2047));
  RowCursor cursor(pipeline);
  for (uint32_t run = 0; run < 2; ++run) {
    std::vector<int64_t> values = Read(cursor);
    ASSERT_EQ(values.size(), 2000u);
    EXPECT_EQ(values.front(), 2047);
    EXPECT_EQ(values.back(), 4046);
    EXPECT_TRUE(cursor.status().ok());
  }
}

// Once it has its rows, nothing more is read: the source fails if asked for
// a second batch.
TEST(LimitTest, StopsReadingOnceItHasItsRows) {
  ObjectArena arena;
  test::FailingSource source;
  Pipeline enough(source, Limited(arena, 2, 0));
  RowCursor first(enough);
  EXPECT_THAT(Read(first), testing::ElementsAre(1, 2));
  EXPECT_TRUE(first.status().ok());

  Pipeline more(source, Limited(arena, 3, 0));
  RowCursor second(more);
  Read(second);
  EXPECT_FALSE(second.status().ok());
}

}  // namespace

namespace {

// Runs batches of two Int64 columns, a group and a value, through a LimitPer
// on the group.
struct Batches {
  Batches(std::optional<uint32_t> limit, uint32_t offset)
      : op({0}, limit, offset), state(op.MakeState(context)) {}

  // The values kept from rows (group, value), in order.
  std::vector<int64_t> Process(std::vector<int64_t> groups,
                               std::vector<int64_t> values) {
    kept_alive.push_back(std::move(groups));
    const int64_t* g = kept_alive.back().data();
    kept_alive.push_back(std::move(values));
    RowBatch in;
    in.AddBorrowedColumn(ColumnView::Reference(StorageType{Int64{}}, g));
    in.AddBorrowedColumn(
        ColumnView::Reference(StorageType{Int64{}}, kept_alive.back().data()));
    in.SetRowCount(static_cast<uint32_t>(kept_alive.back().size()));
    EXPECT_TRUE(test::ProcessCopy(op, in, out, *state))
        << state->context().error().message();
    return test::ReadColumn<int64_t>(out, 1);
  }

  Context context;
  LimitPer op;
  OperatorState* state;
  // Kept alive, as the batches borrow them.
  std::vector<std::vector<int64_t>> kept_alive;
  RowBatch out;
};

TEST(LimitPerTest, KeepsTheFirstRowsOfEachGroupInOrder) {
  Batches run(2, 0);
  EXPECT_THAT(run.Process({1, 2, 1, 1, 2, 3, 2}, {10, 20, 11, 12, 21, 30, 22}),
              testing::ElementsAre(10, 20, 11, 21, 30));
}

TEST(LimitPerTest, CountsCarryAcrossBatches) {
  Batches run(2, 0);
  EXPECT_THAT(run.Process({1, 2}, {10, 20}), testing::ElementsAre(10, 20));
  EXPECT_THAT(run.Process({2, 1, 3}, {21, 11, 30}),
              testing::ElementsAre(21, 11, 30));
  EXPECT_THAT(run.Process({1, 2, 3}, {12, 22, 31}), testing::ElementsAre(31));
  EXPECT_THAT(run.Process({1, 2}, {13, 23}), testing::IsEmpty());
}

TEST(LimitPerTest, OffsetSkipsTheFirstRowsOfEachGroup) {
  Batches run(1, 1);
  EXPECT_THAT(run.Process({1, 1, 2, 1, 2, 2}, {10, 11, 20, 12, 21, 22}),
              testing::ElementsAre(11, 21));
}

TEST(LimitPerTest, NoLimitKeepsEveryRowAfterTheOffset) {
  Batches run(std::nullopt, 1);
  EXPECT_THAT(run.Process({1, 1, 2, 1, 2}, {10, 11, 20, 12, 21}),
              testing::ElementsAre(11, 12, 21));
}

TEST(LimitPerTest, ZeroKeepsNothing) {
  Batches run(0, 0);
  EXPECT_THAT(run.Process({1, 2}, {10, 20}), testing::IsEmpty());
}

TEST(LimitPerTest, GroupsAgreeOnEveryColumnAndNullsAreOneGroup) {
  StringPool pool;
  StringPool::Id a = pool.InternString("a");
  StringPool::Id b = pool.InternString("b");
  std::vector<int64_t> ints = {1, 1, 1, 0, 0, 1};
  ChunkBits valid = ChunkBits::CreateWithSize(6);
  for (uint32_t i : {0u, 1u, 2u, 5u}) {
    valid.set(i);
  }
  std::vector<StringPool::Id> strings = {a, b, a, a, a, a};
  RowBatch in;
  in.AddBorrowedColumn(
      ColumnView::Reference(StorageType{Int64{}}, ints.data(), &valid));
  in.AddBorrowedColumn(
      ColumnView::Reference(StorageType{String{}}, strings.data()));
  in.SetRowCount(6);

  Context context;
  LimitPer op({0, 1}, 1, 0);
  OperatorState* state = op.MakeState(context);
  RowBatch out;
  ASSERT_TRUE(test::ProcessCopy(op, in, out, *state));
  EXPECT_THAT(test::ReadNullableColumn<int64_t>(out, 0),
              testing::ElementsAre(1, 1, std::nullopt));
  EXPECT_THAT(test::ReadColumn<StringPool::Id>(out, 1),
              testing::ElementsAre(a, b, a));
}

// A batch whose earlier steps dropped rows is read through its selection.
TEST(LimitPerTest, OnlyTheRowsKeptAreRead) {
  std::vector<int64_t> values = {7, 1, 7, 1, 1};
  RowBatch in;
  in.AddBorrowedColumn(
      ColumnView::Reference(StorageType{Int64{}}, values.data()));
  in.SetRowCount(5);
  std::vector<uint32_t> kept = {1, 2, 3, 4};
  in.mutable_selection().Keep(
      base::Span<const uint32_t>(kept.data(), kept.data() + kept.size()));

  Context context;
  LimitPer op({0}, 1, 0);
  OperatorState* state = op.MakeState(context);
  RowBatch out;
  ASSERT_TRUE(test::ProcessCopy(op, in, out, *state));
  EXPECT_THAT(test::ReadColumn<int64_t>(out, 0), testing::ElementsAre(1, 7));
}

TEST(LimitPerTest, AColumnChangingKindFailsTheRun) {
  std::vector<int64_t> ints = {1};
  std::vector<double> doubles = {1.0};
  RowBatch of_ints;
  of_ints.AddBorrowedColumn(
      ColumnView::Reference(StorageType{Int64{}}, ints.data()));
  of_ints.SetRowCount(1);
  RowBatch of_doubles;
  of_doubles.AddBorrowedColumn(
      ColumnView::Reference(StorageType{Double{}}, doubles.data()));
  of_doubles.SetRowCount(1);

  Context context;
  LimitPer op({0}, 1, 0);
  OperatorState* state = op.MakeState(context);
  RowBatch out;
  ASSERT_TRUE(test::ProcessCopy(op, of_ints, out, *state));
  EXPECT_FALSE(test::ProcessCopy(op, of_doubles, out, *state));
  EXPECT_THAT(state->context().error().message(),
              testing::HasSubstr(
                  "LIMIT ... PER: key 1 must be a column holding one type"));

  // A new run starts with no rows seen.
  test::NewRun(state->context());
  ASSERT_TRUE(test::ProcessCopy(op, of_doubles, out, *state));
  ASSERT_TRUE(test::ProcessCopy(op, of_doubles, out, *state));
  EXPECT_EQ(out.size(), 0u);
  test::NewRun(state->context());
  ASSERT_TRUE(test::ProcessCopy(op, of_doubles, out, *state));
  EXPECT_EQ(out.size(), 1u);
}

}  // namespace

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
  const std::vector<ChunkBits>* validity = nullptr;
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
      const auto* bytes = static_cast<const uint8_t*>(column.data) +
                          uint64_t{at} * ValueWidth(column.type);
      const ChunkBits* validity =
          column.validity ? &(*column.validity)[i] : nullptr;
      batch.AddBorrowedColumn(
          ColumnView::Reference(column.type, bytes, validity));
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
                                    std::vector<ChunkBits>* valid) {
  std::vector<StringPool::Id> strings(rows);
  uint32_t chunks = (rows + kMaxBatchRows - 1) / kMaxBatchRows;
  valid->assign(chunks, {});
  for (uint32_t c = 0; c < chunks; ++c) {
    uint32_t len = std::min(kMaxBatchRows, rows - c * kMaxBatchRows);
    (*valid)[c] = ChunkBits::CreateWithSize(len, true);
  }
  for (uint32_t i = 0; i < rows; ++i) {
    if (i % 97 == 5) {
      strings[i] = StringPool::Id::Null();
      (*valid)[i / kMaxBatchRows].clear(i % kMaxBatchRows);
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
  std::vector<ChunkBits> valid;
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
  std::vector<ChunkBits> valid;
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
