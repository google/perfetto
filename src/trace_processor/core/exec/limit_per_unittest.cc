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

#include "src/trace_processor/core/exec/limit_per.h"

#include <cstdint>
#include <optional>
#include <vector>

#include "perfetto/ext/base/span.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/column_view.h"
#include "src/trace_processor/core/exec/context.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/test_utils.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core::exec {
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
  BitVector valid = BitVector::CreateWithSize(6);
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
}  // namespace perfetto::trace_processor::core::exec
