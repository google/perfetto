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

#include "src/trace_processor/core/exec/filter.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <numeric>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/variant.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/common/value_fetcher.h"
#include "src/trace_processor/core/exec/column_view.h"
#include "src/trace_processor/core/exec/context.h"
#include "src/trace_processor/core/exec/expression.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/param_value.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/test_utils.h"
#include "src/trace_processor/core/exec/variant.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core::exec {
namespace {

using testing::Contains;
using testing::ElementsAre;
using testing::ElementsAreArray;
using testing::HasSubstr;
using testing::IsEmpty;
using testing::Not;

// A value as SQLite would pass it.
using Value = std::variant<std::nullptr_t, int64_t, double, const char*>;

// Hands values to the casters, as the SQLite layer hands them sqlite3_values.
struct Values : ValueFetcher {
  using Type = size_t;
  static constexpr Type kNull = base::variant_index<Value, std::nullptr_t>();
  static constexpr Type kInt64 = base::variant_index<Value, int64_t>();
  static constexpr Type kDouble = base::variant_index<Value, double>();
  static constexpr Type kString = base::variant_index<Value, const char*>();

  int64_t GetInt64Value(uint32_t i) const { return std::get<int64_t>(v[i]); }
  double GetDoubleValue(uint32_t i) const { return std::get<double>(v[i]); }
  const char* GetStringValue(uint32_t i) const {
    return std::get<const char*>(v[i]);
  }
  Type GetValueType(uint32_t i) const { return v[i].index(); }

  std::vector<Value> v;
};

// Hands one IN list to the casters, as SQLite iterates the values of an IN.
struct List : ValueFetcher {
  using Type = size_t;
  static constexpr Type kNull = Values::kNull;
  static constexpr Type kInt64 = Values::kInt64;
  static constexpr Type kDouble = Values::kDouble;
  static constexpr Type kString = Values::kString;

  int64_t GetInt64Value(uint32_t) const { return std::get<int64_t>(v[at]); }
  double GetDoubleValue(uint32_t) const { return std::get<double>(v[at]); }
  const char* GetStringValue(uint32_t) const {
    return std::get<const char*>(v[at]);
  }
  Type GetValueType(uint32_t) const { return v[at].index(); }
  bool IteratorInit(uint32_t) {
    at = 0;
    return !v.empty();
  }
  bool IteratorNext(uint32_t) { return ++at < v.size(); }

  std::vector<Value> v;
  size_t at = 0;
};

// The values of column 1 in the rows of `batch` whose column 0 is in `list`.
std::vector<int64_t> KeptIn(const RowBatch& batch,
                            StorageType type,
                            std::vector<Value> list,
                            const StringPool& pool) {
  Filter filter({{0, In{}, 0}}, &pool);
  Context context;
  OperatorState* state = filter.MakeState(context);
  List fetcher;
  fetcher.v = std::move(list);
  ParamValue cast[1];
  GetParamListCaster<List>(type)(fetcher, 0, pool, &cast[0]);
  context.SetParams(base::Span<const ParamValue>(cast));
  RowBatch out;
  out.CopyFrom(batch);
  EXPECT_TRUE(filter.Process(out, *state));
  return test::ReadColumn<int64_t>(out, 1);
}

// Most of Filter's meaning is the interpreter's casts and kernels, checked end
// to end by diff tests. These cover what those can't easily reach: batches
// whose rows are already narrowed or windowed, and a plan run again with new
// parameters.
//
// A batch of five rows: `n` holds 10, 20, null, 40, 50 and `s` holds "b",
// "a", "c", "a", "d".
class FilterTest : public ::testing::Test {
 protected:
  FilterTest() {
    for (uint32_t i = 0; i < 5; ++i) {
      if (i != 2) {
        validity_.set(i);
      }
    }
    for (const char* s : {"b", "a", "c", "a", "d"}) {
      strings_.push_back(pool_.InternString(s));
    }
    batch_.AddBorrowedColumn(
        ColumnView::Reference(StorageType{Int64{}}, numbers_, &validity_));
    batch_.AddBorrowedColumn(
        ColumnView::Reference(StorageType{String{}}, strings_.data(), nullptr));
    batch_.SetRowCount(5);
  }

  // A condition on `n` or `s`, compared with value `index`.
  struct On {
    uint32_t column;
    Op op;
    uint32_t index = 0;
  };

  // Casts `values` for `on` into `cast`, as the SQLite layer would with the
  // casters it picked for each condition.
  void CastAll(const std::vector<On>& on,
               const std::vector<Value>& values,
               std::vector<ParamValue>* cast) {
    Values fetcher;
    fetcher.v = values;
    cast->resize(values.size());
    for (const On& c : on) {
      if (c.op.IsAnyOf<NullOp>()) {
        continue;
      }
      StorageType type =
          c.column == 0 ? StorageType{Int64{}} : StorageType{String{}};
      GetParamCaster<Values>(type, c.op)(fetcher, c.index, pool_,
                                         &(*cast)[c.index]);
      // As a plan's literal would be.
      if (c.op.Is<Glob>()) {
        AttachGlob(&(*cast)[c.index]);
      }
    }
  }

  static FlexVector<Filter::Condition> Conditions(const std::vector<On>& on) {
    FlexVector<Filter::Condition> conditions;
    for (const On& c : on) {
      conditions.push_back({c.column, c.op, c.index});
    }
    return conditions;
  }

  // The values of `n` in the rows of `in` every condition keeps.
  std::vector<int64_t> Kept(const std::vector<On>& on,
                            const std::vector<Value>& values,
                            const RowBatch* in = nullptr) {
    Filter filter(Conditions(on), &pool_);
    Context context;
    OperatorState* state = filter.MakeState(context);
    std::vector<ParamValue> cast;
    CastAll(on, values, &cast);
    context.SetParams(base::Span<const ParamValue>(cast));
    RowBatch batch;
    batch.CopyFrom(in ? *in : batch_);
    EXPECT_TRUE(filter.Process(batch, *state));
    return test::ReadColumn<int64_t>(batch, 0);
  }

  StringPool pool_;
  int64_t numbers_[5] = {10, 20, 0, 40, 50};
  BitVector validity_ = BitVector::CreateWithSize(5);
  std::vector<StringPool::Id> strings_;
  RowBatch batch_;
};

// As in SQL, no comparison is true of a null: only IS NULL keeps one.
TEST_F(FilterTest, KeepsTheRowsEveryConditionHoldsFor) {
  std::vector<Value> twenty = {int64_t{20}};
  EXPECT_THAT(Kept({{0, Eq{}}}, twenty), ElementsAre(20));
  EXPECT_THAT(Kept({{0, Ne{}}}, twenty), ElementsAre(10, 40, 50));
  EXPECT_THAT(Kept({{0, Le{}}}, twenty), ElementsAre(10, 20));
  EXPECT_THAT(Kept({{0, Gt{}}}, twenty), ElementsAre(40, 50));
  EXPECT_THAT(Kept({{0, IsNotNull{}}}, {}), ElementsAre(10, 20, 40, 50));
  EXPECT_EQ(Kept({{0, IsNull{}}}, {}).size(), 1u);

  std::vector<Value> a = {"a"};
  EXPECT_THAT(Kept({{1, Eq{}}}, a), ElementsAre(20, 40));
  EXPECT_THAT(Kept({{1, Ne{}}}, a), ElementsAre(10, 0, 50));
  EXPECT_THAT(Kept({{1, Gt{}}}, {"b"}), ElementsAre(0, 50));
  EXPECT_THAT(Kept({{1, Glob{}}}, {"[ab]"}), ElementsAre(10, 20, 40));
  EXPECT_THAT(Kept({{1, Glob{}}}, {"a"}), ElementsAre(20, 40));
  EXPECT_THAT(Kept({{1, Regex{}}}, {"^[ab]$"}), ElementsAre(10, 20, 40));
  EXPECT_THAT(Kept({{1, Regex{}}}, {"[cd]"}), ElementsAre(0, 50));
  // As in the interpreter, a pattern which does not compile matches nothing.
  EXPECT_THAT(Kept({{1, Regex{}}}, {"("}), ElementsAre());

  // Every condition must hold, each with its own value.
  EXPECT_THAT(Kept({{1, Eq{}, 0}, {0, Gt{}, 1}}, {"a", int64_t{20}}),
              ElementsAre(40));
}

// Once enough rows have been matched with a pattern, every string in the pool
// is matched at once; a string interned after that is still matched.
TEST_F(FilterTest, GlobMatchesThePoolOnceForAPattern) {
  std::vector<On> on = {{1, Glob{}}};
  Filter filter(Conditions(on), &pool_);
  Context context;
  OperatorState* state = filter.MakeState(context);
  std::vector<ParamValue> cast;
  CastAll(on, {"[ab]*"}, &cast);
  context.SetParams(base::Span<const ParamValue>(cast));
  for (uint32_t i = 0; i < 3; ++i) {
    test::NewRun(state->context());
    RowBatch batch;
    batch.CopyFrom(batch_);
    ASSERT_TRUE(filter.Process(batch, *state));
    EXPECT_THAT(test::ReadColumn<int64_t>(batch, 0), ElementsAre(10, 20, 40));
  }
  std::vector<StringPool::Id> late;
  for (const char* s : {"bz", "c", "d", "bz", "a"}) {
    late.push_back(pool_.InternString(s));
  }
  RowBatch batch;
  batch.AddBorrowedColumn(
      ColumnView::Reference(StorageType{Int64{}}, numbers_, &validity_));
  batch.AddBorrowedColumn(
      ColumnView::Reference(StorageType{String{}}, late.data(), nullptr));
  batch.SetRowCount(5);
  ASSERT_TRUE(filter.Process(batch, *state));
  EXPECT_THAT(test::ReadColumn<int64_t>(batch, 0), ElementsAre(10, 40, 50));
}

// Over a large pool, rows are matched one at a time until enough have been
// to pay for matching every string in it.
TEST_F(FilterTest, GlobMatchesRowsOneAtATimeOverALargePool) {
  for (uint32_t i = 0; i < 1000; ++i) {
    pool_.InternString(base::StringView(std::to_string(i)));
  }
  std::vector<On> on = {{1, Glob{}}};
  Filter filter(Conditions(on), &pool_);
  Context context;
  OperatorState* state = filter.MakeState(context);
  std::vector<ParamValue> cast;
  CastAll(on, {"[ab]*"}, &cast);
  context.SetParams(base::Span<const ParamValue>(cast));
  for (uint32_t i = 0; i < 4; ++i) {
    RowBatch batch;
    batch.CopyFrom(batch_);
    ASSERT_TRUE(filter.Process(batch, *state));
    EXPECT_THAT(test::ReadColumn<int64_t>(batch, 0), ElementsAre(10, 20, 40));
  }
}

// A batch whose rows are already narrowed keeps only rows among them, and
// rows of a window are read where the window starts.
TEST_F(FilterTest, NarrowsTheRowsKeptOfAWindow) {
  std::vector<Value> ten = {int64_t{10}};

  RowBatch narrowed;
  narrowed.CopyFrom(batch_);
  uint32_t positions[] = {0, 3, 4};
  narrowed.mutable_selection().Keep(base::Span<const uint32_t>(positions));
  EXPECT_THAT(Kept({{0, Gt{}}}, ten, &narrowed), ElementsAre(40, 50));

  // Rows 1 to 4: 20, null, 40, 50.
  RowBatch window;
  window.CopyFrom(batch_);
  test::Window(&window, 1, 4);
  EXPECT_THAT(Kept({{0, Gt{}}}, ten, &window), ElementsAre(20, 40, 50));
}

// Rows kept in another order stay in it: a filter keeps the rows it reads in
// the order it reads them.
TEST_F(FilterTest, KeepsTheOrderOfTheRowsKept) {
  RowBatch reversed;
  reversed.CopyFrom(batch_);
  uint32_t rows[] = {4, 3, 2, 1, 0};
  reversed.mutable_selection().Reorder(base::Span<const uint32_t>(rows));
  // Rows 3 and 1 end at count - 1, but are not the first two rows.
  EXPECT_THAT(Kept({{1, Eq{}}}, {"a"}, &reversed), ElementsAre(40, 20));
  EXPECT_THAT(Kept({{0, Gt{}}}, {int64_t{10}}, &reversed),
              ElementsAre(50, 40, 20));
}

// A plan runs again with new values cast into the same ones, so strings of
// any length, and ones the pool does not hold, keep the right rows.
TEST_F(FilterTest, RunsAgainWithNewValues) {
  std::vector<On> on = {{1, Lt{}, 0}, {1, Ne{}, 1}};
  Filter filter(Conditions(on), &pool_);
  Context context;
  OperatorState* state = filter.MakeState(context);
  std::vector<ParamValue> cast;
  auto run = [&](const char* lt, const char* ne) {
    CastAll(on, {lt, ne}, &cast);
    context.SetParams(base::Span<const ParamValue>(cast));
    RowBatch batch;
    batch.CopyFrom(batch_);
    EXPECT_TRUE(filter.Process(batch, *state));
    return test::ReadColumn<int64_t>(batch, 0);
  };
  EXPECT_THAT(run("c", "a"), ElementsAre(10));
  EXPECT_THAT(run("a long string sorting after a", "z"), ElementsAre(20, 40));
  EXPECT_THAT(run("d", "b"), ElementsAre(20, 0, 40));
}

// A REGEXP pattern is compiled with each run's values, so a new pattern
// replaces the last.
TEST_F(FilterTest, RunsAgainWithANewPattern) {
  std::vector<On> on = {{1, Regex{}, 0}};
  Filter filter(Conditions(on), &pool_);
  Context context;
  OperatorState* state = filter.MakeState(context);
  std::vector<ParamValue> cast;
  auto run = [&](const char* pattern) {
    CastAll(on, {pattern}, &cast);
    context.SetParams(base::Span<const ParamValue>(cast));
    RowBatch batch;
    batch.CopyFrom(batch_);
    EXPECT_TRUE(filter.Process(batch, *state));
    return test::ReadColumn<int64_t>(batch, 0);
  };
  EXPECT_THAT(run("a"), ElementsAre(20, 40));
  EXPECT_THAT(run("^[bd]"), ElementsAre(10, 50));
  EXPECT_THAT(run("("), ElementsAre());
  EXPECT_THAT(run("c"), ElementsAre(0));
}

// A sequence holds the row each value is stored at, from where the window
// starts, and is compared as any Uint32 column is.
TEST(FilterIdTest, ComparesIdsByWhereTheyAre) {
  StringPool pool;
  Filter filter({{0, Ge{}, 0}}, &pool);
  Context context;
  OperatorState* state = filter.MakeState(context);
  Values fetcher;
  fetcher.v = {int64_t{12}};
  ParamValue cast[1];
  GetParamCaster<Values>(StorageType{Uint32{}}, Ge{})(fetcher, 0, pool,
                                                      &cast[0]);
  context.SetParams(base::Span<const ParamValue>(cast));
  RowBatch batch;
  batch.AddBorrowedColumn(ColumnView::Sequence(nullptr, 10));
  batch.SetRowCount(4);
  ASSERT_TRUE(filter.Process(batch, *state));
  EXPECT_THAT(test::ReadColumn<uint32_t>(batch, 0), ElementsAre(12u, 13u));
}

// IN keeps the rows whose value is listed, and never a null. Sequences are
// read from where the window starts, whether the list is dense or not.
TEST(FilterInTest, KeepsTheRowsWhoseValueIsListed) {
  StringPool pool;
  int64_t numbers[] = {10, 20, 0, 40, 50};
  auto validity = BitVector::CreateWithSize(5);
  std::vector<StringPool::Id> strings;
  for (uint32_t i = 0; i < 5; ++i) {
    if (i != 2) {
      validity.set(i);
    }
  }
  for (const char* s : {"b", "a", "c", "a", "d"}) {
    strings.push_back(pool.InternString(s));
  }
  auto batch = [&](ColumnView first) {
    RowBatch b;
    b.AddBorrowedColumn(first);
    b.AddBorrowedColumn(
        ColumnView::Reference(StorageType{Int64{}}, numbers, &validity));
    b.SetRowCount(5);
    return b;
  };

  RowBatch by_number =
      batch(ColumnView::Reference(StorageType{Int64{}}, numbers, &validity));
  EXPECT_THAT(KeptIn(by_number, StorageType{Int64{}},
                     {int64_t{40}, nullptr, int64_t{0}, 20.0}, pool),
              ElementsAre(20, 40));

  RowBatch by_string = batch(
      ColumnView::Reference(StorageType{String{}}, strings.data(), nullptr));
  EXPECT_THAT(KeptIn(by_string, StorageType{String{}}, {"a", "zz"}, pool),
              ElementsAre(20, 40));

  RowBatch dense = batch(ColumnView::Sequence(nullptr, 2));
  EXPECT_THAT(
      KeptIn(dense, StorageType{Uint32{}}, {int64_t{3}, int64_t{5}}, pool),
      ElementsAre(20, 40));
  RowBatch sparse = batch(ColumnView::Sequence(nullptr, 1000));
  EXPECT_THAT(KeptIn(sparse, StorageType{Uint32{}},
                     {int64_t{1001}, int64_t{1003}, int64_t{7}}, pool),
              ElementsAre(20, 40));
}

// IS [NOT] NULL also reads a column carrying a type per row, from where its
// window starts.
TEST(FilterNullTest, ReadsVariantColumns) {
  StringPool pool;
  Variant variants[] = {Variant::Int64(9), Variant::Null(), Variant::Int64(1),
                        Variant::String(pool.InternString("a")),
                        Variant::Null()};
  int64_t numbers[] = {10, 20, 30, 40};
  auto kept = [&](Op op) {
    Filter filter({{0, op}}, &pool);
    Context context;
    OperatorState* state = filter.MakeState(context);
    RowBatch batch;
    batch.AddBorrowedColumn(ColumnView::Variants(variants, 1));
    batch.AddBorrowedColumn(
        ColumnView::Reference(StorageType{Int64{}}, numbers, nullptr));
    batch.SetRowCount(4);
    PERFETTO_CHECK(filter.Process(batch, *state));
    return test::ReadColumn<int64_t>(batch, 1);
  };
  EXPECT_THAT(kept(IsNull{}), ElementsAre(10, 40));
  EXPECT_THAT(kept(IsNotNull{}), ElementsAre(20, 30));
}

// A batch is checked for nulls as a whole before row by row, which must see a
// null in the batch's window and nothing outside it.
TEST(FilterNullTest, FindsTheOnlyNullOfABatch) {
  constexpr uint32_t kStart = 5;
  constexpr uint32_t kRows = 150;
  StringPool pool;
  std::vector<StringPool::Id> strings(kStart + kRows + 1,
                                      pool.InternString("a"));
  std::vector<int64_t> ids(kRows);
  std::iota(ids.begin(), ids.end(), 0);
  auto kept = [&](Op op, uint32_t null_at) {
    BitVector validity = BitVector::CreateWithSize(strings.size(), true);
    validity.clear(null_at);
    Filter filter({{0, op, 0}}, &pool);
    Context context;
    OperatorState* state = filter.MakeState(context);
    ParamValue cast[1];
    if (op.Is<Lt>()) {
      Values fetcher;
      fetcher.v = {"b"};
      GetParamCaster<Values>(StorageType{String{}}, op)(fetcher, 0, pool,
                                                        &cast[0]);
    }
    context.SetParams(base::Span<const ParamValue>(cast));
    RowBatch batch;
    batch.AddBorrowedColumn(ColumnView::Reference(
        StorageType{String{}}, strings.data(), &validity, kStart));
    batch.AddBorrowedColumn(
        ColumnView::Reference(StorageType{Int64{}}, ids.data(), nullptr));
    batch.SetRowCount(kRows);
    PERFETTO_CHECK(filter.Process(batch, *state));
    return test::ReadColumn<int64_t>(batch, 1);
  };
  for (int64_t row : {0, 64, 149}) {
    uint32_t at = kStart + static_cast<uint32_t>(row);
    EXPECT_THAT(kept(IsNull{}, at), ElementsAre(row));
    EXPECT_THAT(kept(IsNotNull{}, at), Not(Contains(row)));
    EXPECT_THAT(kept(Lt{}, at), Not(Contains(row)));
    EXPECT_EQ(kept(Lt{}, at).size(), kRows - 1);
  }
  for (uint32_t at : {kStart - 1, kStart + kRows}) {
    EXPECT_THAT(kept(IsNull{}, at), IsEmpty());
    EXPECT_EQ(kept(IsNotNull{}, at).size(), kRows);
    EXPECT_EQ(kept(Lt{}, at).size(), kRows);
  }
}

// A nullable flat column is compared before its nulls are dropped, so a null
// row whose slot holds a matching value must still be dropped.
TEST(FilterNullTest, DenseNullDropsMatchingNullSlots) {
  StringPool pool;
  StringPool::Id a = pool.InternString("a");
  StringPool::Id b = pool.InternString("b");
  // Rows 1 and 3 are null, though their slots hold values which match.
  StringPool::Id strings[] = {a, a, b, StringPool::Id::Null(), a};
  int64_t numbers[] = {0, 0, 10, 10, 20};
  int64_t ids[] = {0, 1, 2, 3, 4};
  BitVector validity = BitVector::CreateWithSize(5, true);
  validity.clear(1);
  validity.clear(3);

  auto run = [&](ColumnView col, StorageType type, Op op, Value v) {
    Filter filter({{0, op, 0}}, &pool);
    Context context;
    OperatorState* state = filter.MakeState(context);
    Values fetcher;
    fetcher.v = {v};
    ParamValue cast[1];
    GetParamCaster<Values>(type, op)(fetcher, 0, pool, &cast[0]);
    context.SetParams(base::Span<const ParamValue>(cast));
    RowBatch batch;
    batch.AddBorrowedColumn(col);
    batch.AddBorrowedColumn(
        ColumnView::Reference(StorageType{Int64{}}, ids, nullptr));
    batch.SetRowCount(5);
    PERFETTO_CHECK(filter.Process(batch, *state));
    return test::ReadColumn<int64_t>(batch, 1);
  };

  ColumnView str_col =
      ColumnView::Reference(StorageType{String{}}, strings, &validity);
  EXPECT_THAT(run(str_col, StorageType{String{}}, Eq{}, "a"),
              ElementsAre(0, 4));
  EXPECT_THAT(run(str_col, StorageType{String{}}, Ne{}, "a"), ElementsAre(2));
  EXPECT_THAT(run(str_col, StorageType{String{}}, Lt{}, "b"),
              ElementsAre(0, 4));

  ColumnView num_col =
      ColumnView::Reference(StorageType{Int64{}}, numbers, &validity);
  EXPECT_THAT(run(num_col, StorageType{Int64{}}, Eq{}, int64_t{0}),
              ElementsAre(0));
  EXPECT_THAT(run(num_col, StorageType{Int64{}}, Ne{}, int64_t{0}),
              ElementsAre(2, 4));
  EXPECT_THAT(run(num_col, StorageType{Int64{}}, Lt{}, int64_t{15}),
              ElementsAre(0, 2));
}

using ExprOp = ExprStep::Op;

// `a` and `b`, with nullopt for null.
constexpr std::optional<int64_t> kA[] = {1, std::nullopt, 3, std::nullopt, 5,
                                         3};
constexpr std::optional<int64_t> kB[] = {
    std::nullopt, 2, std::nullopt, 4, 5, 1};

class FilterProgramTest : public ::testing::Test {
 protected:
  FilterProgramTest() {
    for (uint32_t i = 0; i < 6; ++i) {
      a_[i] = kA[i].value_or(0);
      b_[i] = kB[i].value_or(0);
      if (kA[i]) {
        a_valid_.set(i);
      }
      if (kB[i]) {
        b_valid_.set(i);
      }
    }
    batch_.AddBorrowedColumn(
        ColumnView::Reference(StorageType{Int64{}}, a_, &a_valid_));
    batch_.AddBorrowedColumn(
        ColumnView::Reference(StorageType{Int64{}}, b_, &b_valid_));
    batch_.SetRowCount(6);
  }

  // The rows of the batch `program` keeps, in order; nullopt if it failed.
  std::optional<std::vector<uint32_t>> Run(ExprProgram program) {
    std::vector<ExprProgram> programs;
    programs.push_back(std::move(program));
    Filter filter({}, &pool_, std::move(programs));
    auto* state = filter.MakeState(context_);
    RowBatch out;
    if (!test::ProcessCopy(filter, batch_, out, *state)) {
      error_ = state->context().error().message();
      return std::nullopt;
    }
    std::vector<uint32_t> kept;
    for (uint32_t i = 0; i < out.selection().size(); ++i) {
      kept.push_back(out.selection()[i]);
    }
    return kept;
  }

  std::vector<uint32_t> Kept(ExprProgram program) {
    std::optional<std::vector<uint32_t>> kept = Run(std::move(program));
    EXPECT_TRUE(kept.has_value()) << error_;
    return kept.value_or(std::vector<uint32_t>());
  }

  Context context_;
  StringPool pool_;
  int64_t a_[6] = {};
  int64_t b_[6] = {};
  BitVector a_valid_ = BitVector::CreateWithSize(6);
  BitVector b_valid_ = BitVector::CreateWithSize(6);
  RowBatch batch_;
  std::string error_;
};

// By row, `a > 2` is false, null, true, null, true, true, and `b > 2` is
// null, false, null, true, true, false.
TEST_F(FilterProgramTest, KeepsWhatSqlDoesWithNulls) {
  using B = test::ExprBuilder;
  using Build = std::function<uint32_t(B&)>;
  auto gt2 = [](uint32_t column) {
    return [column](B& p) {
      uint32_t c = p.Column(column);
      return p.Binary(ExprOp::kGt, c, p.Int(2));
    };
  };
  auto op = [](ExprOp o, Build x, Build y) {
    return [o, x, y](B& p) {
      uint32_t l = x(p);
      return p.Binary(o, l, y ? y(p) : 0);
    };
  };
  auto negate = [&](Build x) { return Build(op(ExprOp::kNot, x, nullptr)); };
  Build a2 = gt2(0);
  Build b2 = gt2(1);
  Build a_null = [](B& p) { return p.Binary(ExprOp::kIsNull, p.Column(0), 0); };
  Build both = op(ExprOp::kAnd, a2, b2);
  Build either = op(ExprOp::kOr, a2, b2);
  Build null_or_b2 = op(ExprOp::kOr, a_null, b2);
  std::pair<Build, std::vector<uint32_t>> cases[] = {
      {a2, {2, 4, 5}},
      {negate(a2), {0}},
      {both, {4}},
      {either, {2, 3, 4, 5}},
      {negate(both), {0, 1, 5}},
      {negate(either), {}},
      {null_or_b2, {1, 3, 4}},
      {negate(null_or_b2), {5}},
      {negate(negate(op(ExprOp::kAnd, either, negate(both)))), {5}},
      {op(ExprOp::kAnd, a2, null_or_b2), {4}},
  };
  for (const auto& [build, kept] : cases) {
    B p;
    build(p);
    EXPECT_THAT(Kept(p.Take()), ElementsAreArray(kept));
  }
}

}  // namespace
}  // namespace perfetto::trace_processor::core::exec
