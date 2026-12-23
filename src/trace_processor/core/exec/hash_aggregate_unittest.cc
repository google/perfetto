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

#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/aggregate_function.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/functions.h"
#include "src/trace_processor/core/exec/hash_aggregate.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/test_utils.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/core/util/object_arena.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core::exec {
namespace {

// Returns the group numbers for a batch of `count` rows of `columns`.
std::vector<uint32_t> Groups(GroupTable& table,
                             std::vector<ColumnView> columns,
                             uint32_t count,
                             bool create) {
  RowBatch batch;
  std::vector<uint32_t> keys;
  for (ColumnView& column : columns) {
    keys.push_back(batch.column_count());
    batch.AddBorrowedColumn(column);
  }
  batch.SetRowCount(count);
  std::vector<uint32_t> groups(count);
  EXPECT_EQ(create ? table.FindOrCreate(batch, keys, groups.data())
                   : table.Find(batch, keys, groups.data()),
            std::nullopt);
  return groups;
}

TEST(GroupTableTest, NumbersKeysInTheOrderFirstSeen) {
  GroupTable table;
  std::vector<int64_t> keys = {7, 3, 7, 9, 3};
  EXPECT_THAT(
      Groups(table, {ColumnView::Reference(StorageType{Int64{}}, keys.data())},
             5, /*create=*/true),
      testing::ElementsAre(0, 1, 0, 2, 1));
  // A later batch gets the same numbers for keys seen in an earlier one.
  std::vector<int64_t> more = {9, 11};
  EXPECT_THAT(
      Groups(table, {ColumnView::Reference(StorageType{Int64{}}, more.data())},
             2, /*create=*/true),
      testing::ElementsAre(2, 3));
  EXPECT_EQ(table.size(), 4u);
}

// Integers of different widths are equal if their values are. Nulls equal
// each other but not zero. -0.0 is 0.0, as in SQLite. Strings
// compare by id. A key of several columns matches only if all columns do.
TEST(GroupTableTest, WhichKeysAgree) {
  {
    GroupTable table;
    std::vector<int64_t> wide = {5, 6};
    std::vector<uint32_t> narrow = {6, 5};
    Groups(table, {ColumnView::Reference(StorageType{Int64{}}, wide.data())}, 2,
           /*create=*/true);
    EXPECT_THAT(
        Groups(table,
               {ColumnView::Reference(StorageType{Uint32{}}, narrow.data())}, 2,
               /*create=*/true),
        testing::ElementsAre(1, 0));
  }
  {
    GroupTable table;
    std::vector<int64_t> keys = {0, 0, 0, 4};
    BitVector valid = BitVector::CreateWithSize(4, true);
    valid.clear(1);
    valid.clear(2);
    EXPECT_THAT(Groups(table,
                       {ColumnView::Reference(StorageType{Int64{}}, keys.data(),
                                              &valid)},
                       4, /*create=*/true),
                testing::ElementsAre(0, 1, 1, 2));
  }
  {
    GroupTable table;
    std::vector<double> keys = {1.5, -0.0, 0.0, 1.5};
    EXPECT_THAT(
        Groups(table,
               {ColumnView::Reference(StorageType{Double{}}, keys.data())}, 4,
               /*create=*/true),
        testing::ElementsAre(0, 1, 1, 0));
  }
  {
    GroupTable table;
    std::vector<StringPool::Id> keys = {
        StringPool::Id::Raw(4), StringPool::Id::Raw(2), StringPool::Id::Raw(4)};
    EXPECT_THAT(
        Groups(table,
               {ColumnView::Reference(StorageType{String{}}, keys.data())}, 3,
               /*create=*/true),
        testing::ElementsAre(0, 1, 0));
  }
  {
    GroupTable table;
    std::vector<int64_t> a = {1, 1, 2, 1};
    std::vector<int64_t> b = {1, 2, 1, 1};
    EXPECT_THAT(Groups(table,
                       {ColumnView::Reference(StorageType{Int64{}}, a.data()),
                        ColumnView::Reference(StorageType{Int64{}}, b.data())},
                       4, /*create=*/true),
                testing::ElementsAre(0, 1, 2, 0));
  }
}

// A batch whose key column has no nulls takes a fast path which skips the
// null bits, relying on a null group's salt differing from that of key 0.
TEST(GroupTableTest, ZeroAfterNullInEarlierBatch) {
  GroupTable table;
  std::vector<int64_t> keys = {0, 5};
  BitVector valid = BitVector::CreateWithSize(2, true);
  valid.clear(0);
  EXPECT_THAT(
      Groups(table,
             {ColumnView::Reference(StorageType{Int64{}}, keys.data(), &valid)},
             2, /*create=*/true),
      testing::ElementsAre(0, 1));
  std::vector<int64_t> zero = {0, 5};
  EXPECT_THAT(
      Groups(table, {ColumnView::Reference(StorageType{Int64{}}, zero.data())},
             2, /*create=*/true),
      testing::ElementsAre(2, 1));
}

// Nulls are read 64 rows at a time: those at the edges of a word and in a
// partial last word are found.
TEST(GroupTableTest, NullsAcrossWords) {
  for (bool strings : {false, true}) {
    GroupTable table;
    constexpr uint32_t kCount = 130;
    std::vector<int64_t> ints(kCount);
    std::vector<StringPool::Id> ids(kCount);
    BitVector valid = BitVector::CreateWithSize(kCount, true);
    for (uint32_t i = 0; i < kCount; ++i) {
      ints[i] = i + 1;
      ids[i] = StringPool::Id::Raw(i + 1);
    }
    for (uint32_t i : {0u, 63u, 64u, 127u, 129u}) {
      valid.clear(i);
    }
    ColumnView column =
        strings
            ? ColumnView::Reference(StorageType{String{}}, ids.data(), &valid)
            : ColumnView::Reference(StorageType{Int64{}}, ints.data(), &valid);
    std::vector<uint32_t> groups =
        Groups(table, {column}, kCount, /*create=*/true);
    // Null rows share the first group. Every other row has its own.
    uint32_t next = 1;
    for (uint32_t i = 0; i < kCount; ++i) {
      bool null = !valid.is_set(i);
      ASSERT_EQ(groups[i], null ? 0u : next++) << "row " << i;
    }
  }
}

TEST(GroupTableTest, GrowsPastManyGroups) {
  GroupTable table;
  std::vector<int64_t> keys(2048);
  for (uint32_t batch = 0; batch < 16; ++batch) {
    for (uint32_t i = 0; i < 2048; ++i) {
      keys[i] = int64_t{batch * 2048 + i} * 7919;
    }
    std::vector<uint32_t> groups = Groups(
        table, {ColumnView::Reference(StorageType{Int64{}}, keys.data())}, 2048,
        /*create=*/true);
    for (uint32_t i = 0; i < 2048; ++i) {
      ASSERT_EQ(groups[i], batch * 2048 + i);
    }
  }
  // Every key is still found after the table grows.
  std::vector<int64_t> first = {0, 7919};
  EXPECT_THAT(
      Groups(table, {ColumnView::Reference(StorageType{Int64{}}, first.data())},
             2, /*create=*/true),
      testing::ElementsAre(0, 1));
}

TEST(GroupTableTest, FindAddsNoGroup) {
  constexpr uint32_t kNo = GroupTable::kNoGroup;
  {
    GroupTable table;
    std::vector<int64_t> keys = {7, 3};
    Groups(table, {ColumnView::Reference(StorageType{Int64{}}, keys.data())}, 2,
           /*create=*/true);
    std::vector<uint32_t> probe = {3, 8, 7, 3};
    EXPECT_THAT(
        Groups(table,
               {ColumnView::Reference(StorageType{Uint32{}}, probe.data())}, 4,
               /*create=*/false),
        testing::ElementsAre(1, kNo, 0, 1));
    EXPECT_EQ(table.size(), 2u);
  }
  {
    // A null key finds the null group only if the table holds one.
    GroupTable table;
    std::vector<int64_t> keys = {0, 5};
    BitVector valid = BitVector::CreateWithSize(2, true);
    valid.clear(0);
    Groups(table,
           {ColumnView::Reference(StorageType{Int64{}}, keys.data(), &valid)},
           2, /*create=*/true);
    std::vector<int64_t> probe = {0, 0, 5};
    BitVector probe_valid = BitVector::CreateWithSize(3, true);
    probe_valid.clear(1);
    EXPECT_THAT(Groups(table,
                       {ColumnView::Reference(StorageType{Int64{}},
                                              probe.data(), &probe_valid)},
                       3, /*create=*/false),
                testing::ElementsAre(kNo, 0, 1));
    EXPECT_EQ(table.size(), 2u);
  }
}

// A null string is a null key.
TEST(GroupTableTest, NullStringsAreNull) {
  GroupTable table;
  std::vector<StringPool::Id> keys = {StringPool::Id::Null(),
                                      StringPool::Id::Raw(4)};
  EXPECT_THAT(
      Groups(table, {ColumnView::Reference(StorageType{String{}}, keys.data())},
             2, /*create=*/true),
      testing::ElementsAre(0, 1));
  EXPECT_TRUE(table.HasNull(0));
  EXPECT_FALSE(table.HasNull(1));
}

}  // namespace

namespace {

// Runs batches of one Int64 column through a Distinct over it.
struct Batches {
  Batches() : op({0}), state(op.MakeState(context)) {}

  // The values kept from `values`, in order.
  std::vector<int64_t> Process(std::vector<int64_t> values) {
    batches.push_back(std::move(values));
    RowBatch in;
    in.AddBorrowedColumn(
        ColumnView::Reference(StorageType{Int64{}}, batches.back().data()));
    in.SetRowCount(static_cast<uint32_t>(batches.back().size()));
    EXPECT_TRUE(test::ProcessCopy(op, in, out, *state))
        << state->context().error().message();
    return test::ReadColumn<int64_t>(out, 0);
  }

  Context context;
  Distinct op;
  OperatorState* state;
  // Kept alive, as the batches borrow them.
  std::vector<std::vector<int64_t>> batches;
  RowBatch out;
};

TEST(DistinctTest, KeepsTheFirstOfEachValueInOrder) {
  Batches run;
  EXPECT_THAT(run.Process({3, 1, 3, 2, 1, 2}), ::testing::ElementsAre(3, 1, 2));
}

TEST(DistinctTest, ValuesSeenInEarlierBatchesAreDropped) {
  Batches run;
  EXPECT_THAT(run.Process({1, 2}), ::testing::ElementsAre(1, 2));
  EXPECT_THAT(run.Process({2, 3, 1, 3}), ::testing::ElementsAre(3));
  EXPECT_THAT(run.Process({1, 2, 3}), ::testing::IsEmpty());
}

TEST(DistinctTest, RowsAreEqualOnlyIfEveryColumnIs) {
  StringPool pool;
  StringPool::Id a = pool.InternString("a");
  StringPool::Id b = pool.InternString("b");
  std::vector<int64_t> ints = {1, 1, 1, 2, 2};
  std::vector<StringPool::Id> strings = {a, b, a, a, a};
  RowBatch in;
  in.AddBorrowedColumn(
      ColumnView::Reference(StorageType{Int64{}}, ints.data()));
  in.AddBorrowedColumn(
      ColumnView::Reference(StorageType{String{}}, strings.data()));
  in.SetRowCount(5);

  Context context;
  Distinct op({0, 1});
  OperatorState* state = op.MakeState(context);
  RowBatch out;
  ASSERT_TRUE(test::ProcessCopy(op, in, out, *state));
  EXPECT_THAT(test::ReadColumn<int64_t>(out, 0),
              ::testing::ElementsAre(1, 1, 2));
  EXPECT_THAT(test::ReadColumn<StringPool::Id>(out, 1),
              ::testing::ElementsAre(a, b, a));
}

// As in SQL's DISTINCT, nulls equal each other but not zero, and 0.0 equals
// -0.0.
TEST(DistinctTest, NullsAreOneValueAndZeroesAreEqual) {
  std::vector<double> values = {0.0, 0.0, -0.0, 1.5, 0.0};
  BitVector valid = BitVector::CreateWithSize(5);
  valid.set(1);
  valid.set(2);
  valid.set(3);
  RowBatch in;
  in.AddBorrowedColumn(
      ColumnView::Reference(StorageType{Double{}}, values.data(), &valid));
  in.SetRowCount(5);

  Context context;
  Distinct op({0});
  OperatorState* state = op.MakeState(context);
  RowBatch out;
  ASSERT_TRUE(test::ProcessCopy(op, in, out, *state));
  EXPECT_THAT(test::ReadNullableColumn<double>(out, 0),
              ::testing::ElementsAre(std::nullopt, 0.0, 1.5));
}

// A batch whose earlier steps dropped rows is read through its selection.
TEST(DistinctTest, OnlyTheRowsKeptAreRead) {
  std::vector<int64_t> values = {7, 1, 7, 2, 1};
  RowBatch in;
  in.AddBorrowedColumn(
      ColumnView::Reference(StorageType{Int64{}}, values.data()));
  in.SetRowCount(5);
  std::vector<uint32_t> kept = {1, 3, 4};
  in.mutable_selection().Keep(
      base::Span<const uint32_t>(kept.data(), kept.data() + kept.size()));

  Context context;
  Distinct op({0});
  OperatorState* state = op.MakeState(context);
  RowBatch out;
  ASSERT_TRUE(test::ProcessCopy(op, in, out, *state));
  EXPECT_THAT(test::ReadColumn<int64_t>(out, 0), ::testing::ElementsAre(1, 2));
}

TEST(DistinctTest, AColumnChangingKindFailsTheRun) {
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
  Distinct op({0});
  OperatorState* state = op.MakeState(context);
  RowBatch out;
  ASSERT_TRUE(test::ProcessCopy(op, of_ints, out, *state));
  EXPECT_FALSE(test::ProcessCopy(op, of_doubles, out, *state));
  EXPECT_THAT(state->context().error().message(),
              ::testing::HasSubstr(
                  "DISTINCT: key 1 must be a column holding one type"));

  // A new run starts with nothing seen.
  test::NewRun(state->context());
  EXPECT_TRUE(state->context().error().ok());
  ASSERT_TRUE(test::ProcessCopy(op, of_doubles, out, *state));
  ASSERT_TRUE(test::ProcessCopy(op, of_doubles, out, *state));
  EXPECT_EQ(out.size(), 0u);
  test::NewRun(state->context());
  ASSERT_TRUE(test::ProcessCopy(op, of_doubles, out, *state));
  EXPECT_EQ(out.size(), 1u);
}

}  // namespace

namespace {

using Columns = std::vector<std::vector<std::optional<int64_t>>>;

// Runs `spec` over `batches`, ending a pipeline in it as a plan does. Returns
// each column of the one batch it outputs, none if it failed, with how it
// ended in `status`.
Columns Aggregate(const HashAggregateSpec& spec,
                  std::vector<const RowBatch*> batches,
                  base::Status* status = nullptr) {
  ObjectArena arena;
  test::BatchesSource source(std::move(batches));
  test::AfterBreaker run(source, {},
                         arena.New<HashAggregate>(HashAggregateSpec{
                             FlexVector<uint32_t>::CopyOf(spec.key_columns),
                             FlexVector<AggregateCall>::CopyOf(spec.aggregates),
                             spec.dense_key_index}));
  Columns out;
  base::Status ended = run.Drain([&](const RowBatch& batch) {
    EXPECT_TRUE(out.empty());
    for (uint32_t c = 0; c < batch.column_count(); ++c) {
      out.push_back(test::ReadNullableColumn<int64_t>(batch, c));
    }
  });
  if (status) {
    *status = ended;
  } else {
    EXPECT_TRUE(ended.ok()) << ended.message();
  }
  return out;
}

TEST(HashAggregateTest, FoldsGroupsInTheOrderFirstSeen) {
  // Two batches of (key, value). In the second, both columns are nullable.
  std::vector<int64_t> keys = {3, 1, 3, 2, 0, 1, 0};
  std::vector<int64_t> values = {10, 20, 30, 40, 50, 60, 70};
  BitVector key_valid = BitVector::CreateWithSize(7, true);
  key_valid.clear(4);
  key_valid.clear(6);
  BitVector value_valid = BitVector::CreateWithSize(7, true);
  value_valid.clear(3);
  value_valid.clear(5);
  RowBatch in[2];
  for (uint32_t i = 0; i < 2; ++i) {
    uint32_t at = i == 0 ? 0 : 4;
    in[i].AddBorrowedColumn(ColumnView::Reference(StorageType{Int64{}},
                                                  keys.data(), &key_valid, at));
    in[i].AddBorrowedColumn(ColumnView::Reference(
        StorageType{Int64{}}, values.data(), &value_valid, at));
    in[i].SetRowCount(i == 0 ? 4 : 3);
  }
  Columns out = Aggregate(
      HashAggregateSpec{{0}, {test::CountStar(), test::IntAggregate("SUM", 1)}},
      {&in[0], &in[1]});
  // Groups 3, 1, 2 and null. A sum of only nulls is null.
  EXPECT_THAT(out[0], testing::ElementsAre(3, 1, 2, std::nullopt));
  EXPECT_THAT(out[1], testing::ElementsAre(2, 2, 1, 2));
  EXPECT_THAT(out[2], testing::ElementsAre(40, 20, std::nullopt, 120));
}

TEST(HashAggregateTest, NoKeysIsOneGroupEvenWithoutRows) {
  HashAggregateSpec spec{{}, {test::CountStar(), test::IntAggregate("SUM", 0)}};
  // With no rows, COUNT is 0 and SUM is null.
  Columns out = Aggregate(spec, {});
  EXPECT_THAT(out[0], testing::ElementsAre(0));
  EXPECT_THAT(out[1], testing::ElementsAre(std::nullopt));

  std::vector<int64_t> values = {4, 5, 6};
  RowBatch in;
  in.AddBorrowedColumn(
      ColumnView::Reference(StorageType{Int64{}}, values.data()));
  in.SetRowCount(3);
  out = Aggregate(spec, {&in});
  EXPECT_THAT(out[0], testing::ElementsAre(3));
  EXPECT_THAT(out[1], testing::ElementsAre(15));
}

TEST(HashAggregateTest, NoKeysFoldsEachBatchAtOnce) {
  // Two batches of one nullable column, with rows 1 and 5 null.
  constexpr int64_t kHalf = std::numeric_limits<int64_t>::max() / 2;
  std::vector<int64_t> values = {-7, 5, kHalf, 0, -kHalf, 9, 3};
  BitVector valid = BitVector::CreateWithSize(7, true);
  valid.clear(1);
  valid.clear(5);
  RowBatch in[2];
  for (uint32_t i = 0; i < 2; ++i) {
    uint32_t at = i == 0 ? 0 : 4;
    in[i].AddBorrowedColumn(
        ColumnView::Reference(StorageType{Int64{}}, values.data(), &valid, at));
    in[i].SetRowCount(i == 0 ? 4 : 3);
  }
  Columns out = Aggregate(
      HashAggregateSpec{
          {},
          {test::CountStar(), test::IntAggregate("COUNT", 0),
           test::IntAggregate("SUM", 0), test::IntAggregate("MIN", 0),
           test::IntAggregate("MAX", 0)}},
      {&in[0], &in[1]});
  EXPECT_THAT(out[0], testing::ElementsAre(7));
  EXPECT_THAT(out[1], testing::ElementsAre(5));
  EXPECT_THAT(out[2], testing::ElementsAre(-4));
  EXPECT_THAT(out[3], testing::ElementsAre(-kHalf));
  EXPECT_THAT(out[4], testing::ElementsAre(kHalf));
}

// ARG_MAX gives the arg of the row with the largest value, skipping null
// values. Of rows tied for the largest, the first wins, also across batches.
TEST(HashAggregateTest, ArgMaxTakesTheArgOfTheFirstLargestValue) {
  // Two batches of (key, value, arg). Values at rows 3 and 6 and the arg at
  // row 7 are null.
  std::vector<int64_t> keys = {1, 2, 1, 2, 1, 2, 3, 4};
  std::vector<int64_t> values = {5, 7, 9, 0, 9, 7, 0, 3};
  std::vector<int64_t> args = {100, 200, 101, 201, 102, 202, 300, 400};
  BitVector value_valid = BitVector::CreateWithSize(8, true);
  value_valid.clear(3);
  value_valid.clear(6);
  BitVector arg_valid = BitVector::CreateWithSize(8, true);
  arg_valid.clear(7);
  RowBatch in[2];
  for (uint32_t i = 0; i < 2; ++i) {
    uint32_t at = i * 4;
    in[i].AddBorrowedColumn(
        ColumnView::Reference(StorageType{Int64{}}, keys.data(), nullptr, at));
    in[i].AddBorrowedColumn(ColumnView::Reference(
        StorageType{Int64{}}, values.data(), &value_valid, at));
    in[i].AddBorrowedColumn(ColumnView::Reference(StorageType{Int64{}},
                                                  args.data(), &arg_valid, at));
    in[i].SetRowCount(4);
  }
  const StorageType columns[] = {Int64{}, Int64{}};
  AggregateCall call;
  call.function = FindAggregateOverload("ARG_MAX", columns);
  call.columns = {2, 1};
  Columns out = Aggregate(HashAggregateSpec{{0}, {call}}, {&in[0], &in[1]});
  // Group 3 has no value, and group 4's largest value has a null arg.
  EXPECT_THAT(out[0], testing::ElementsAre(1, 2, 3, 4));
  EXPECT_THAT(out[1],
              testing::ElementsAre(101, 200, std::nullopt, std::nullopt));

  // Without keys, each batch folds at once.
  out = Aggregate(HashAggregateSpec{{}, {call}}, {&in[0], &in[1]});
  EXPECT_THAT(out[0], testing::ElementsAre(101));
}

TEST(HashAggregateTest, PercentileRoundsDownToAValue) {
  // Group 1 has five values and a null, in two batches, and group 2 only a
  // null.
  std::vector<int64_t> keys = {1, 1, 2, 1, 1, 1, 2, 1};
  std::vector<int64_t> values = {50, 10, 0, 0, 30, 20, 0, 40};
  BitVector valid = BitVector::CreateWithSize(8, true);
  valid.clear(2);
  valid.clear(3);
  valid.clear(6);
  RowBatch in[2];
  for (uint32_t i = 0; i < 2; ++i) {
    in[i].AddBorrowedColumn(ColumnView::Reference(StorageType{Int64{}},
                                                  keys.data(), nullptr, i * 4));
    in[i].AddBorrowedColumn(ColumnView::Reference(
        StorageType{Int64{}}, values.data(), &valid, i * 4));
    in[i].SetRowCount(4);
  }
  ObjectArena arena;
  HashAggregateSpec spec{{0}, {}};
  HashAggregateSpec total{{}, {}};
  for (double fraction : {0.0, 0.5, 0.74, 0.75, 1.0}) {
    AggregateCall call = test::Percentile(1, fraction, &arena);
    spec.aggregates.push_back(call);
    total.aggregates.push_back(call);
  }
  std::vector<int64_t> want = {10, 30, 30, 40, 50};
  Columns out = Aggregate(spec, {&in[0], &in[1]});
  Columns all = Aggregate(total, {&in[0], &in[1]});
  for (uint32_t i = 0; i < want.size(); ++i) {
    EXPECT_THAT(out[i + 1], testing::ElementsAre(want[i], std::nullopt));
    EXPECT_THAT(all[i], testing::ElementsAre(want[i]));
  }
}

TEST(HashAggregateTest, PercentileChecksItsFraction) {
  ObjectArena arena;
  const AggregateFunction* function =
      test::IntAggregate("PERCENTILE_DISC", 0).function;
  for (const FunctionConstant& bad :
       {FunctionConstant(int64_t{90}), FunctionConstant(-0.1),
        FunctionConstant(std::string_view("0.5"))}) {
    EXPECT_FALSE(function->Bind(bad, &arena).ok());
  }
  EXPECT_TRUE(function->Bind(int64_t{1}, &arena).ok());
}

TEST(HashAggregateTest, NoKeysSumFailsPastInt64) {
  // The least Int64 fits; one less doesn't.
  std::vector<int64_t> least = {std::numeric_limits<int64_t>::min(), 0};
  std::vector<int64_t> one = {-1};
  RowBatch in[2];
  in[0].AddBorrowedColumn(
      ColumnView::Reference(StorageType{Int64{}}, least.data()));
  in[0].SetRowCount(2);
  in[1].AddBorrowedColumn(
      ColumnView::Reference(StorageType{Int64{}}, one.data()));
  in[1].SetRowCount(1);
  HashAggregateSpec spec{{}, {test::IntAggregate("SUM", 0)}};
  base::Status status;
  Aggregate(spec, {&in[0]}, &status);
  EXPECT_TRUE(status.ok());
  Aggregate(spec, {&in[0], &in[1]}, &status);
  EXPECT_FALSE(status.ok());
}

TEST(HashAggregateTest, FindAggregateCaseInsensitive) {
  const AggregateFunction* sum = FindAggregateFunction("SUM", true);
  ASSERT_NE(sum, nullptr);
  EXPECT_EQ(FindAggregateFunction("sum", true), sum);
  EXPECT_EQ(FindAggregateFunction("Sum", true), sum);

  const StorageType kInt64[] = {Int64{}};
  const AggregateFunction* sum_i64 = FindAggregateOverload("SUM", kInt64);
  ASSERT_NE(sum_i64, nullptr);
  EXPECT_EQ(FindAggregateOverload("sum", kInt64), sum_i64);
  EXPECT_EQ(FindAggregateOverload("SuM", kInt64), sum_i64);
}

TEST(HashAggregateTest, DenseKeyIndexMultiColumnNullsAndEmpty) {
  std::vector<int64_t> dense = {0, 1, 0, 2, 1};
  std::vector<int64_t> extra = {10, 20, 10, 0, 20};
  std::vector<int64_t> values = {1, 2, 3, 4, 5};
  BitVector extra_valid = BitVector::CreateWithSize(5, true);
  extra_valid.clear(3);

  RowBatch in;
  in.AddBorrowedColumn(
      ColumnView::Reference(StorageType{Int64{}}, dense.data()));
  in.AddBorrowedColumn(
      ColumnView::Reference(StorageType{Int64{}}, extra.data(), &extra_valid));
  in.AddBorrowedColumn(
      ColumnView::Reference(StorageType{Int64{}}, values.data()));
  in.SetRowCount(5);

  HashAggregateSpec spec{{0, 1}, {test::IntAggregate("SUM", 2)}, 0};
  Columns out = Aggregate(spec, {&in});
  ASSERT_EQ(out.size(), 3u);
  EXPECT_THAT(out[0], testing::ElementsAre(0, 1, 2));
  EXPECT_THAT(out[1], testing::ElementsAre(10, 20, std::nullopt));
  EXPECT_THAT(out[2], testing::ElementsAre(4, 7, 4));

  // Empty input produces no groups.
  Columns empty_out = Aggregate(spec, {});
  EXPECT_TRUE(empty_out.empty());
}

}  // namespace
}  // namespace perfetto::trace_processor::core::exec
