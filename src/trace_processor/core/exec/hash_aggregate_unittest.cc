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

#include "src/trace_processor/core/exec/hash_aggregate.h"

#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

#include "perfetto/base/status.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/aggregate_function.h"
#include "src/trace_processor/core/exec/column_view.h"
#include "src/trace_processor/core/exec/functions.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/test_utils.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/core/util/object_arena.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core::exec {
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
  test::AfterBreaker run(
      source, {},
      arena.New<HashAggregate>(HashAggregateSpec{
          FlexVector<uint32_t>::CopyOf(spec.key_columns),
          FlexVector<AggregateCall>::CopyOf(spec.aggregates)}));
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

}  // namespace
}  // namespace perfetto::trace_processor::core::exec
