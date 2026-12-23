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
#include <cstring>
#include <initializer_list>
#include <memory>
#include <optional>
#include <random>
#include <utility>
#include <vector>

#include "perfetto/ext/base/span.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/column_view.h"
#include "src/trace_processor/core/exec/combine_batches.h"
#include "src/trace_processor/core/exec/context.h"
#include "src/trace_processor/core/exec/empty_source.h"
#include "src/trace_processor/core/exec/pipeline.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/row_cursor.h"
#include "src/trace_processor/core/exec/row_store.h"
#include "src/trace_processor/core/exec/selection.h"
#include "src/trace_processor/core/exec/test_utils.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core::exec {
namespace {

// A buffer from `context` holding `values`.
ColumnBuffer Filled(Context& context, std::initializer_list<int64_t> values) {
  ColumnBuffer buffer = context.TakeBuffer(sizeof(int64_t));
  std::copy(values.begin(), values.end(), buffer.chunk().Values<int64_t>());
  return buffer;
}

TEST(ExecutorContractTest, CopiesOfABatchHoldItsBuffers) {
  Context context;
  RowBatch first, second;
  const ColumnChunk* held;
  {
    ColumnBuffer buffer = Filled(context, {10, 20, 30});
    held = &buffer.chunk();
    RowBatch published;
    published.AddColumn(ColumnView::Reference(StorageType{Int64{}},
                                              buffer.chunk().Values<int64_t>()),
                        buffer);
    published.SetRowCount(3);
    first.CopyFrom(published);
    second.CopyFrom(published);
  }
  // Still held, so not handed out again.
  EXPECT_NE(&context.TakeBuffer(sizeof(int64_t)).chunk(), held);
  first.Reset();
  EXPECT_NE(&context.TakeBuffer(sizeof(int64_t)).chunk(), held);
  EXPECT_THAT(test::ReadColumn<int64_t>(second, 0),
              testing::ElementsAre(10, 20, 30));
  second.Reset();
  // The last copy gone, it is the first handed out again.
  EXPECT_EQ(&context.TakeBuffer(sizeof(int64_t)).chunk(), held);
}

TEST(ExecutorContractTest, SelectionsMatchScalarRows) {
  std::mt19937 random(1729);
  for (uint32_t size : {1u, 2u, 17u, 2048u}) {
    for (uint32_t trial = 0; trial < 32; ++trial) {
      SCOPED_TRACE(testing::Message() << "size=" << size << " trial=" << trial);
      // Windows onto twice the rows, starting anywhere in the first half.
      std::vector<int64_t> values(size * 2), computed(size);
      std::vector<uint32_t> kept;
      auto valid = BitVector::CreateWithSize(size * 2);
      for (uint32_t i = 0; i < size * 2; ++i) {
        values[i] = 100 + i;
        if (random() % 3)
          valid.set(i);
      }
      for (uint32_t i = 0; i < size; ++i) {
        computed[i] = 10000 + i;
        if (random() % 2)
          kept.push_back(i);
      }
      uint32_t start = static_cast<uint32_t>(random() % size);
      RowBatch batch;
      batch.AddBorrowedColumn(ColumnView::Sequence(nullptr, start));
      batch.AddBorrowedColumn(ColumnView::Reference(
          StorageType{Int64{}}, values.data(), &valid, start));
      batch.AddBorrowedColumn(
          ColumnView::Reference(StorageType{Int64{}}, computed.data()));
      batch.SetRowCount(size);
      std::vector<uint32_t> expected_ids;
      std::vector<std::optional<int64_t>> expected_values;
      std::vector<int64_t> expected_computed;
      for (uint32_t i : kept) {
        uint32_t row = start + i;
        expected_ids.push_back(row);
        expected_values.push_back(valid.is_set(row)
                                      ? std::optional<int64_t>(values[row])
                                      : std::nullopt);
        expected_computed.push_back(computed[i]);
      }
      batch.mutable_selection().Keep(kept);
      EXPECT_EQ(test::ReadColumn<uint32_t>(batch, 0), expected_ids);
      EXPECT_EQ(test::ReadNullableColumn<int64_t>(batch, 1), expected_values);
      EXPECT_EQ(test::ReadColumn<int64_t>(batch, 2), expected_computed);
      EXPECT_EQ(batch.column(1).data(), values.data());
      EXPECT_EQ(batch.column(2).data(), computed.data());
    }
  }
}

TEST(ExecutorContractTest, MaterializationPreservesFloatingPointBits) {
  const uint64_t bits[] = {0x8000000000000000ull, 0x7ff8000000000123ull,
                           0x7ff0000000000000ull, 0xfff0000000000000ull};
  std::vector<double> values(4);
  std::memcpy(values.data(), bits, sizeof(bits));
  std::vector<uint32_t> rows{1, 0, 1, 3};
  Context context;
  RowBatch input, output;
  input.AddBorrowedColumn(
      ColumnView::Reference(StorageType{Double{}}, values.data()));
  input.SetRowCount(4);
  RowStore store;
  ASSERT_TRUE(store.Append(input, context).ok());
  ASSERT_EQ(store.Gather(&output, base::Span<const uint32_t>(rows), context),
            4u);
  for (uint32_t i = 0; i < 4; ++i) {
    double value = output.Value<double>(0, i);
    uint64_t actual;
    std::memcpy(&actual, &value, sizeof(actual));
    EXPECT_EQ(actual, bits[rows[i]]);
  }
}

TEST(ExecutorContractTest, FragmentedGatherPreservesRowSpacesAndMixedValidity) {
  Context context;
  RowStore store;
  std::vector<int64_t> stable = test::Sequence(256);
  for (uint32_t batch = 0; batch < 2; ++batch) {
    RowBatch in;
    auto original = ColumnView::Reference(StorageType{Int64{}}, stable.data(),
                                          nullptr, batch * 128);
    in.AddBorrowedColumn(original);
    in.AddBorrowedColumn(original);
    ColumnBuffer local = context.TakeBuffer(sizeof(int64_t));
    ColumnChunk& chunk = local.chunk();
    chunk.validity = BitVector::CreateWithSize(129);
    for (uint32_t r = 0; r < 129; ++r) {
      chunk.Values<int64_t>()[r] = batch * 1000 + r;
      if (r % 3)
        chunk.validity.set(r);
    }
    // One column mixes nullable and non-null batches; the next is always
    // nullable and is a different window onto its values.
    in.AddColumn(
        ColumnView::Reference(StorageType{Int64{}}, chunk.Values<int64_t>(),
                              batch ? nullptr : &chunk.validity),
        local);
    in.AddColumn(
        ColumnView::Reference(StorageType{Int64{}}, chunk.Values<int64_t>(),
                              &chunk.validity, 1),
        local);
    in.SetRowCount(128);
    ASSERT_TRUE(store.Append(in, context).ok());
  }
  RowBatch retained;
  for (uint32_t count : {63u, 64u, 65u, kMaxBatchRows}) {
    SCOPED_TRACE(count);
    std::vector<uint32_t> order;
    std::vector<int64_t> expected_stable;
    std::vector<std::optional<int64_t>> expected_mixed, expected_shifted;
    for (uint32_t r = 0; r < count; ++r) {
      uint32_t batch = r % 2, row = r * 7 % 128;
      order.push_back(batch * 128 + row);
      expected_stable.push_back(batch * 128 + row);
      expected_mixed.emplace_back(
          batch || row % 3 ? std::optional<int64_t>(batch * 1000 + row)
                           : std::nullopt);
      expected_shifted.emplace_back(
          (row + 1) % 3 ? std::optional<int64_t>(batch * 1000 + row + 1)
                        : std::nullopt);
    }
    RowBatch out;
    ASSERT_EQ(store.Gather(&out,
                           base::Span<const uint32_t>(order.data(),
                                                      order.data() + count),
                           context),
              count);
    EXPECT_NE(out.column(0).data(), stable.data());
    EXPECT_TRUE(out.selection().prefix());
    EXPECT_EQ(test::ReadColumn<int64_t>(out, 0), expected_stable);
    EXPECT_EQ(test::ReadColumn<int64_t>(out, 1), expected_stable);
    EXPECT_EQ(test::ReadNullableColumn<int64_t>(out, 2), expected_mixed);
    EXPECT_EQ(test::ReadNullableColumn<int64_t>(out, 3), expected_shifted);
    if (count == 63)
      retained.CopyFrom(out);
  }
  store.Clear();
  // Later gathers and letting go of the input cannot change what is held.
  EXPECT_EQ(retained.size(), 63u);
  EXPECT_EQ(retained.Value<int64_t>(2, 1), 1007);
  EXPECT_FALSE(retained.column(2).validity()->is_set(0));
}

// Scripted source: empty chunks are genuine intermediate batches, not EOF.
// The fixture does not implement batching policy. It records what the real
// Pipeline/RowCursor asks for and can fail after delivering a prefix.
class ContractSource final : public Source {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }

  // With `mark_last`, the last chunk says it is the last (see
  // RowBatch::last).
  ContractSource(std::vector<std::vector<int64_t>> chunks,
                 bool fail = false,
                 bool mark_last = false)
      : chunks_(std::move(chunks)), fail_(fail), mark_last_(mark_last) {}
  struct State : OperatorState {
    explicit State(Context& context) : OperatorState(context) {}
    size_t next = 0;
    bool failed = false;
  };
  OperatorState* MakeState(Context& context) const override {
    return context.NewState<State>();
  }
  void Rewind(OperatorState& state) const override {
    state.Cast<State>().next = 0;
    state.Cast<State>().failed = false;
  }
  bool GetData(RowBatch& out, OperatorState& state) const override {
    ++pulls;
    auto& s = state.Cast<State>();
    out.Reset();
    if (s.next == chunks_.size()) {
      s.failed = fail_;
      if (fail_) {
        s.Fail(base::ErrStatus("source failed"));
      }
      return false;
    }
    const auto& values = chunks_[s.next++];
    out.AddBorrowedColumn(
        ColumnView::Reference(StorageType{Int64{}}, values.data()));
    out.SetRowCount(static_cast<uint32_t>(values.size()));
    out.SetLast(mark_last_ && s.next == chunks_.size());
    return true;
  }
  mutable uint32_t pulls = 0;

 private:
  std::vector<std::vector<int64_t>> chunks_;
  bool fail_;
  bool mark_last_;
};

class ContractFilter final : public Operator {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }
  void DescribeColumns(StepColumns*) const override {}

  struct State : OperatorState {
    explicit State(Context& context) : OperatorState(context) {}
    std::vector<uint32_t>& selected = NewForState<std::vector<uint32_t>>();
  };
  OperatorState* MakeState(Context& context) const override {
    return context.NewState<State>();
  }
  OpResult Execute(const RowBatch& in,
                   RowBatch& out,
                   OperatorState& state) const override {
    auto& rows = state.Cast<State>().selected;
    rows.clear();
    for (uint32_t i = 0; i < in.size(); ++i) {
      ++evaluated;
      if (in.Value<int64_t>(0, i) >= 0)
        rows.push_back(i);
    }
    out.CopyFrom(in);
    out.mutable_selection().Keep(rows);
    return OpResult::kNeedMoreInput;
  }
  mutable uint32_t evaluated = 0;
};

class FinishProbe final : public Operator {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }
  void DescribeColumns(StepColumns*) const override {}

  OpResult Execute(const RowBatch& in,
                   RowBatch& out,
                   OperatorState&) const override {
    out.CopyFrom(in);
    return OpResult::kNeedMoreInput;
  }
  OpResult Finish(RowBatch& out, OperatorState&) const override {
    ++finishes;
    out.Reset();
    return OpResult::kNeedMoreInput;
  }
  mutable uint32_t finishes = 0;
};

// Keeps the rows whose first column is not negative, in place, holding the
// rows it has seen for the run.
class KeepNonNegative final : public Transform {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }
  void DescribeColumns(StepColumns*) const override {}

  explicit KeepNonNegative(bool hold) : hold_(hold) {}

  struct State : OperatorState {
    explicit State(Context& context) : OperatorState(context) {}
    std::vector<uint32_t>& selected = NewForState<std::vector<uint32_t>>();
    FlexVector<int64_t>* seen = nullptr;
  };
  OperatorState* MakeState(Context& context) const override {
    auto state = context.NewState<State>();
    if (hold_) {
      state->seen = &state->template NewForRun<FlexVector<int64_t>>();
      seen = state->seen;
    }
    return state;
  }
  bool Process(RowBatch& batch, OperatorState& state) const override {
    auto& s = state.Cast<State>();
    s.selected.clear();
    for (uint32_t i = 0; i < batch.size(); ++i) {
      int64_t value = batch.Value<int64_t>(0, i);
      if (s.seen) {
        s.seen->push_back(value);
      }
      if (value >= 0)
        s.selected.push_back(i);
    }
    batch.mutable_selection().Keep(s.selected);
    return true;
  }
  mutable const FlexVector<int64_t>* seen = nullptr;

 private:
  bool hold_;
};

std::vector<int64_t> ReadAll(RowCursor& cursor) {
  std::vector<int64_t> rows;
  for (bool more = cursor.Open(); more; more = cursor.Next())
    rows.push_back(cursor.Value<int64_t>(0));
  return rows;
}

class ExecutorBoundaryContractTest : public testing::TestWithParam<uint32_t> {};

TEST_P(ExecutorBoundaryContractTest, FilteringIsIndependentOfBatchBoundaries) {
  ObjectArena arena;
  std::vector<int64_t> expected;
  std::vector<std::vector<int64_t>> chunks(2);  // initial empty output
  for (uint32_t i = 0; i < 4103; ++i) {
    if (chunks.back().size() == GetParam()) {
      chunks.emplace_back();
      chunks.emplace_back();  // empty between nonempty batches
    }
    int64_t value = i % 7 == 0 ? static_cast<int64_t>(i) : -1;
    chunks.back().push_back(value);
    if (value >= 0)
      expected.push_back(value);
  }
  chunks.emplace_back();
  ContractSource source(std::move(chunks));
  FlexVector<Pipeline::Step> ops;
  ops.push_back(arena.New<ContractFilter>());
  Pipeline pipeline(source, std::move(ops));
  RowCursor cursor(pipeline);
  for (uint32_t run = 0; run < 2; ++run) {
    std::vector<int64_t> actual;
    for (bool more = cursor.Open(); more && !cursor.eof(); more = cursor.Next())
      actual.push_back(cursor.Value<int64_t>(0));
    EXPECT_EQ(actual, expected);
    EXPECT_TRUE(cursor.status().ok());
  }
}

INSTANTIATE_TEST_SUITE_P(BatchSizes,
                         ExecutorBoundaryContractTest,
                         testing::Values(1u, 2u, 7u, 127u, 2048u));

TEST(ExecutorContractTest, EmptySourceBatchesAreNotEofWithoutOperators) {
  ContractSource source({{}, {11}, {}, {22}, {}});
  Pipeline pipeline(source, {});
  RowCursor cursor(pipeline);
  std::vector<int64_t> actual;
  for (bool more = cursor.Open(); more && !cursor.eof(); more = cursor.Next())
    actual.push_back(cursor.Value<int64_t>(0));
  EXPECT_THAT(actual, testing::ElementsAre(11, 22));
  EXPECT_TRUE(cursor.status().ok());
}

TEST(ExecutorContractTest, FirstSurvivorDoesNotTriggerLookahead) {
  ObjectArena arena;
  ContractSource source({{-1, -2}, {9, 10}, {11}});
  auto filter = arena.New<ContractFilter>();
  auto* observed = filter;
  FlexVector<Pipeline::Step> ops;
  ops.push_back(std::move(filter));
  Pipeline pipeline(source, std::move(ops));
  {
    RowCursor cursor(pipeline);
    ASSERT_TRUE(cursor.Open());
    ASSERT_FALSE(cursor.eof());
    EXPECT_EQ(cursor.Value<int64_t>(0), 9);
    EXPECT_EQ(source.pulls, 2u);
    EXPECT_EQ(observed->evaluated, 4u);
    // The consumer stops after one row without requesting another batch.
  }
  EXPECT_EQ(source.pulls, 2u);
}

TEST(ExecutorContractTest, SourceFailureDoesNotFinalizeBufferedOperators) {
  ObjectArena arena;
  ContractSource source({{11}}, true);
  auto probe = arena.New<FinishProbe>();
  auto* observed = probe;
  FlexVector<Pipeline::Step> ops;
  ops.push_back(std::move(probe));
  Pipeline pipeline(source, std::move(ops));
  RowCursor cursor(pipeline);
  ASSERT_TRUE(cursor.Open());
  EXPECT_EQ(cursor.Value<int64_t>(0), 11);
  EXPECT_FALSE(cursor.Next());
  EXPECT_FALSE(cursor.status().ok());
  EXPECT_EQ(observed->finishes, 0u);
  uint32_t pulls = source.pulls;
  EXPECT_FALSE(cursor.Next());
  EXPECT_EQ(source.pulls, pulls);
}

// A plan known to return no rows still finishes its operators, every run.
TEST(ExecutorContractTest, EmptySourceFinishesOperators) {
  ObjectArena arena;
  EmptySource source;
  FlexVector<Pipeline::Step> ops;
  auto probe = arena.New<FinishProbe>();
  FinishProbe* observed = probe;
  ops.push_back(std::move(probe));
  Pipeline pipeline(source, std::move(ops));
  RowCursor cursor(pipeline);
  for (uint32_t run = 1; run <= 2; ++run) {
    EXPECT_FALSE(cursor.Open());
    EXPECT_TRUE(cursor.status().ok());
    EXPECT_EQ(observed->finishes, run);
  }
}

// A batch marked last ends the run without another pull, every run.
TEST(ExecutorContractTest, LastBatchEndsTheRunWithoutAnotherPull) {
  ContractSource source({{1, 2}, {3}}, false, true);
  Pipeline pipeline(source, {});
  RowCursor cursor(pipeline);
  for (uint32_t run = 1; run <= 2; ++run) {
    EXPECT_THAT(ReadAll(cursor), testing::ElementsAre(1, 2, 3));
    EXPECT_EQ(source.pulls, 2 * run);
    EXPECT_FALSE(cursor.Next());
    EXPECT_TRUE(cursor.status().ok());
  }
}

// So does a last batch a transform keeps no rows of.
TEST(ExecutorContractTest, EmptiedLastBatchEndsTheRunWithoutAnotherPull) {
  ObjectArena arena;
  ContractSource source({{1}, {-1, -2}}, false, true);
  FlexVector<Pipeline::Step> steps;
  steps.push_back(arena.New<KeepNonNegative>(false));
  Pipeline pipeline(source, std::move(steps));
  RowCursor cursor(pipeline);
  for (uint32_t run = 1; run <= 2; ++run) {
    EXPECT_THAT(ReadAll(cursor), testing::ElementsAre(1));
    EXPECT_EQ(source.pulls, 2 * run);
    EXPECT_TRUE(cursor.status().ok());
  }
}

// A step holding state for the run has it ended when the rows end, without
// another pull when the last batch says it is the last.
TEST(ExecutorContractTest, LastBatchStillEndsTheRunsOfHoldingSteps) {
  ObjectArena arena;
  ContractSource source({{1}, {2, -1}}, false, true);
  auto keep = arena.New<KeepNonNegative>(true);
  const KeepNonNegative* observed = keep;
  FlexVector<Pipeline::Step> steps;
  steps.push_back(std::move(keep));
  Pipeline pipeline(source, std::move(steps));
  RowCursor cursor(pipeline);
  ASSERT_TRUE(cursor.Open());
  ASSERT_TRUE(cursor.Next());
  EXPECT_EQ(cursor.Value<int64_t>(0), 2);
  EXPECT_EQ(observed->seen->size(), 3u);
  EXPECT_FALSE(cursor.Next());
  EXPECT_TRUE(observed->seen->empty());
  EXPECT_EQ(source.pulls, 2u);
}

// Operators after the source are finished even when its last batch is marked.
TEST(ExecutorContractTest, LastBatchStillFinishesOperators) {
  ObjectArena arena;
  ContractSource source({{1}, {2}}, false, true);
  auto probe = arena.New<FinishProbe>();
  FinishProbe* observed = probe;
  FlexVector<Pipeline::Step> ops;
  ops.push_back(std::move(probe));
  Pipeline pipeline(source, std::move(ops));
  RowCursor cursor(pipeline);
  for (uint32_t run = 1; run <= 2; ++run) {
    EXPECT_THAT(ReadAll(cursor), testing::ElementsAre(1, 2));
    EXPECT_EQ(observed->finishes, run);
  }
}

TEST(ExecutorContractTest, CombineBatchesKeepsOrder) {
  ObjectArena arena;
  ContractSource source({{}, {1}, {2}, {3}, {4}, {5}});
  FlexVector<Pipeline::Step> ops;
  ops.push_back(arena.New<CombineBatches>());
  Pipeline pipeline(source, std::move(ops));
  Context context;
  auto state = pipeline.MakeState(context);
  RowBatch out;
  ASSERT_TRUE(pipeline.GetData(out, *state));
  EXPECT_THAT(test::ReadColumn<int64_t>(out, 0),
              testing::ElementsAre(1, 2, 3, 4, 5));
  EXPECT_FALSE(pipeline.GetData(out, *state));
  EXPECT_TRUE(state->context().error().ok());
}

}  // namespace
}  // namespace perfetto::trace_processor::core::exec
