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

#include "src/trace_processor/core/exec/expression.h"

#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "perfetto/ext/base/span.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/column_view.h"
#include "src/trace_processor/core/exec/context.h"
#include "src/trace_processor/core/exec/functions.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/test_utils.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core::exec {
namespace {

using Op = ExprStep::Op;

constexpr auto kNull = std::nullopt;

using Builder = test::ExprBuilder;

// Evaluators are mostly checked end to end by diff tests. These cover what
// those can't easily reach: batches already narrowed or windowed, nulls in
// every position, and failures.
//
// A batch of five rows: #0 is an Id, #1 (`n`) holds 10, 20, null, 40, 50,
// and #2 (`u`) holds Uint32 1, 0, 3, 0, 5.
class ExpressionTest : public ::testing::Test {
 protected:
  ExpressionTest() {
    for (uint32_t i = 0; i < 5; ++i) {
      if (i != 2) {
        validity_.set(i);
      }
    }
    batch_.AddBorrowedColumn(ColumnView::Sequence(nullptr, 0));
    batch_.AddBorrowedColumn(
        ColumnView::Reference(StorageType{Int64{}}, numbers_, &validity_));
    batch_.AddBorrowedColumn(
        ColumnView::Reference(StorageType{Uint32{}}, unsigned_, nullptr));
    batch_.SetRowCount(5);
  }

  // The column `program` adds to the batch, at its kept rows.
  template <typename T = int64_t>
  std::vector<std::optional<T>> Run(ExprProgram program) {
    std::vector<ExprProgram> programs;
    programs.push_back(std::move(program));
    Compute compute(std::move(programs), &pool_);
    auto state = compute.MakeState(context_);
    RowBatch out;
    EXPECT_TRUE(test::ProcessCopy(compute, batch_, out, *state));
    return test::ReadNullableColumn<T>(out, out.column_count() - 1);
  }

  Context context_;
  StringPool pool_;
  int64_t numbers_[5] = {10, 20, 0, 40, 50};
  uint32_t unsigned_[5] = {1, 0, 3, 0, 5};
  BitVector validity_ = BitVector::CreateWithSize(5);
  RowBatch batch_;
};

TEST_F(ExpressionTest, ArithmeticPropagatesNulls) {
  Builder b;
  b.Binary(Op::kAdd, b.Binary(Op::kMul, b.Column(1), b.Int(2), Int64{}),
           b.Column(2), Int64{});
  EXPECT_THAT(Run(b.Take()), testing::ElementsAre(21, 40, kNull, 80, 105));
}

TEST_F(ExpressionTest, CallsAreNullWhereAnArgumentIs) {
  Builder b;
  b.Call(FindFunction(ScalarFunctions(), "max"),
         {b.Column(1), b.Column(2), b.Int(15)});
  EXPECT_THAT(Run(b.Take()), testing::ElementsAre(15, 20, kNull, 40, 50));

  test::Window(&batch_, 1, 4);
  Builder w;
  w.Call(FindFunction(ScalarFunctions(), "min"), {w.Column(1), w.Column(2)});
  EXPECT_THAT(Run(w.Take()), testing::ElementsAre(0, kNull, 0, 5));
}

TEST_F(ExpressionTest, IdsReadAsTheirRows) {
  Builder b;
  b.Binary(Op::kMul, b.Column(0), b.Int(3), Int64{});
  EXPECT_THAT(Run(b.Take()), testing::ElementsAre(0, 3, 6, 9, 12));
}

TEST_F(ExpressionTest, DivisionByZeroIsNull) {
  Builder b;
  b.Binary(Op::kDiv, b.Column(1), b.Column(2), Int64{});
  EXPECT_THAT(Run(b.Take()), testing::ElementsAre(10, kNull, kNull, kNull, 10));

  Builder m;
  m.Binary(Op::kMod, m.Int(7), m.Column(2), Int64{});
  EXPECT_THAT(Run(m.Take()), testing::ElementsAre(0, kNull, 1, kNull, 2));
}

TEST_F(ExpressionTest, OverflowFails) {
  Builder b;
  b.Binary(Op::kMul, b.Column(1), b.Int(std::numeric_limits<int64_t>::max()),
           Int64{});
  std::vector<ExprProgram> programs;
  programs.push_back(b.Take());
  Compute compute(std::move(programs), &pool_);
  auto state = compute.MakeState(context_);
  RowBatch out;
  EXPECT_FALSE(test::ProcessCopy(compute, batch_, out, *state));
  EXPECT_THAT(state->context().error().message(),
              testing::HasSubstr("overflow"));
}

// The null row holds a value which would overflow, but has no value to
// overflow.
TEST_F(ExpressionTest, NullRowsDoNotOverflow) {
  numbers_[2] = std::numeric_limits<int64_t>::max();
  Builder b;
  b.Binary(Op::kAdd, b.Column(1), b.Int(1), Int64{});
  EXPECT_THAT(Run(b.Take()), testing::ElementsAre(11, 21, kNull, 41, 51));
}

TEST_F(ExpressionTest, NullConstant) {
  Builder b;
  b.Binary(Op::kAdd, b.Column(1), b.Null(), Int64{});
  EXPECT_THAT(Run(b.Take()),
              testing::ElementsAre(kNull, kNull, kNull, kNull, kNull));
}

TEST_F(ExpressionTest, Doubles) {
  Builder b;
  b.Binary(Op::kDiv, b.ToDouble(b.Column(1)), b.Double(4), Double{});
  EXPECT_THAT(Run<double>(b.Take()),
              testing::ElementsAre(2.5, 5, kNull, 10, 12.5));

  Builder z;
  z.Binary(Op::kDiv, z.Double(1), z.ToDouble(z.Column(2)), Double{});
  EXPECT_THAT(Run<double>(z.Take()),
              testing::ElementsAre(1, kNull, 1.0 / 3, kNull, 0.2));
}

TEST_F(ExpressionTest, NarrowedBatch) {
  // Keep rows 1, 3 and 4 only: a selection which is not a prefix.
  uint32_t rows[] = {1, 3, 4};
  batch_.mutable_selection().KeepRows(
      base::Span<const uint32_t>(rows, rows + 3));
  Builder b;
  b.Binary(Op::kSub, b.Column(1), b.Column(0), Int64{});
  EXPECT_THAT(Run(b.Take()), testing::ElementsAre(19, 37, 46));
}

// Every row is computed, but only the rows kept can fail.
TEST_F(ExpressionTest, DroppedRowsDoNotOverflow) {
  numbers_[0] = std::numeric_limits<int64_t>::max();
  uint32_t rows[] = {1, 3, 4};
  batch_.mutable_selection().KeepRows(
      base::Span<const uint32_t>(rows, rows + 3));
  Builder b;
  b.Binary(Op::kMul, b.Column(1), b.Int(2), Int64{});
  EXPECT_THAT(Run(b.Take()), testing::ElementsAre(40, 80, 100));
}

TEST_F(ExpressionTest, WindowedBatch) {
  // Rows 2 to 4 of the columns, as a scan's later batch would see them.
  test::Window(&batch_, 2, 3);
  Builder b;
  b.Binary(Op::kAdd, b.Column(1), b.Column(0), Int64{});
  EXPECT_THAT(Run(b.Take()), testing::ElementsAre(kNull, 43, 54));
}

// SQL's three-valued logic: `n > 15` is false, true, null, true, true, and
// `u` is true, false, true, false, true.
TEST_F(ExpressionTest, LogicIsThreeValued) {
  auto run = [this](Op op, bool null_left) {
    Builder b;
    uint32_t left = null_left
                        ? b.Null()
                        : b.Binary(Op::kGt, b.Column(1), b.Int(15), Int64{});
    uint32_t right = b.Column(2);
    if (op == Op::kNot) {
      b.Binary(op, left, 0, Int64{});
    } else {
      b.Binary(op, left, right, Int64{});
    }
    return Run(b.Take());
  };
  EXPECT_THAT(run(Op::kAnd, false), testing::ElementsAre(0, 0, kNull, 0, 1));
  EXPECT_THAT(run(Op::kOr, false), testing::ElementsAre(1, 1, 1, 1, 1));
  EXPECT_THAT(run(Op::kNot, false), testing::ElementsAre(1, 0, kNull, 0, 0));
  EXPECT_THAT(run(Op::kAnd, true),
              testing::ElementsAre(kNull, 0, kNull, 0, kNull));
  EXPECT_THAT(run(Op::kOr, true), testing::ElementsAre(1, kNull, 1, kNull, 1));
  EXPECT_THAT(run(Op::kNot, true),
              testing::ElementsAre(kNull, kNull, kNull, kNull, kNull));
}

TEST_F(ExpressionTest, LogicOfAWindowedBatch) {
  test::Window(&batch_, 2, 3);
  Builder b;
  b.Binary(Op::kOr, b.Column(1), b.Column(2), Int64{});
  EXPECT_THAT(Run(b.Take()), testing::ElementsAre(1, 1, 1));
  Builder a;
  a.Binary(Op::kAnd, a.Column(1), a.Column(2), Int64{});
  EXPECT_THAT(Run(a.Take()), testing::ElementsAre(kNull, 0, 1));
}

TEST_F(ExpressionTest, CaseOfPresentValuesIsCoalesce) {
  auto coalesce = [] {
    Builder b;
    uint32_t n = b.Column(1);
    uint32_t u = b.Column(2);
    b.Case(b.Binary(Op::kWhen, ExprStep::kPresent, n, Int64{}), 1, u);
    return b.Take();
  };
  EXPECT_THAT(Run(coalesce()), testing::ElementsAre(10, 20, 3, 40, 50));
  test::Window(&batch_, 2, 3);
  EXPECT_THAT(Run(coalesce()), testing::ElementsAre(3, 40, 50));
}

}  // namespace
}  // namespace perfetto::trace_processor::core::exec
