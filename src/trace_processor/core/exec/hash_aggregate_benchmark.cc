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

#include <benchmark/benchmark.h>
#include <algorithm>
#include <cstdint>
#include <memory>
#include <numeric>
#include <random>
#include <utility>
#include <vector>

#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/hash_aggregate.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/test_utils.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"

// Drops duplicate rows for each kind of key. The number of distinct rows
// ranges from a few to nearly one per row. Rows are either shuffled or
// clustered in runs, as when the input is sorted.

namespace perfetto::trace_processor::core::exec {
namespace {

enum Shape : int64_t {
  kInt64 = 0,
  kTwoInt64 = 1,
  kString = 2,
};

// Arguments: key kind, number of distinct rows, 1 if rows are clustered in
// runs and 0 if shuffled, and number of full input batches.
void BM_Distinct(benchmark::State& state) {
  auto shape = static_cast<Shape>(state.range(0));
  auto distinct = static_cast<uint32_t>(state.range(1));
  bool clustered = state.range(2) != 0;
  auto rows = static_cast<uint32_t>(state.range(3)) * kMaxBatchRows;

  std::vector<int64_t> ints;
  std::vector<int64_t> seconds;
  std::vector<StringPool::Id> strings;
  // Shuffle the rows so keys do not repeat in a fixed order. A fixed order
  // would let the hardware prefetcher hide the cost of random access.
  std::vector<uint32_t> order(rows);
  std::iota(order.begin(), order.end(), 0);
  std::shuffle(order.begin(), order.end(), std::mt19937(1));
  for (uint32_t i = 0; i < rows; ++i) {
    uint32_t key = clustered
                       ? static_cast<uint32_t>(uint64_t{i} * distinct / rows)
                       : (order[i] * 2654435761u) % distinct;
    // Spread keys out like ids and timestamps, instead of 0..distinct.
    ints.push_back(int64_t{key} * 1000003);
    seconds.push_back(int64_t{key} % 7);
    strings.push_back(StringPool::Id::Raw(key + 1));
  }
  std::vector<RowBatch> batches;
  for (uint32_t at = 0; at < rows; at += kMaxBatchRows) {
    RowBatch& batch = batches.emplace_back();
    switch (shape) {
      case kInt64:
        batch.AddBorrowedColumn(ColumnView::Reference(
            StorageType{Int64{}}, ints.data(), nullptr, at));
        break;
      case kTwoInt64:
        batch.AddBorrowedColumn(ColumnView::Reference(
            StorageType{Int64{}}, ints.data(), nullptr, at));
        batch.AddBorrowedColumn(ColumnView::Reference(
            StorageType{Int64{}}, seconds.data(), nullptr, at));
        break;
      case kString:
        batch.AddBorrowedColumn(ColumnView::Reference(
            StorageType{String{}}, strings.data(), nullptr, at));
        break;
    }
    batch.SetRowCount(kMaxBatchRows);
  }
  std::vector<uint32_t> columns = shape == kTwoInt64
                                      ? std::vector<uint32_t>{0, 1}
                                      : std::vector<uint32_t>{0};

  Distinct op(FlexVector<uint32_t>::CopyOf(columns));
  Context context;
  OperatorState* op_state = op.MakeState(context);
  RowBatch out;
  for (auto _ : state) {
    for (const RowBatch& batch : batches) {
      out.CopyFrom(batch);
      op.Process(out, *op_state);
      benchmark::DoNotOptimize(out.size());
    }
    op_state->context().EndRun();
    op_state->context().StartRun();
  }
  state.SetItemsProcessed(static_cast<int64_t>(state.iterations()) * rows);
}
BENCHMARK(BM_Distinct)
    // One Int64 key, from a few distinct rows to one per row.
    ->Args({kInt64, 8, 0, 16})
    ->Args({kInt64, 512, 0, 16})
    ->Args({kInt64, 32768, 0, 16})
    ->Args({kInt64, 512, 1, 16})
    // Mostly distinct rows over a larger input, so the table exceeds caches.
    ->Args({kInt64, 1 << 18, 0, 128})
    // Other key kinds, with a moderate number of distinct rows.
    ->Args({kTwoInt64, 512, 0, 16})
    ->Args({kString, 512, 0, 16});

}  // namespace
}  // namespace perfetto::trace_processor::core::exec

// GROUP BY one Int64 key with one to four aggregates. Most queries use one to
// three. The aggregates are, in order:
//  - COUNT(*)
//  - SUM over a column with no nulls
//  - SUM over a column where a quarter of the rows are null
//  - SUM over another column with no nulls
//
// Rows are shuffled so keys do not repeat in a fixed order. A fixed order
// would let the hardware prefetcher hide the cost of random access.

namespace perfetto::trace_processor::core::exec {
namespace {

// The first `count` of the aggregates listed at the top.
FlexVector<AggregateCall> FirstCalls(uint32_t count) {
  FlexVector<AggregateCall> calls = {
      test::CountStar(), test::IntAggregate("SUM", 1),
      test::IntAggregate("SUM", 2), test::IntAggregate("SUM", 3)};
  calls.resize(count);
  return calls;
}

void Run(benchmark::State& state,
         bool keyed,
         uint32_t distinct,
         uint32_t batch_count,
         FlexVector<AggregateCall> calls) {
  ObjectArena arena;
  uint32_t rows = batch_count * kMaxBatchRows;
  std::vector<uint32_t> order(rows);
  std::iota(order.begin(), order.end(), 0);
  std::shuffle(order.begin(), order.end(), std::mt19937(1));
  // The key column, then the columns to sum.
  std::vector<int64_t> columns[4];
  BitVector quarter = BitVector::CreateWithSize(rows);
  for (uint32_t i = 0; i < rows; ++i) {
    uint32_t hash = order[i] * 2654435761u;
    columns[0].push_back(hash % distinct);
    columns[1].push_back(hash >> 24);
    columns[2].push_back(hash >> 20);
    columns[3].push_back(static_cast<int64_t>(hash >> 8) - (1 << 23));
    quarter.change(i, hash % 4 != 0);
  }
  std::vector<RowBatch> batches;
  for (uint32_t at = 0; at < rows; at += kMaxBatchRows) {
    RowBatch& batch = batches.emplace_back();
    for (uint32_t c = 0; c < 4; ++c) {
      batch.AddBorrowedColumn(
          ColumnView::Reference(StorageType{Int64{}}, columns[c].data(),
                                c == 2 ? &quarter : nullptr, at));
    }
    batch.SetRowCount(kMaxBatchRows);
  }
  test::BreakerRun run(
      batches, arena.New<HashAggregate>(HashAggregateSpec{
                   keyed ? FlexVector<uint32_t>{0} : FlexVector<uint32_t>{},
                   std::move(calls)}));
  for (auto _ : state) {
    benchmark::DoNotOptimize(run.Run());
  }
  state.SetItemsProcessed(static_cast<int64_t>(state.iterations()) * rows);
}

// Arguments: number of distinct keys across 16 batches, and number of
// aggregates.
void BM_HashAggregate(benchmark::State& state) {
  Run(state, true, static_cast<uint32_t>(state.range(0)), 16,
      FirstCalls(static_cast<uint32_t>(state.range(1))));
}
BENCHMARK(BM_HashAggregate)->ArgsProduct({{8, 512, 8192, 32768}, {1, 3}});

// Like BM_HashAggregate with no keys, so every row is in one group. Argument:
// number of aggregates.
void BM_HashAggregateNoKeys(benchmark::State& state) {
  Run(state, false, 1, 16, FirstCalls(static_cast<uint32_t>(state.range(0))));
}
BENCHMARK(BM_HashAggregateNoKeys)->DenseRange(1, 4);

// MIN and MAX with no keys. Argument: 0 for a column with no nulls, 1 for one
// where a quarter of the rows are null.
void BM_HashAggregateNoKeysMinMax(benchmark::State& state) {
  uint32_t column = state.range(0) ? 2 : 1;
  Run(state, false, 1, 16,
      {test::IntAggregate("MIN", column), test::IntAggregate("MAX", column)});
}
BENCHMARK(BM_HashAggregateNoKeysMinMax)->DenseRange(0, 1);

// Like BM_HashAggregate but over 10M rows, to compare with other engines.
void BM_HashAggregateLarge(benchmark::State& state) {
  Run(state, true, static_cast<uint32_t>(state.range(0)), 4883,
      FirstCalls(static_cast<uint32_t>(state.range(1))));
}
BENCHMARK(BM_HashAggregateLarge)
    ->ArgsProduct({{8, 512, 8192, 1 << 20}, {1, 2, 3, 4}})
    ->Unit(benchmark::kMillisecond);

}  // namespace
}  // namespace perfetto::trace_processor::core::exec
