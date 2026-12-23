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

#include "src/trace_processor/core/exec/join.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/pipeline.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/test_utils.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/core/util/object_arena.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core::exec {
namespace {

// A probe row's value, then its build row's value, or null if it has none.
using Row = std::pair<int64_t, std::optional<int64_t>>;

// A batch of `count` rows of `columns`, borrowing their storage.
RowBatch Batch(std::vector<ColumnView> columns, uint32_t count) {
  RowBatch batch;
  for (const ColumnView& column : columns) {
    batch.AddBorrowedColumn(column);
  }
  batch.SetRowCount(count);
  return batch;
}

ColumnView Ints(base::Span<const int64_t> values) {
  return ColumnView::Reference(StorageType{Int64{}}, values.data());
}

struct Result {
  std::vector<Row> rows;
  base::Status status;
  // The most rows any output batch had.
  uint32_t largest = 0;
};

// Joins `probe` to `build`, whose batches each have a key then an Int64 value.
// Outputs each probe row's value and the build row's value.
Result RunJoin(JoinSpec::Kind kind,
               std::vector<const RowBatch*> build,
               std::vector<const RowBatch*> probe,
               JoinKeyOrder key_order = JoinKeyOrder::kGeneral) {
  ObjectArena arena;
  Pipelines pipelines;
  test::BatchesSource build_source(std::move(build));
  FlexVector<uint32_t> keys;
  keys.push_back(0);
  BitVector unread = BitVector::CreateWithSize(2, true);
  unread.clear(1);
  if (key_order == JoinKeyOrder::kSetId) {
    unread.clear(0);
  }
  JoinBuild sink(FlexVector<uint32_t>::CopyOf(keys), std::move(unread),
                 key_order);
  uint32_t id = pipelines.Add(
      arena.New<Pipeline>(build_source, FlexVector<Pipeline::Step>()), &sink);
  JoinSpec spec;
  spec.kind = kind;
  spec.probe_keys = std::move(keys);
  spec.build = id;
  spec.outputs.push_back({1, StorageType{Int64{}}});
  Join join(std::move(spec));
  test::BatchesSource probe_source(std::move(probe));
  FlexVector<Pipeline::Step> steps;
  steps.push_back(static_cast<const Operator*>(&join));
  Pipeline main(probe_source, std::move(steps));
  Context context;
  context.SetPipelines(&pipelines);
  OperatorState* state = main.MakeState(context);
  Restart(main, *state);
  Result result;
  RowBatch batch;
  while (main.GetData(batch, *state)) {
    result.largest = std::max(result.largest, batch.size());
    for (uint32_t i = 0; i < batch.size(); ++i) {
      std::optional<int64_t> right;
      if (batch.IsValid(2, i)) {
        right = batch.Value<int64_t>(2, i);
      }
      result.rows.emplace_back(batch.Value<int64_t>(1, i), right);
    }
  }
  result.status = context.error();
  std::sort(result.rows.begin(), result.rows.end());
  return result;
}

std::vector<Row> Rows(JoinSpec::Kind kind,
                      std::vector<const RowBatch*> build,
                      std::vector<const RowBatch*> probe,
                      JoinKeyOrder key_order = JoinKeyOrder::kGeneral) {
  Result result = RunJoin(kind, std::move(build), std::move(probe), key_order);
  EXPECT_TRUE(result.status.ok()) << result.status.message();
  return result.rows;
}

constexpr JoinSpec::Kind kInner = JoinSpec::Inner{};
constexpr JoinSpec::Kind kLeft = JoinSpec::Left{};

// A key with several build rows is output once with each. A left join
// outputs a row without a match once.
TEST(JoinTest, KeysWithSeveralBuildRows) {
  std::vector<int64_t> build_keys = {1, 2, 1, 1};
  std::vector<int64_t> build_values = {10, 20, 11, 12};
  RowBatch build = Batch({Ints(build_keys), Ints(build_values)}, 4);
  std::vector<int64_t> keys = {1, 3, 2, 1};
  std::vector<int64_t> values = {0, 1, 2, 3};
  RowBatch probe = Batch({Ints(keys), Ints(values)}, 4);
  EXPECT_THAT(
      Rows(kInner, {&build}, {&probe}),
      testing::ElementsAre(Row{0, 10}, Row{0, 11}, Row{0, 12}, Row{2, 20},
                           Row{3, 10}, Row{3, 11}, Row{3, 12}));
  EXPECT_THAT(Rows(kLeft, {&build}, {&probe}),
              testing::ElementsAre(Row{0, 10}, Row{0, 11}, Row{0, 12},
                                   Row{1, std::nullopt}, Row{2, 20}, Row{3, 10},
                                   Row{3, 11}, Row{3, 12}));
}

// A probe batch can keep its rows in any order, as after a sort.
TEST(JoinTest, ProbeRowsReadBackwards) {
  std::vector<int64_t> build_keys = {30, 10, 40};
  std::vector<int64_t> build_values = {3, 1, 4};
  RowBatch build = Batch({Ints(build_keys), Ints(build_values)}, 3);
  std::vector<int64_t> keys = {10, 20, 30, 40};
  std::vector<int64_t> values = {0, 1, 2, 3};
  RowBatch probe = Batch({Ints(keys), Ints(values)}, 4);
  probe.mutable_selection().Reverse();
  EXPECT_THAT(Rows(kInner, {&build}, {&probe}),
              testing::ElementsAre(Row{0, 1}, Row{2, 3}, Row{3, 4}));
  EXPECT_THAT(Rows(kLeft, {&build}, {&probe}),
              testing::ElementsAre(Row{0, 1}, Row{1, std::nullopt}, Row{2, 3},
                                   Row{3, 4}));
}

// A build side which starts as a sequence and later breaks it is hashed from
// its first row, and keys repeating across batches are all found.
TEST(JoinTest, SequenceBrokenInALaterBatch) {
  std::vector<int64_t> first = test::Sequence(kMaxBatchRows + 5);
  RowBatch build_a = Batch({Ints(first), Ints(first)}, kMaxBatchRows);
  RowBatch build_b = Batch({Ints(first), Ints(first)}, 5);
  test::Window(&build_b, kMaxBatchRows, 5);
  constexpr int64_t kNext = int64_t{kMaxBatchRows} + 1;
  std::vector<int64_t> again = {3, kNext};
  std::vector<int64_t> again_values = {-3, -1};
  RowBatch build_c = Batch({Ints(again), Ints(again_values)}, 2);
  std::vector<int64_t> keys = {3, kNext, kNext + 8, 0};
  std::vector<int64_t> values = {0, 1, 2, 3};
  RowBatch probe = Batch({Ints(keys), Ints(values)}, 4);
  EXPECT_THAT(Rows(kInner, {&build_a, &build_b, &build_c}, {&probe}),
              testing::ElementsAre(Row{0, -3}, Row{0, 3}, Row{1, -1},
                                   Row{1, kNext}, Row{3, 0}));
}

// With no build rows, an inner join outputs nothing and a left join every
// row, whatever type its key is.
TEST(JoinTest, EmptyBuildSide) {
  std::vector<int64_t> keys = {4, 5};
  std::vector<int64_t> values = {0, 1};
  RowBatch probe = Batch({Ints(keys), Ints(values)}, 2);
  EXPECT_THAT(Rows(kInner, {}, {&probe}), testing::IsEmpty());
  EXPECT_THAT(Rows(kLeft, {}, {&probe}),
              testing::ElementsAre(Row{0, std::nullopt}, Row{1, std::nullopt}));
  RowBatch empty = Batch({Ints(keys), Ints(values)}, 0);
  EXPECT_THAT(Rows(kLeft, {&empty}, {&probe}),
              testing::ElementsAre(Row{0, std::nullopt}, Row{1, std::nullopt}));
}

TEST(JoinTest, SequenceAndSetIdKeyOrders) {
  // Sequence build side: keys 0..3 -> values 10..40.
  std::vector<int64_t> seq_keys = {0, 1, 2, 3};
  std::vector<int64_t> seq_vals = {10, 20, 30, 40};
  RowBatch seq_build = Batch({Ints(seq_keys), Ints(seq_vals)}, 4);
  std::vector<int64_t> probe_keys = {3, 0, 5};
  std::vector<int64_t> probe_vals = {100, 101, 102};
  RowBatch seq_probe = Batch({Ints(probe_keys), Ints(probe_vals)}, 3);
  EXPECT_THAT(Rows(kInner, {&seq_build}, {&seq_probe}, JoinKeyOrder::kSequence),
              testing::ElementsAre(Row{100, 40}, Row{101, 10}));
  EXPECT_THAT(
      Rows(kLeft, {&seq_build}, {&seq_probe}, JoinKeyOrder::kSequence),
      testing::ElementsAre(Row{100, 40}, Row{101, 10}, Row{102, std::nullopt}));

  // SetId build side: contiguous runs keyed by first-appearance row index.
  // set_id 0 at [0, 2), set_id 2 at [2, 3), set_id 3 at [3, 6).
  std::vector<uint32_t> set_ids = {0, 0, 2, 3, 3, 3};
  BitVector sparse_valid = BitVector::CreateWithSize(6, false);
  sparse_valid.set(0);
  sparse_valid.set(2);
  sparse_valid.set(4);
  std::vector<uint32_t> popcount = {0};
  std::vector<int64_t> sparse_vals = {1000, 2000, 3000};
  RowBatch set_build =
      Batch({ColumnView::Reference(StorageType{Uint32{}}, set_ids.data()),
             ColumnView::Sparse(StorageType{Int64{}}, sparse_vals.data(),
                                &sparse_valid, popcount.data())},
            6);
  std::vector<int64_t> sp_keys = {2, 1, 3, 9};
  std::vector<int64_t> sp_vals = {0, 1, 2, 3};
  RowBatch set_probe = Batch({Ints(sp_keys), Ints(sp_vals)}, 4);
  EXPECT_THAT(Rows(kInner, {&set_build}, {&set_probe}, JoinKeyOrder::kSetId),
              testing::ElementsAre(Row{0, 2000}, Row{2, std::nullopt},
                                   Row{2, std::nullopt}, Row{2, 3000}));
  EXPECT_THAT(Rows(kLeft, {&set_build}, {&set_probe}, JoinKeyOrder::kSetId),
              testing::ElementsAre(Row{0, 2000}, Row{1, std::nullopt},
                                   Row{2, std::nullopt}, Row{2, std::nullopt},
                                   Row{2, 3000}, Row{3, std::nullopt}));
}

}  // namespace
}  // namespace perfetto::trace_processor::core::exec
