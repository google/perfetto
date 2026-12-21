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
#include <optional>
#include <random>
#include <utility>
#include <variant>
#include <vector>

#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/exec/dataframe_scan.h"
#include "src/trace_processor/core/exec/expand.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/pipeline.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/test_utils.h"
#include "src/trace_processor/core/exec/tree_order.h"
#include "src/trace_processor/core/util/flex_vector.h"

namespace perfetto::trace_processor::core::exec {
namespace {

// The shape of stack_profile_callsite: the id is the row, the parent is a
// sparse-null reference to an earlier row.
inline constexpr auto kIdColumn = dataframe::CreateTypedDataframeSpec(
    {"id", "parent_id"},
    dataframe::CreateTypedColumnSpec(Id{},
                                     NonNull{},
                                     IdSorted{},
                                     NoDuplicates{}),
    dataframe::CreateTypedColumnSpec(Uint32{},
                                     SparseNullWithPopcountAlways{},
                                     Unsorted{},
                                     HasDuplicates{}));

// The same tree, but with ids spread over three times their range, as they
// would be after filtering a larger table.
inline constexpr auto kScatteredIds = dataframe::CreateTypedDataframeSpec(
    {"id", "parent_id"},
    dataframe::CreateTypedColumnSpec(Uint32{},
                                     NonNull{},
                                     Unsorted{},
                                     NoDuplicates{}),
    dataframe::CreateTypedColumnSpec(Uint32{},
                                     SparseNullWithPopcountAlways{},
                                     Unsorted{},
                                     HasDuplicates{}));

std::optional<uint32_t> ParentOf(uint32_t row) {
  if (row == 0) {
    return std::nullopt;
  }
  return (row - 1) / 2;
}

void RunTreeNumberNodes(benchmark::State& state,
                        const dataframe::Dataframe& df) {
  // Before every batch and state, which hold its buffers.
  Context context;
  DataframeScan scan({&df.column(0), &df.column(1)}, df.row_count(),
                     ReadDirection::kForwards);
  OperatorState* scan_state = scan.MakeState(context);
  TreeNumberNodes op(0, 1, "TREE");
  OperatorState* op_state = op.MakeState(context);
  RowBatch in;
  RowBatch out;
  for (auto _ : state) {
    scan.Rewind(*scan_state);
    op_state->context().EndRun();
    op_state->context().StartRun();
    while (scan.GetData(in, *scan_state)) {
      out.CopyFrom(in);
      if (!op.Process(out, *op_state)) {
        state.SkipWithError(op_state->context().error().c_message());
        return;
      }
      benchmark::DoNotOptimize(out.column(3).data());
    }
  }
  state.SetItemsProcessed(static_cast<int64_t>(state.iterations()) *
                          df.row_count());
}

dataframe::Dataframe BuildIdColumn(uint32_t rows, StringPool* pool) {
  dataframe::Dataframe df =
      dataframe::Dataframe::CreateFromTypedSpec(kIdColumn, pool);
  for (uint32_t row = 0; row < rows; ++row) {
    df.InsertUnchecked(kIdColumn, std::monostate{}, ParentOf(row));
  }
  df.Finalize();
  return df;
}

// The cost of the scan alone, to compare the operator against.
void BM_TreeNumberNodesScanOnly(benchmark::State& state) {
  // Before every batch and state, which hold its buffers.
  Context context;
  StringPool pool;
  dataframe::Dataframe df =
      BuildIdColumn(static_cast<uint32_t>(state.range(0)), &pool);
  DataframeScan scan({&df.column(0), &df.column(1)}, df.row_count(),
                     ReadDirection::kForwards);
  OperatorState* scan_state = scan.MakeState(context);
  RowBatch in;
  for (auto _ : state) {
    scan.Rewind(*scan_state);
    while (scan.GetData(in, *scan_state)) {
      benchmark::DoNotOptimize(in.column(1).data());
    }
  }
  state.SetItemsProcessed(static_cast<int64_t>(state.iterations()) *
                          df.row_count());
}
BENCHMARK(BM_TreeNumberNodesScanOnly)->Arg(10000)->Arg(100000)->Arg(1000000);

void BM_TreeNumberNodesIdColumn(benchmark::State& state) {
  StringPool pool;
  dataframe::Dataframe df =
      BuildIdColumn(static_cast<uint32_t>(state.range(0)), &pool);
  RunTreeNumberNodes(state, df);
}
BENCHMARK(BM_TreeNumberNodesIdColumn)->Arg(10000)->Arg(100000)->Arg(1000000);

void BM_TreeNumberNodesScatteredIds(benchmark::State& state) {
  StringPool pool;
  dataframe::Dataframe df =
      dataframe::Dataframe::CreateFromTypedSpec(kScatteredIds, &pool);
  const auto rows = static_cast<uint32_t>(state.range(0));
  for (uint32_t row = 0; row < rows; ++row) {
    std::optional<uint32_t> parent = ParentOf(row);
    if (parent) {
      *parent *= 3;
    }
    df.InsertUnchecked(kScatteredIds, row * 3, parent);
  }
  df.Finalize();
  RunTreeNumberNodes(state, df);
}
BENCHMARK(BM_TreeNumberNodesScatteredIds)
    ->Arg(10000)
    ->Arg(100000)
    ->Arg(1000000);

}  // namespace

namespace {

inline constexpr auto kTree = dataframe::CreateTypedDataframeSpec(
    {"id", "parent_id"},
    dataframe::CreateTypedColumnSpec(Uint32{},
                                     NonNull{},
                                     Unsorted{},
                                     NoDuplicates{}),
    dataframe::CreateTypedColumnSpec(Uint32{},
                                     SparseNullWithPopcountAlways{},
                                     Unsorted{},
                                     HasDuplicates{}));

enum class Arrival : int64_t { kParentFirst, kChildFirst, kShuffled };

std::optional<uint32_t> OrderParentOf(uint32_t id) {
  if (id == 0) {
    return std::nullopt;
  }
  return (id - 1) / 2;
}

// A binary tree of `rows` nodes whose rows arrive in the given order.
dataframe::Dataframe BuildTree(uint32_t rows,
                               Arrival arrival,
                               StringPool* pool) {
  std::vector<uint32_t> ids(rows);
  for (uint32_t i = 0; i < rows; ++i) {
    ids[i] = i;
  }
  if (arrival == Arrival::kChildFirst) {
    std::reverse(ids.begin(), ids.end());
  } else if (arrival == Arrival::kShuffled) {
    std::mt19937 rng(7);
    std::shuffle(ids.begin(), ids.end(), rng);
  }
  dataframe::Dataframe df =
      dataframe::Dataframe::CreateFromTypedSpec(kTree, pool);
  for (uint32_t id : ids) {
    df.InsertUnchecked(kTree, id, OrderParentOf(id));
  }
  df.Finalize();
  return df;
}

void Run(benchmark::State& state,
         const Source& source,
         uint32_t rows,
         const Pipelines* pipelines) {
  // Before every batch and state, which hold its buffers.
  Context context;
  context.SetPipelines(pipelines);
  OperatorState* run = source.MakeState(context);
  RowBatch out;
  for (auto _ : state) {
    Restart(source, *run);
    while (source.GetData(out, *run)) {
      benchmark::DoNotOptimize(out.column(2).data());
    }
    if (!run->context().error().ok()) {
      state.SkipWithError(run->context().error().c_message());
      return;
    }
  }
  state.SetItemsProcessed(static_cast<int64_t>(state.iterations()) * rows);
}

// Numbering alone, to compare the ordering against.
void BM_TreeOrderNumberOnly(benchmark::State& state) {
  ObjectArena arena;
  StringPool pool;
  auto rows = static_cast<uint32_t>(state.range(0));
  dataframe::Dataframe df =
      BuildTree(rows, static_cast<Arrival>(state.range(1)), &pool);
  DataframeScan scan({&df.column(0), &df.column(1)}, df.row_count(),
                     ReadDirection::kForwards);
  FlexVector<Pipeline::Step> ops;
  ops.push_back(arena.New<Expand>(FlexVector<uint32_t>{1}));
  ops.push_back(arena.New<TreeNumberNodes>(0u, 1u, "TREE"));
  Pipeline pipeline(scan, std::move(ops));
  Run(state, pipeline, rows, nullptr);
}

void BM_TreeParentFirst(benchmark::State& state) {
  ObjectArena arena;
  StringPool pool;
  auto rows = static_cast<uint32_t>(state.range(0));
  dataframe::Dataframe df =
      BuildTree(rows, static_cast<Arrival>(state.range(1)), &pool);
  DataframeScan scan({&df.column(0), &df.column(1)}, df.row_count(),
                     ReadDirection::kForwards);
  FlexVector<Pipeline::Step> ops;
  ops.push_back(arena.New<Expand>(FlexVector<uint32_t>{1}));
  ops.push_back(arena.New<TreeNumberNodes>(0u, 1u, "TREE"));
  ops.push_back(arena.New<TreeParentFirst>(2u, 3u, "TREE"));
  Pipeline pipeline(scan, std::move(ops));
  Run(state, pipeline, rows, nullptr);
}

void BM_TreeChildFirst(benchmark::State& state) {
  ObjectArena arena;
  StringPool pool;
  auto rows = static_cast<uint32_t>(state.range(0));
  dataframe::Dataframe df =
      BuildTree(rows, static_cast<Arrival>(state.range(1)), &pool);
  DataframeScan scan({&df.column(0), &df.column(1)}, df.row_count(),
                     ReadDirection::kForwards);
  FlexVector<Pipeline::Step> ops;
  ops.push_back(arena.New<Expand>(FlexVector<uint32_t>{1}));
  ops.push_back(arena.New<TreeNumberNodes>(0u, 1u, "TREE"));
  // A plan ends the pipeline in the breaker, and serves it to the next.
  Pipelines pipelines;
  auto child_first = arena.New<TreeChildFirst>(2u, 3u, "TREE");
  const TreeChildFirst& breaker = *child_first;
  uint32_t id = pipelines.Add(arena.New<Pipeline>(scan, std::move(ops)),
                              std::move(child_first));
  Served order(id, breaker);
  Run(state, order, rows, &pipelines);
}

void Arrivals(benchmark::internal::Benchmark* b) {
  for (int64_t rows : {10000, 1000000}) {
    for (Arrival arrival :
         {Arrival::kParentFirst, Arrival::kChildFirst, Arrival::kShuffled}) {
      b->Args({rows, static_cast<int64_t>(arrival)});
    }
  }
}

BENCHMARK(BM_TreeOrderNumberOnly)->Apply(Arrivals);
BENCHMARK(BM_TreeParentFirst)->Apply(Arrivals);
BENCHMARK(BM_TreeChildFirst)->Apply(Arrivals);

}  // namespace
}  // namespace perfetto::trace_processor::core::exec
