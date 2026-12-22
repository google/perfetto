// Copyright (C) 2026 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "src/trace_processor/perfetto_sql/engine/perfetto_sql_connection.h"

#include <cstdint>
#include <memory>

#include <benchmark/benchmark.h>

#include "perfetto/base/logging.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/sqlite/sql_source.h"

namespace perfetto::trace_processor {
namespace {

// Pure dispatch overhead through PerfettoSqlConnection::Execute().
// Each iteration pushes one kRoot frame on |execution_stack_| and pops it.
// This is the workload the (removed) Execute() fast path was optimizing.
void BM_Connection_Execute_TrivialSelect(benchmark::State& state) {
  StringPool pool;
  auto conn = PerfettoSqlConnection::CreateConnectionToNewDatabase(
      &pool, /*enable_extra_checks=*/false);
  for (auto _ : state) {
    auto res = conn->Execute(SqlSource::FromExecuteQuery("SELECT 1"));
    PERFETTO_CHECK(res.ok());
  }
}
BENCHMARK(BM_Connection_Execute_TrivialSelect);

// Re-entrant Execute(): the outer body uses a CREATE PERFETTO FUNCTION
// whose body re-enters the engine via the runtime function machinery.
// Exercises |execution_stack_| at depth > 1 — the case where SmallVector
// inline storage is exceeded and a heap allocation kicks in.
void BM_Connection_Execute_NestedFunction(benchmark::State& state) {
  StringPool pool;
  auto conn = PerfettoSqlConnection::CreateConnectionToNewDatabase(
      &pool, /*enable_extra_checks=*/false);
  auto setup = conn->Execute(SqlSource::FromExecuteQuery(
      "CREATE PERFETTO FUNCTION inner_one() RETURNS INT AS SELECT 1"));
  PERFETTO_CHECK(setup.ok());
  for (auto _ : state) {
    auto res = conn->Execute(SqlSource::FromExecuteQuery("SELECT inner_one()"));
    PERFETTO_CHECK(res.ok());
  }
}
BENCHMARK(BM_Connection_Execute_NestedFunction);

// Small statement that goes through the PerfettoSQL-extension path rather
// than the vanilla-SQLite path: catches regressions in the non-fast-path
// code. (CREATE PERFETTO TABLE is a no-op-ish after the first call when
// OR REPLACE is used.)
void BM_Connection_Execute_PerfettoSqlExtension(benchmark::State& state) {
  StringPool pool;
  auto conn = PerfettoSqlConnection::CreateConnectionToNewDatabase(
      &pool, /*enable_extra_checks=*/false);
  for (auto _ : state) {
    auto res = conn->Execute(SqlSource::FromExecuteQuery(
        "CREATE OR REPLACE PERFETTO TABLE t AS SELECT 1 AS x"));
    PERFETTO_CHECK(res.ok());
  }
}
BENCHMARK(BM_Connection_Execute_PerfettoSqlExtension);

// Measures the per-cell SQLite adapter over flat numeric, nullable and string
// columns. The large scan amortizes per-statement table creation and planning.
void BM_Connection_Pipeline_Scan(benchmark::State& state) {
  StringPool pool;
  auto conn = PerfettoSqlConnection::CreateConnectionToNewDatabase(
      &pool, /*enable_extra_checks=*/false);
  auto setup = conn->Execute(SqlSource::FromExecuteQuery(R"(
    PERFETTO PRAGMA pipelines = 1;
    CREATE PERFETTO TABLE scan_values AS
    WITH RECURSIVE numbers(n) AS (
      SELECT 0 UNION ALL SELECT n + 1 FROM numbers WHERE n < 32767
    )
    SELECT n AS id, n - 32768 AS negative, n + 10000000000 AS large,
           n + 0.5 AS real_value, CASE WHEN n % 2 = 0 THEN n END AS nullable,
           'text' AS text_value FROM numbers
  )"));
  PERFETTO_CHECK(setup.ok());
  for (auto _ : state) {
    auto res = conn->Execute(SqlSource::FromExecuteQuery("FROM scan_values"));
    PERFETTO_CHECK(res.ok());
  }
  state.SetItemsProcessed(static_cast<int64_t>(state.iterations()) * 32768 * 6);
}
BENCHMARK(BM_Connection_Pipeline_Scan);

// Joins 1M slices to 64K threads by utid. The args pick the query:
//   0: a pipeline JOIN.
//   1: the same join in plain SQLite, for comparison.
//   2, 3: scanning each side alone, to show the join's own cost.
//   4: a pipeline JOIN where about 1 slice in 10 has no matching thread.
//   5: a pipeline JOIN on tid, whose keys aren't a sequence, so are hashed.
// Each query sums a joined column, so it doesn't pay to return 1M rows.
void BM_Connection_JoinSlicesThreads(benchmark::State& state) {
  StringPool pool;
  auto conn = PerfettoSqlConnection::CreateConnectionToNewDatabase(
      &pool, /*enable_extra_checks=*/false);
  auto setup = conn->Execute(SqlSource::FromExecuteQuery(R"(
    PERFETTO PRAGMA pipelines = 1;
    CREATE PERFETTO TABLE threads AS
    WITH RECURSIVE numbers(n) AS (
      SELECT 0 UNION ALL SELECT n + 1 FROM numbers WHERE n < 65535
    )
    SELECT n AS utid, n * 3 AS tid FROM numbers;
    CREATE PERFETTO TABLE slices AS
    WITH RECURSIVE numbers(n) AS (
      SELECT 0 UNION ALL SELECT n + 1 FROM numbers WHERE n < 1048575
    )
    SELECT n AS id, (n * 7919) % 65536 AS utid FROM numbers;
    CREATE PERFETTO TABLE strays AS
    SELECT id, (id * 7919) % 72817 AS utid FROM slices;
    CREATE PERFETTO TABLE by_tid AS
    SELECT id, ((id * 7919) % 65536) * 3 AS tid FROM slices
  )"));
  PERFETTO_CHECK(setup.ok());
  const char* queries[] = {
      "FROM slices |> JOIN threads USING (utid) |> AGGREGATE SUM(tid) AS total",
      "SELECT SUM(tid) AS total FROM slices JOIN threads USING (utid)",
      "FROM slices |> AGGREGATE SUM(utid) AS total",
      "FROM threads |> AGGREGATE SUM(tid) AS total",
      "FROM strays |> JOIN threads USING (utid) |> AGGREGATE SUM(tid) AS t",
      "FROM by_tid |> JOIN threads USING (tid) |> AGGREGATE SUM(utid) AS t"};
  const char* query = queries[state.range(0)];
  for (auto _ : state) {
    auto res = conn->Execute(SqlSource::FromExecuteQuery(query));
    PERFETTO_CHECK(res.ok());
  }
  state.SetItemsProcessed(static_cast<int64_t>(state.iterations()) * 1048576);
}
BENCHMARK(BM_Connection_JoinSlicesThreads)->DenseRange(0, 5);

}  // namespace
}  // namespace perfetto::trace_processor
