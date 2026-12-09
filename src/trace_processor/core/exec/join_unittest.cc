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
#include "src/trace_processor/core/exec/column_view.h"
#include "src/trace_processor/core/exec/context.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/pipeline.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/selection.h"
#include "src/trace_processor/core/exec/sink.h"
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

ColumnView Ints(base::Span<const int64_t> values,
                const BitVector* validity = nullptr) {
  return ColumnView::Reference(StorageType{Int64{}}, values.data(), validity);
}

struct Result {
  std::vector<Row> rows;
  base::Status status;
  // The most rows any output batch had.
  uint32_t largest = 0;
};

// Joins `probe` to `build`, whose batches each have `key_count` keys then an
// Int64 value. Outputs each probe row's value and the build row's value.
Result RunJoin(JoinSpec::Kind kind,
               std::vector<const RowBatch*> build,
               std::vector<const RowBatch*> probe,
               uint32_t key_count = 1) {
  ObjectArena arena;
  Pipelines pipelines;
  test::BatchesSource build_source(std::move(build));
  FlexVector<uint32_t> keys;
  BitVector unread = BitVector::CreateWithSize(key_count + 1, true);
  unread.clear(key_count);
  for (uint32_t k = 0; k < key_count; ++k) {
    keys.push_back(k);
  }
  JoinBuild sink(FlexVector<uint32_t>::CopyOf(keys), std::move(unread));
  uint32_t id = pipelines.Add(
      arena.New<Pipeline>(build_source, FlexVector<Pipeline::Step>()), &sink);
  JoinSpec spec;
  spec.kind = kind;
  spec.probe_keys = std::move(keys);
  spec.build = id;
  spec.outputs.push_back({key_count, StorageType{Int64{}}});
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
      if (batch.IsValid(key_count + 1, i)) {
        right = batch.Value<int64_t>(key_count + 1, i);
      }
      result.rows.emplace_back(batch.Value<int64_t>(key_count, i), right);
    }
  }
  result.status = context.error();
  std::sort(result.rows.begin(), result.rows.end());
  return result;
}

std::vector<Row> Rows(JoinSpec::Kind kind,
                      std::vector<const RowBatch*> build,
                      std::vector<const RowBatch*> probe,
                      uint32_t key_count = 1) {
  Result result = RunJoin(kind, std::move(build), std::move(probe), key_count);
  EXPECT_TRUE(result.status.ok()) << result.status.message();
  return result.rows;
}

constexpr JoinSpec::Kind kInner = JoinSpec::Kind::kInner;
constexpr JoinSpec::Kind kLeft = JoinSpec::Kind::kLeft;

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

}  // namespace
}  // namespace perfetto::trace_processor::core::exec
