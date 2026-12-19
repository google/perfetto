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

#include <cstdint>
#include <optional>
#include <random>
#include <utility>
#include <variant>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/common/value_fetcher.h"
#include "src/trace_processor/core/dataframe/cursor.h"
#include "src/trace_processor/core/dataframe/cursor_impl.h"
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/core/exec/context.h"
#include "src/trace_processor/core/exec/dataframe_scan.h"
#include "src/trace_processor/core/exec/filter.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/param_value.h"
#include "src/trace_processor/core/exec/row_batch.h"

// Filters over random values, by how many rows each condition keeps. Random,
// as a branch per row is cheap when the rows kept follow a pattern. The
// argument is how many rows in 1000 a condition keeps.

namespace perfetto::trace_processor::core::exec {
namespace {

inline constexpr auto kSpec = dataframe::CreateTypedDataframeSpec(
    {"id", "i64", "u32a", "u32b", "dense", "sparse", "f64"},
    dataframe::CreateTypedColumnSpec(Id{}, NonNull{}, IdSorted{}),
    dataframe::CreateTypedColumnSpec(Int64{}, NonNull{}, Unsorted{}),
    dataframe::CreateTypedColumnSpec(Uint32{}, NonNull{}, Unsorted{}),
    dataframe::CreateTypedColumnSpec(Uint32{}, NonNull{}, Unsorted{}),
    dataframe::CreateTypedColumnSpec(Uint32{}, DenseNull{}, Unsorted{}),
    dataframe::CreateTypedColumnSpec(Int64{}, SparseNull{}, Unsorted{}),
    dataframe::CreateTypedColumnSpec(Double{}, NonNull{}, Unsorted{}));

constexpr uint32_t kRows = 1u << 20;
enum Column : uint32_t { kId, kI64, kU32a, kU32b, kDense, kSparse, kF64 };

struct Table {
  Table() : df(dataframe::Dataframe::CreateFromTypedSpec(kSpec, &pool)) {
    std::mt19937 rng(42);
    auto next = [&] { return static_cast<uint32_t>(rng() % 1000); };
    for (uint32_t i = 0; i < kRows; ++i) {
      std::optional<uint32_t> dense;
      std::optional<int64_t> sparse;
      // A fifth are null.
      if (rng() % 5) {
        dense = next();
      }
      if (rng() % 5) {
        sparse = next();
      }
      df.InsertUnchecked(kSpec, std::monostate{}, int64_t{next()}, next(),
                         next(), dense, sparse, double(next()));
    }
    df.Finalize();
  }
  StringPool pool;
  dataframe::Dataframe df;
};

const Table& GetTable() {
  static const Table* table = new Table();
  return *table;
}

struct Fetcher : ValueFetcher {
  using Type = int;
  static constexpr Type kInt64 = 0;
  static constexpr Type kString = 1;
  static constexpr Type kDouble = 2;
  static constexpr Type kNull = 3;
  int64_t GetInt64Value(uint32_t) const { return value; }
  double GetDoubleValue(uint32_t) const { PERFETTO_FATAL("No doubles"); }
  const char* GetStringValue(uint32_t) const { PERFETTO_FATAL("No strings"); }
  Type GetValueType(uint32_t) const { return kInt64; }
  bool IteratorInit(uint32_t) { return false; }
  bool IteratorNext(uint32_t) { return false; }
  int64_t value = 0;
};

void Exec(benchmark::State& state, std::vector<uint32_t> columns, Op op) {
  const Table& t = GetTable();
  FlexVector<Filter::Condition> conditions;
  FlexVector<const dataframe::Column*> scanned = {&t.df.column(kId)};
  std::vector<ParamValue> cast(columns.size());
  Fetcher fetcher;
  fetcher.value = state.range(0);
  for (uint32_t i = 0; i < columns.size(); ++i) {
    conditions.push_back({i + 1, op, i});
    scanned.push_back(&t.df.column(columns[i]));
    if (op.Is<Lt>()) {
      GetParamCaster<Fetcher>(t.df.column_type(columns[i]), Lt{})(
          fetcher, 0, t.pool, &cast[i]);
    }
  }
  Filter filter(std::move(conditions), &t.pool);
  DataframeScan scan(std::move(scanned), t.df.row_count(), ReadDirection::kForwards);
  Context context;
  context.SetParams({cast.data(), cast.data() + cast.size()});
  OperatorState* scan_state = scan.MakeState(context);
  OperatorState* filter_state = filter.MakeState(context);
  RowBatch batch;
  uint32_t rows = 0;
  for (auto _ : state) {
    scan.Rewind(*scan_state);
    rows = 0;
    while (scan.GetData(batch, *scan_state)) {
      filter.Process(batch, *filter_state);
      rows += batch.size();
    }
    benchmark::DoNotOptimize(rows);
  }
  state.counters["kept"] = rows;
  state.SetItemsProcessed(static_cast<int64_t>(state.iterations()) * kRows);
}

void Interpreter(benchmark::State& state,
                 std::vector<uint32_t> columns,
                 Op op) {
  const Table& t = GetTable();
  std::vector<dataframe::FilterSpec> specs;
  for (uint32_t i = 0; i < columns.size(); ++i) {
    specs.push_back({columns[i], i, op, std::nullopt});
  }
  // Counting the rows would otherwise swamp the filter: read only the first.
  auto plan = t.df.PlanQuery(specs, {}, {}, {}, uint64_t{1} << kId);
  PERFETTO_CHECK(plan.ok());
  dataframe::Cursor<Fetcher> cursor;
  t.df.PrepareCursor(*plan, cursor);
  Fetcher fetcher;
  fetcher.value = state.range(0);
  for (auto _ : state) {
    cursor.Execute(fetcher);
    benchmark::DoNotOptimize(cursor.Eof());
  }
  state.SetItemsProcessed(static_cast<int64_t>(state.iterations()) * kRows);
}

void Selectivities(benchmark::internal::Benchmark* b) {
  for (int keep : {10, 100, 500, 900, 990}) {
    b->Arg(keep);
  }
}

#define SIMD_FILTER_BENCHMARK(name, op, ...)                         \
  void BM_SimdExec##name(benchmark::State& state) {                  \
    Exec(state, {__VA_ARGS__}, op);                                  \
  }                                                                  \
  BENCHMARK(BM_SimdExec##name)->Apply(Selectivities);                \
  void BM_SimdInterp##name(benchmark::State& state) {                \
    Interpreter(state, {__VA_ARGS__}, op);                           \
  }                                                                  \
  BENCHMARK(BM_SimdInterp##name)->Apply(Selectivities)

SIMD_FILTER_BENCHMARK(U32, Lt{}, kU32a);
SIMD_FILTER_BENCHMARK(I64, Lt{}, kI64);
SIMD_FILTER_BENCHMARK(F64, Lt{}, kF64);
SIMD_FILTER_BENCHMARK(DenseNull, Lt{}, kDense);
SIMD_FILTER_BENCHMARK(SparseNull, Lt{}, kSparse);
SIMD_FILTER_BENCHMARK(Three, Lt{}, kI64, kU32a, kU32b);
SIMD_FILTER_BENCHMARK(ThreeNullable, Lt{}, kI64, kDense, kSparse);

void BM_SimdExecIsNotNull(benchmark::State& state) {
  Exec(state, {kDense}, IsNotNull{});
}
BENCHMARK(BM_SimdExecIsNotNull)->Arg(0);
void BM_SimdInterpIsNotNull(benchmark::State& state) {
  Interpreter(state, {kDense}, IsNotNull{});
}
BENCHMARK(BM_SimdInterpIsNotNull)->Arg(0);

}  // namespace
}  // namespace perfetto::trace_processor::core::exec
