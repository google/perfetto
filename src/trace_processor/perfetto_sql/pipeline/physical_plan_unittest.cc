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

#include "src/trace_processor/perfetto_sql/pipeline/physical_plan.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/ext/base/status_macros.h"
#include "perfetto/ext/base/status_or.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/common/value_fetcher.h"
#include "src/trace_processor/core/dataframe/adhoc_dataframe_builder.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/filter.h"
#include "src/trace_processor/core/exec/pipeline.h"
#include "src/trace_processor/perfetto_sql/parser/perfetto_sql_parser.h"
#include "src/trace_processor/perfetto_sql/pipeline/iterator.h"
#include "src/trace_processor/perfetto_sql/pipeline/logical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/operation_registry.h"
#include "src/trace_processor/perfetto_sql/pipeline/operations/relational.h"
#include "src/trace_processor/perfetto_sql/pipeline/operations/scan.h"
#include "src/trace_processor/perfetto_sql/pipeline/pipeline_sql.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_key.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_passes.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_serialization.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_test_utils.h"
#include "src/trace_processor/perfetto_sql/pipeline/test_catalog.h"
#include "src/trace_processor/sqlite/sql_source.h"
#include "src/trace_processor/sqlite/sqlite_connection.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::pipeline {
namespace {

using core::exec::ColumnView;
using core::exec::ParamValue;
using core::exec::RowCursor;
using core::exec::Variant;
using testing::ElementsAre;
using testing::HasSubstr;
using testing::Pair;

// Reads an integer cell from a flat or variant column.
std::optional<int64_t> IntAt(const RowCursor& cursor, uint32_t column) {
  const ColumnView& view = cursor.batch().column(column);
  if (view.kind().Is<ColumnView::VariantColumn>()) {
    Variant cell = cursor.Value<Variant>(column);
    if (cell.type.Is<core::Null>()) {
      return std::nullopt;
    }
    return cell.AsInt64();
  }
  if (!view.IsValid(cursor.batch_row())) {
    return std::nullopt;
  }
  core::StorageType type = view.type();
  if (type.Is<core::Uint32>()) {
    return cursor.Value<uint32_t>(column);
  }
  if (type.Is<core::Int32>()) {
    return cursor.Value<int32_t>(column);
  }
  return cursor.Value<int64_t>(column);
}

class PhysicalPlanTest : public ::testing::Test {
 protected:
  using Rows = std::vector<std::pair<int64_t, std::optional<int64_t>>>;

  PhysicalPlanTest()
      : connection_(SqliteConnection::CreateConnectionToNewDatabase()),
        catalog_(&pool_, connection_.get()) {}

  void Exec(const std::string& sql) {
    auto statement =
        connection_->PrepareStatement(SqlSource::FromExecuteQuery(sql));
    while (statement.Step()) {
    }
    ASSERT_TRUE(statement.status().ok()) << statement.status().c_message();
  }

  // Four nodes, inserted parent first:
  //   0 (10) -> 1 (20) -> 3 (40)
  //          -> 2 (30)
  void CreateTree() {
    Exec("CREATE TABLE tree(id INTEGER, parent_id INTEGER, self INTEGER)");
    Exec(
        "INSERT INTO tree VALUES (0, NULL, 10), (1, 0, 20), (2, 0, 30), "
        "(3, 1, 40)");
  }

  // Same tree as a dataframe, child first.
  void CreateDataframeTree() {
    catalog_.AddTable(
        "df", {"id", "parent_id", "self"},
        {{3, 1, 40}, {1, 0, 20}, {2, 0, 30}, {0, std::nullopt, 10}});
  }

  base::StatusOr<LogicalPlan> Compile(const std::string& sql) {
    PerfettoSqlParser parser(macros_, catalog_,
                             /*pipelines_allowed=*/true);
    parser.Reset(SqlSource::FromExecuteQuery(sql));
    if (!parser.Next()) {
      return parser.status();
    }
    PERFETTO_CHECK(std::holds_alternative<PerfettoSqlParser::Pipeline>(
        parser.statement()));
    return TestCatalog::ExtractPlan(
        std::get<PerfettoSqlParser::Pipeline>(parser.TakeStatement())
            .statement);
  }

  base::StatusOr<std::unique_ptr<PhysicalPlan>> Plan(const std::string& sql) {
    ASSIGN_OR_RETURN(LogicalPlan plan, Compile(sql));
    return LowerReadingSql(std::move(plan));
  }

  // Lowers `plan` to read each of its SQL sources as a dataframe, built up
  // front as SQLite builds it where the pipeline is written.
  base::StatusOr<std::unique_ptr<PhysicalPlan>> LowerReadingSql(
      LogicalPlan plan) {
    ASSIGN_OR_RETURN(BoundPlan bound, BindReadingSql(std::move(plan)));
    return Lower(&bound, {&pool_});
  }

  // Binds `plan` as LowerReadingSql does, and runs the bound passes.
  base::StatusOr<BoundPlan> BindReadingSql(LogicalPlan plan) {
    ASSIGN_OR_RETURN(auto dataframes, TestCatalog::BuildSqlSources(
                                          connection_.get(), &pool_, plan));
    ASSIGN_OR_RETURN(
        BoundPlan bound,
        ResolveCompiledPlan(MoveSqlSourcesToDataframeArgs(std::move(plan)).plan,
                            catalog_));
    auto args = DataframeArgs(dataframes);
    RETURN_IF_ERROR(BindDataframeArgs(&bound, args, &pool_));
    RETURN_IF_ERROR(RunBoundPasses(&bound, {&pool_}));
    return std::move(bound);
  }

  // The rows the root of `sql`'s plan is expected to output, as
  // "estimated/max", or the error.
  std::string EstimateOf(const std::string& sql) {
    auto compiled = Compile(sql);
    if (!compiled.ok()) {
      return compiled.status().message();
    }
    auto bound = BindReadingSql(std::move(*compiled));
    if (!bound.ok()) {
      return bound.status().message();
    }
    const auto& e = bound->planned[bound->plan.root()].output.estimate;
    if (!e) {
      return "unknown";
    }
    return std::to_string(static_cast<int64_t>(e->estimated())) + "/" +
           std::to_string(static_cast<int64_t>(e->max()));
  }

  base::StatusOr<std::vector<std::vector<std::optional<int64_t>>>> RunAll(
      const std::string& sql) {
    ASSIGN_OR_RETURN(std::unique_ptr<PhysicalPlan> plan, Plan(sql));
    std::vector<std::vector<std::optional<int64_t>>> out;
    RowCursor cursor(plan->source(), plan->pipelines());
    for (bool row = cursor.Open(plan->params()); row; row = cursor.Next()) {
      std::vector<std::optional<int64_t>> values;
      for (const PhysicalPlan::Column& column : plan->columns()) {
        values.push_back(IntAt(cursor, column.index));
      }
      out.push_back(std::move(values));
    }
    RETURN_IF_ERROR(cursor.status());
    std::sort(out.begin(), out.end());
    return out;
  }

  std::vector<std::string> Names(const PhysicalPlan& plan) {
    std::vector<std::string> names;
    for (const PhysicalPlan::Column& column : plan.columns()) {
      names.push_back(column.name);
    }
    return names;
  }

  // Runs `plan` and returns (id, value) pairs sorted by id.
  base::StatusOr<Rows> Run(const PhysicalPlan& plan, const std::string& value) {
    uint32_t id_column = 0;
    uint32_t value_column = 0;
    for (const PhysicalPlan::Column& column : plan.columns()) {
      if (column.name == "id") {
        id_column = column.index;
      } else if (column.name == value) {
        value_column = column.index;
      }
    }
    Rows out;
    RowCursor cursor(plan.source(), plan.pipelines());
    for (bool row = cursor.Open(plan.params()); row; row = cursor.Next()) {
      out.emplace_back(*IntAt(cursor, id_column), IntAt(cursor, value_column));
    }
    if (!cursor.status().ok()) {
      return cursor.status();
    }
    std::sort(out.begin(), out.end());
    return out;
  }

  StringPool pool_;
  std::unique_ptr<SqliteConnection> connection_;
  TestCatalog catalog_;
  base::FlatHashMap<std::string, PerfettoSqlParser::Macro> macros_;
};

TEST_F(PhysicalPlanTest, ConsecutiveFoldsReuseTreeColumns) {
  CreateTree();
  auto plan = Plan(
      "FROM tree |> TREE ACCUMULATE DOWN SUM(self) AS path "
      "|> TREE ACCUMULATE DOWN SUM(path) AS path2 "
      "|> TREE ACCUMULATE UP SUM(path2) AS total");
  ASSERT_TRUE(plan.ok()) << plan.status().message();
  // The tree is numbered once. Both downward folds share one parent-first
  // walk. A new walk is added only when the direction changes. The
  // parent-first walk can output small batches, so they are combined before
  // the child-first walk.
  EXPECT_EQ(PhysicalPlanToString(**plan),
            "main: DataframeScan | TreeNumberNodes(#0, #1) | "
            "TreeParentFirst(#3, #4) | AssertType(#2 to Int64) | "
            "TreeAccumulateDown(#3, #4; SUM(#2)) | "
            "TreeAccumulateDown(#3, #4; SUM(#5)) | CombineBatches | "
            "TreeChildFirst(#3, #4) / Served | "
            "TreeAccumulateUp(#3, #4; SUM(#6))");
  auto rows = Run(**plan, "total");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows, ElementsAre(Pair(0, 210), Pair(1, 150), Pair(2, 50),
                                 Pair(3, 110)));
}

// A requirement adds an operator only if the rows do not already meet it.
TEST_F(PhysicalPlanTest, RowsAlreadyInOrderAreNotSortedAgain) {
  Exec("CREATE TABLE t(ts INTEGER, dur INTEGER, cpu INTEGER)");
  Exec("INSERT INTO t VALUES (5, 10, 1), (0, 10, 0), (7, 1, 1), (2, 1, 0)");
  auto plan = [&](const std::string& sql) -> std::string {
    auto lowered = Plan(sql);
    EXPECT_TRUE(lowered.ok()) << lowered.status().message();
    return lowered.ok() ? PhysicalPlanToString(**lowered) : "";
  };
  // Rows sorted by (cpu, ts) are also sorted by cpu. A sort that nothing
  // depends on yet is dropped when the rows are sorted again.
  EXPECT_EQ(plan("FROM t |> ORDER BY cpu, ts |> ORDER BY cpu"),
            "main: DataframeScan | Sort(#2, #0) / Served");
  EXPECT_EQ(plan("FROM t |> ORDER BY cpu, ts |> ORDER BY ts"),
            "main: DataframeScan | Sort(#0) / Served");
  EXPECT_EQ(plan("FROM t |> ORDER BY cpu |> INTERVAL FLATTEN PER cpu "
                 "AGGREGATE COUNT(*) AS n"),
            "main: DataframeScan | AssertType(#0 to Int64) | "
            "AssertType(#1 to Int64) | GroupedSort(#2; #0) / Served | "
            "IntervalFlatten(#0, #1, keys: #2, groups: #3; COUNT(*))");

  // The scan outputs rows sorted by ts. Grouping is stable, so grouping by
  // cpu is enough to sort by ts within each cpu. No sort is needed.
  Exec("CREATE TABLE by_ts(ts INTEGER, dur INTEGER, cpu INTEGER)");
  Exec("INSERT INTO by_ts VALUES (0, 1, 1), (2, 1, 0), (5, 1, 1)");
  EXPECT_EQ(plan("FROM by_ts |> INTERVAL FLATTEN PER cpu "
                 "AGGREGATE COUNT(*) AS n"),
            "main: DataframeScan | AssertType(#0 to Int64) | "
            "AssertType(#1 to Int64) | GroupedSort(#2) / Served | "
            "IntervalFlatten(#0, #1, keys: #2, groups: #3; COUNT(*))");

  // Groups are output in the order first seen, so if the input is sorted by
  // the key, the groups are too.
  EXPECT_EQ(plan("FROM t |> ORDER BY cpu |> AGGREGATE COUNT(*) AS n GROUP BY "
                 "cpu |> ORDER BY cpu"),
            "main: DataframeScan | Sort(#0) / Served | HashAggregate(keys: #0; "
            "COUNT(*)) / Served");
  EXPECT_EQ(plan("FROM t |> ORDER BY ts |> AGGREGATE COUNT(*) AS n GROUP BY "
                 "cpu |> ORDER BY cpu"),
            "main: DataframeScan | Sort(#0; drops #0) / Served | "
            "HashAggregate(keys: #1; COUNT(*)) / Served | Sort(#0) / Served");
}

// An inner join on a right side key known to be unique keeps the order of the
// rows it keeps. A left join outputs a batch's unmatched rows after its matched
// ones, and a key with several right side rows outputs its rows a round at a
// time, so those rows are sorted again.
TEST_F(PhysicalPlanTest, AnInnerJoinKeepsTheOrderOfItsInput) {
  Exec("CREATE TABLE t(ts INTEGER, dur INTEGER, cpu INTEGER)");
  Exec("INSERT INTO t VALUES (5, 10, 1), (0, 10, 0), (7, 1, 1), (2, 1, 0)");
  Exec("CREATE TABLE u(id INTEGER, name STRING)");
  Exec("INSERT INTO u VALUES (0, 'a'), (1, 'b')");
  auto plan = [&](const std::string& sql) -> std::string {
    auto lowered = Plan(sql);
    EXPECT_TRUE(lowered.ok()) << lowered.status().message();
    return lowered.ok() ? PhysicalPlanToString(**lowered) : "";
  };
  EXPECT_EQ(plan("FROM t |> ORDER BY cpu |> JOIN u ON u.id = cpu "
                 "|> ORDER BY cpu"),
            "side: DataframeScan\n"
            "main: DataframeScan | Sort(#2) / Served | "
            "Join(inner; #2 = build 0)");
  EXPECT_EQ(plan("FROM t |> ORDER BY cpu |> LEFT JOIN u ON u.id = cpu "
                 "|> ORDER BY cpu"),
            "side: DataframeScan\n"
            "main: DataframeScan | Sort(#2) / Served | "
            "Join(left; #2 = build 0) | CombineBatches | Sort(#2) / Served");
  Exec("CREATE TABLE v(k INTEGER, name STRING)");
  Exec("INSERT INTO v VALUES (0, 'a'), (0, 'b')");
  EXPECT_EQ(plan("FROM t |> ORDER BY cpu |> JOIN v ON v.k = cpu "
                 "|> ORDER BY cpu"),
            "side: DataframeScan\n"
            "main: DataframeScan | Sort(#2) / Served | "
            "Join(inner; #2 = build 0) | CombineBatches | Sort(#2) / Served");
}

// Rows a scan keeps sorted by a column are read backwards to sort them the
// other way, with rows which tie in reverse. Only steps taking each row on its
// own may come between, as reading backwards must just reverse their output.
TEST_F(PhysicalPlanTest, ScansBackwardsToSortTheOtherWay) {
  Exec("CREATE TABLE t(ts INTEGER, n INTEGER)");
  Exec("INSERT INTO t VALUES (0, 4), (2, 2), (2, 3), (5, 1)");
  auto plan = [&](const std::string& sql) -> std::string {
    auto lowered = Plan(sql);
    EXPECT_TRUE(lowered.ok()) << lowered.status().message();
    return lowered.ok() ? PhysicalPlanToString(**lowered) : "";
  };
  EXPECT_EQ(plan("FROM t |> ORDER BY ts DESC"),
            "main: DataframeScan(backwards)");
  EXPECT_EQ(plan("FROM t |> WHERE n > 1 |> EXTEND n + 1 AS m |> SELECT ts, m "
                 "|> ORDER BY ts DESC"),
            "main: DataframeScan(backwards) | Filter(#1 > ?0) | "
            "Compute((#1 + 1))");
  EXPECT_EQ(plan("FROM t |> WHERE ts > 0 |> ORDER BY ts DESC"),
            "main: SortedScan(backwards)");
  // A LIMIT keeps the first rows, which reading backwards would change.
  EXPECT_EQ(plan("FROM t |> LIMIT 2 |> ORDER BY ts DESC"),
            "main: DataframeScan | Limit(2) | CombineBatches | Sort(#0 desc) / "
            "Served");
  EXPECT_EQ(plan("FROM t |> ORDER BY ts DESC, n"),
            "main: DataframeScan | Sort(#0 desc, #1) / Served");

  auto lowered = Plan("FROM t |> ORDER BY ts DESC");
  ASSERT_TRUE(lowered.ok()) << lowered.status().message();
  uint32_t n = 0;
  for (const PhysicalPlan::Column& column : (*lowered)->columns()) {
    if (column.name == "n") {
      n = column.index;
    }
  }
  std::vector<int64_t> values;
  RowCursor cursor((*lowered)->source(), (*lowered)->pipelines());
  for (bool row = cursor.Open((*lowered)->params()); row; row = cursor.Next()) {
    values.push_back(*IntAt(cursor, n));
  }
  ASSERT_TRUE(cursor.status().ok()) << cursor.status().message();
  EXPECT_THAT(values, ElementsAre(1, 3, 2, 4));
}
TEST_F(PhysicalPlanTest, UnsupportedWindowFormsAreRefused) {
  Exec("CREATE TABLE t(ts INTEGER, cpu INTEGER)");
  struct Case {
    const char* expr;
    const char* error;
  };
  const Case kCases[] = {
      {"LAG(ts) OVER (ROWS 1 PRECEDING)", "a window frame"},
      {"LAG(ts) OVER (RANGE BETWEEN 1 PRECEDING AND CURRENT ROW)",
       "a window frame"},
      {"LAG(ts) FILTER (WHERE ts > 1) OVER ()", "FILTER is not supported"},
      {"LAG(ts) OVER w", "a named window"},
      {"SUM(ts) OVER (ROWS 1 PRECEDING)", "a window frame"},
      {"SUM(DISTINCT ts) OVER ()", "DISTINCT"},
      {"SUM(ts + 1) OVER ()", "an expression other than"},
      {"SUM(*) OVER ()", "a column name, not *"},
      {"ROW_NUMBER() OVER ()", "window function ROW_NUMBER"},
      {"LAG(ts, cpu) OVER ()", "a value other than a literal"},
      {"LAG(ts, -1) OVER ()", "an offset which is an integer from 0"},
      {"LAG(ts) OVER (ORDER BY ts NULLS LAST)", "NULLS FIRST or LAST"},
      {"LAG(ts) OVER (PARTITION BY cpu + 1)", "an expression other than"},
      {"LAG() OVER ()", "LAG to have 1 to 3 arguments"},
  };
  for (const Case& c : kCases) {
    // Some are only refused once the plan is bound.
    EXPECT_THAT(EstimateOf(std::string("FROM t |> EXTEND ") + c.expr + " AS x"),
                HasSubstr(c.error))
        << c.expr;
  }
  auto set = Compile("FROM t |> SET ts = LAG(ts) OVER ()");
  EXPECT_THAT(set.status().message(),
              HasSubstr("a window function outside SELECT and EXTEND"));
}

TEST_F(PhysicalPlanTest, WindowsSortOnlyRowsNotInOrder) {
  Exec("CREATE TABLE t(ts INTEGER, cpu INTEGER)");
  Exec("INSERT INTO t VALUES (5, 1), (0, 0), (7, 1), (2, 0)");
  auto plan = [&](const std::string& sql) -> std::string {
    auto lowered = Plan(sql);
    EXPECT_TRUE(lowered.ok()) << lowered.status().message();
    return lowered.ok() ? PhysicalPlanToString(**lowered) : "";
  };
  // A second window over the same rows reuses the first's groups.
  EXPECT_EQ(plan("FROM t |> EXTEND LAG(ts) OVER (PARTITION BY cpu ORDER BY "
                 "ts) AS a, LEAD(ts, 2, 0) OVER (PARTITION BY cpu ORDER BY "
                 "ts) AS b"),
            "main: DataframeScan | GroupedSort(#1; #0) / Served | "
            "Window(LAG(#0, 1); groups: #2) | Compute(#0) | Compute(0) | "
            "Window(LEAD(#4, 2, #5); groups: #2; drops #2) | "
            "Compute(#3, #6)");
  // Rows already in order are only numbered.
  EXPECT_EQ(plan("FROM t |> ORDER BY cpu, ts |> EXTEND ts - LAG(ts) OVER "
                 "(PARTITION BY cpu ORDER BY ts) AS d"),
            "main: DataframeScan | Sort(#1, #0) / Served | GroupedSort(#1) / "
            "Served | Window(LAG(#0, 1); groups: #2; drops #2) | "
            "Compute((#0 - #3))");
  EXPECT_EQ(plan("FROM t |> EXTEND SUM(ts) OVER (PARTITION BY cpu ORDER BY "
                 "ts) AS total"),
            "main: DataframeScan | GroupedSort(#1; #0) / Served | "
            "AssertType(#0 to Int64) | Window(SUM(#0); order: #0; groups: #2; "
            "drops #2) | Compute(#3)");
}

// INTERVALS FROM EVENTS sorts its input into lanes only if needed, and keeps
// them, with their numbers, for a later interval stage.
TEST_F(PhysicalPlanTest, IntervalsFromEventsKeepTheirLanes) {
  Exec("CREATE TABLE t(ts INTEGER, cpu INTEGER, end_ts INTEGER)");
  Exec("INSERT INTO t VALUES (5, 1, 9), (0, 0, 9), (7, 1, 9), (2, 0, 9)");
  auto plan = [&](const std::string& sql) -> std::string {
    auto lowered = Plan(sql);
    EXPECT_TRUE(lowered.ok()) << lowered.status().message();
    return lowered.ok() ? PhysicalPlanToString(**lowered) : "";
  };
  EXPECT_EQ(plan("FROM t |> INTERVALS FROM EVENTS PER cpu KEEPING LAST OPEN"),
            "main: DataframeScan | AssertType(#0 to Int64) | "
            "GroupedSort(#1; #0) / Served | "
            "IntervalsFromEvents(#0, groups: #3; close: open)");
  // Rows already in order are only numbered.
  EXPECT_EQ(plan("FROM t |> ORDER BY cpu, ts |> INTERVALS FROM EVENTS PER cpu "
                 "CLOSING LAST AT (9)"),
            "main: DataframeScan | Sort(#1, #0) / Served | Compute(9) | "
            "AssertType(#0 to Int64) | GroupedSort(#1) / Served | "
            "IntervalsFromEvents(#0, groups: #4; close: #3)");
  EXPECT_EQ(plan("FROM t |> INTERVALS FROM EVENTS PER cpu CLOSING LAST AT (9) "
                 "|> INTERVAL FLATTEN PER cpu AGGREGATE COUNT(*) AS n"),
            "main: DataframeScan | Compute(9) | AssertType(#0 to Int64) | "
            "GroupedSort(#1; #0) / Served | "
            "IntervalsFromEvents(#0, groups: #3; close: #2) | "
            "IntervalFlatten(#0, #4, keys: #1, groups: #3; COUNT(*))");
  // Without its dur read, it changes nothing.
  EXPECT_EQ(plan("FROM t |> INTERVALS FROM EVENTS KEEPING LAST OPEN "
                 "|> SELECT ts"),
            "main: DataframeScan");
}

// Small batches are combined only after a step that may output them, and only
// before an operator that works best on full batches.
TEST_F(PhysicalPlanTest, OnlySmallBatchesAreCombined) {
  Exec("CREATE TABLE t(ts INTEGER, dur INTEGER, n INTEGER)");
  Exec("INSERT INTO t VALUES (5, 10, 2), (0, 10, 1)");
  auto plan = [&](const std::string& sql) -> std::string {
    auto lowered = Plan(sql);
    EXPECT_TRUE(lowered.ok()) << lowered.status().message();
    return lowered.ok() ? PhysicalPlanToString(**lowered) : "";
  };
  EXPECT_EQ(plan("FROM t |> ORDER BY n"),
            "main: DataframeScan | Sort(#2) / Served");
  EXPECT_EQ(plan("FROM t |> INTERVAL FLATTEN AGGREGATE COUNT(*) AS c "
                 "|> ORDER BY c"),
            "main: DataframeScan | AssertType(#0 to Int64) | "
            "AssertType(#1 to Int64) | Sort(#0) / Served | "
            "IntervalFlatten(#0, #1; COUNT(*)) | CombineBatches | "
            "Sort(#2; drops #3) / Served");
}

// A step which holds rows holds only the columns read after it: the others
// read back as nulls.
TEST_F(PhysicalPlanTest, ReordersHoldOnlyColumnsReadAfterThem) {
  Exec("CREATE TABLE t(id INTEGER, ts INTEGER, n INTEGER)");
  Exec("INSERT INTO t VALUES (1, 50, 2), (2, 60, 1), (3, 70, 3)");
  auto plan = Plan("FROM t |> ORDER BY n |> SELECT id, ts");
  ASSERT_TRUE(plan.ok()) << plan.status().message();
  EXPECT_EQ(PhysicalPlanToString(**plan),
            "main: DataframeScan | Sort(#2; drops #2) / Served");
  auto rows = Run(**plan, "ts");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows, ElementsAre(Pair(1, 50), Pair(2, 60), Pair(3, 70)));
}

// A LIMIT ... PER keeps rows from every group, so the sort before it must
// output them all.
TEST_F(PhysicalPlanTest, ALimitPerKeepsTheFirstRowsOfEachGroupOfASort) {
  Exec("CREATE TABLE t(id INTEGER, g INTEGER, n INTEGER)");
  Exec(
      "INSERT INTO t VALUES (1, 1, 5), (2, 2, 3), (3, 1, 4), (4, 2, 1), "
      "(5, 1, 2)");
  auto plan = Plan("FROM t |> ORDER BY n |> LIMIT 1 OFFSET 1 PER g");
  ASSERT_TRUE(plan.ok()) << plan.status().message();
  EXPECT_EQ(PhysicalPlanToString(**plan),
            "main: DataframeScan | Sort(#2) / Served | "
            "LimitPer(1 offset 1; #1)");
  auto rows = Run(**plan, "n");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows, ElementsAre(Pair(2, 3), Pair(3, 4)));
}

// A LIMIT straight after a sort makes the sort output only the rows the LIMIT
// reads, so with no offset the LIMIT needs no operator of its own. Steps
// keeping every row may come between; a WHERE left between may not, as rows it
// drops would have to be replaced.
TEST_F(PhysicalPlanTest, ALimitKeepsOnlyTheRowsItReadsFromASort) {
  Exec("CREATE TABLE t(id INTEGER, n INTEGER)");
  Exec("INSERT INTO t VALUES (1, 5), (2, 3), (3, 4), (4, 1), (5, 2)");
  auto plan = [&](const std::string& sql) -> std::string {
    auto lowered = Plan(sql);
    EXPECT_TRUE(lowered.ok()) << lowered.status().message();
    return lowered.ok() ? PhysicalPlanToString(**lowered) : "";
  };
  EXPECT_EQ(plan("FROM t |> ORDER BY n |> LIMIT 2 OFFSET 1"),
            "main: DataframeScan | TopK(#1; 3) / Served | Limit(2 offset 1)");
  EXPECT_EQ(plan("FROM t |> ORDER BY n |> LIMIT 2"),
            "main: DataframeScan | TopK(#1; 2) / Served");
  EXPECT_EQ(plan("FROM t |> ORDER BY n |> EXTEND n + 1 AS m |> LIMIT 2"),
            "main: DataframeScan | TopK(#1; 2) / Served | Compute((#1 + 1))");
  EXPECT_EQ(plan("FROM t |> ORDER BY n |> EXTEND id + 0 AS j |> WHERE j > 1 "
                 "|> LIMIT 2"),
            "main: DataframeScan | Sort(#1) / Served | Compute((#0 + 0)) | "
            "Filter(#2 > ?0) | Limit(2)");
  // A WHERE below the sort leaves it free to keep only the rows read.
  EXPECT_EQ(plan("FROM t |> ORDER BY n |> WHERE id > 1 |> LIMIT 2"),
            "main: SortedScan | TopK(#1; 2) / Served");
  // Counts past what a batch or a sort holds are kept whole, so this one
  // keeps every row of the table and is dropped.
  EXPECT_EQ(plan("FROM t |> ORDER BY n |> LIMIT 5000000000"),
            "main: DataframeScan | Sort(#1) / Served");
  EXPECT_EQ(plan("FROM t |> LIMIT 2 OFFSET 5000000000"),
            "main: DataframeScan | Limit(2 offset 5000000000)");

  auto lowered = Plan("FROM t |> ORDER BY n |> LIMIT 2 OFFSET 1");
  ASSERT_TRUE(lowered.ok()) << lowered.status().message();
  auto rows = Run(**lowered, "n");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows, ElementsAre(Pair(2, 3), Pair(5, 2)));

  lowered = Plan("FROM t |> ORDER BY n |> LIMIT 2");
  ASSERT_TRUE(lowered.ok()) << lowered.status().message();
  rows = Run(**lowered, "n");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows, ElementsAre(Pair(4, 1), Pair(5, 2)));
}

// A sort drops a key nothing after it reads, as it lays the key out when rows
// arrive. A TopK holds it: pruning appends the rows it keeps again.
TEST_F(PhysicalPlanTest, ATopKHoldsItsKeys) {
  Exec("CREATE TABLE t(id INTEGER, n INTEGER)");
  Exec("INSERT INTO t VALUES (1, 5), (2, 3), (3, 4), (4, 1), (5, 2)");
  auto plan = [&](const std::string& sql) -> std::string {
    auto lowered = Plan(sql);
    EXPECT_TRUE(lowered.ok()) << lowered.status().message();
    return lowered.ok() ? PhysicalPlanToString(**lowered) : "";
  };
  EXPECT_EQ(plan("FROM t |> ORDER BY n |> SELECT id"),
            "main: DataframeScan | Sort(#1; drops #1) / Served");
  EXPECT_EQ(plan("FROM t |> ORDER BY n |> SELECT id |> LIMIT 2"),
            "main: DataframeScan | TopK(#1; 2) / Served");
}

// DISTINCT compares only the columns of the row at that stage: `id`, dropped
// before it, does not make rows differ.
TEST_F(PhysicalPlanTest, DistinctComparesTheRowAtItsStage) {
  Exec("CREATE TABLE t(id INTEGER, cpu INTEGER)");
  Exec("INSERT INTO t VALUES (0, 1), (1, 2), (2, 1), (3, 3), (4, 2)");
  auto plan = Plan("FROM t |> SELECT cpu |> DISTINCT");
  ASSERT_TRUE(plan.ok()) << plan.status().message();

  uint32_t cpu_column = (*plan)->columns()[0].index;
  std::vector<int64_t> values;
  RowCursor cursor((*plan)->source(), (*plan)->pipelines());
  for (bool row = cursor.Open(); row; row = cursor.Next()) {
    values.push_back(*IntAt(cursor, cpu_column));
  }
  ASSERT_TRUE(cursor.status().ok()) << cursor.status().message();
  EXPECT_THAT(values, ElementsAre(1, 2, 3));
}

// WHERE keeps the rows matching every comparison. A literal is compared as
// SQL compares it with the column, whatever their types: an integer column
// with a fraction and a double column with an integer. The columns keep their
// types. Each comparison drops at least one row.
TEST_F(PhysicalPlanTest, WhereKeepsRowsMatchingEveryComparison) {
  Exec("CREATE TABLE t(cpu INTEGER, value REAL)");
  Exec("INSERT INTO t VALUES (1, 3.5), (5, 2.5), (3, 1.5), (9, 3.5), (7, 2.5)");
  auto plan = Plan(
      "FROM t |> WHERE cpu > 2.5 AND cpu < 9 AND value >= 2 |> SELECT cpu");
  ASSERT_TRUE(plan.ok()) << plan.status().message();

  uint32_t cpu_column = (*plan)->columns()[0].index;
  std::vector<int64_t> values;
  RowCursor cursor((*plan)->source(), (*plan)->pipelines());
  for (bool row = cursor.Open((*plan)->params()); row; row = cursor.Next()) {
    values.push_back(*IntAt(cursor, cpu_column));
  }
  ASSERT_TRUE(cursor.status().ok()) << cursor.status().message();
  EXPECT_THAT(values, ElementsAre(5, 7));
}

// WHERE also compares strings, matches GLOB and REGEXP patterns, keeps the
// rows whose value an IN list holds and tests for nulls.
TEST_F(PhysicalPlanTest, WhereComparesStringsListsAndNulls) {
  Exec("CREATE TABLE t(id INTEGER, name TEXT, v INTEGER)");
  Exec(
      "INSERT INTO t VALUES (1, 'foo', 10), (2, 'bar', NULL), (3, NULL, 30), "
      "(4, 'it''s', 40), (5, 'food', 50)");
  auto ids = [this](const std::string& condition) {
    auto plan = Plan("FROM t |> WHERE " + condition + " |> SELECT id");
    PERFETTO_CHECK(plan.ok());
    uint32_t id_column = (*plan)->columns()[0].index;
    std::vector<int64_t> out;
    RowCursor cursor((*plan)->source(), (*plan)->pipelines());
    for (bool row = cursor.Open((*plan)->params()); row; row = cursor.Next()) {
      out.push_back(*IntAt(cursor, id_column));
    }
    PERFETTO_CHECK(cursor.status().ok());
    return out;
  };
  EXPECT_THAT(ids("name = 'foo'"), ElementsAre(1));
  EXPECT_THAT(ids("name == 'it''s'"), ElementsAre(4));
  EXPECT_THAT(ids("name <> 'foo'"), ElementsAre(2, 4, 5));
  EXPECT_THAT(ids("name = 'absent'"), ElementsAre());
  EXPECT_THAT(ids("name != 'absent'"), ElementsAre(1, 2, 4, 5));
  EXPECT_THAT(ids("name < 'foo'"), ElementsAre(2));
  EXPECT_THAT(ids("name GLOB 'fo*'"), ElementsAre(1, 5));
  EXPECT_THAT(ids("name REGEXP 'o+d$'"), ElementsAre(5));
  EXPECT_THAT(ids("name REGEXP 'ba|it'"), ElementsAre(2, 4));
  EXPECT_THAT(ids("name IN ('bar', 'food', 'absent')"), ElementsAre(2, 5));
  EXPECT_THAT(ids("v IN (10, 40.0, 99)"), ElementsAre(1, 4));
  EXPECT_THAT(ids("name IS NULL"), ElementsAre(3));
  EXPECT_THAT(ids("v IS NOT NULL AND v NOTNULL"), ElementsAre(1, 3, 4, 5));
  EXPECT_THAT(ids("v BETWEEN 20 AND 45"), ElementsAre(3, 4));
}

// A REGEXP pattern which does not compile is an error, as it is in SQL.
TEST_F(PhysicalPlanTest, WhereRefusesARegexpWhichDoesNotCompile) {
  Exec("CREATE TABLE t(id INTEGER, name TEXT)");
  Exec("INSERT INTO t VALUES (1, 'foo')");
  auto plan = Plan("FROM t |> WHERE name REGEXP '('");
  ASSERT_FALSE(plan.ok());
  EXPECT_THAT(plan.status().message(),
              HasSubstr("a regular expression which compiles"));
}

// A string is never a number, so comparing the two is refused.
TEST_F(PhysicalPlanTest, WhereRefusesStringsMeetingNumbers) {
  Exec("CREATE TABLE t(id INTEGER, name TEXT, v INTEGER)");
  Exec("INSERT INTO t VALUES (1, 'foo', 10)");
  auto plan = Plan("FROM t |> WHERE name > 5");
  ASSERT_FALSE(plan.ok());
  EXPECT_THAT(plan.status().message(),
              HasSubstr("a string to compare with a string column"));
  plan = Plan("FROM t |> WHERE v = 'foo'");
  ASSERT_FALSE(plan.ok());
  EXPECT_THAT(plan.status().message(),
              HasSubstr("a number to compare with a numeric column"));
}

// WHERE on a table's sorted columns searches them instead of testing each row;
// whatever else it tests is left to a Filter.
TEST_F(PhysicalPlanTest, WhereSearchesSortedColumns) {
  catalog_.AddTable("ix", {"id", "k", "v"},
                    {{0, 7, 1}, {1, 5, 9}, {2, 7, 9}, {3, 5, 4}, {4, 7, 9}});
  auto plan = Plan("FROM ix |> WHERE id >= 1 AND id < 4 AND v = 9");
  ASSERT_TRUE(plan.ok()) << plan.status().message();
  EXPECT_EQ(PhysicalPlanToString(**plan), "main: SortedScan | Filter(#2 = ?2)");
  auto rows = Run(**plan, "v");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows, ElementsAre(Pair(1, 9), Pair(2, 9)));
}

// With no sorted column to search, an index finds equalities on its columns.
TEST_F(PhysicalPlanTest, WhereLooksUpAnIndex) {
  catalog_.AddTable("ix", {"id", "k", "v"},
                    {{0, 7, 1}, {1, 5, 9}, {2, 7, 9}, {3, 5, 4}, {4, 7, 9}});
  catalog_.AddIndex("ix", {1});
  auto plan = Plan("FROM ix |> WHERE k = 7 AND v > 1 |> SELECT id, v");
  ASSERT_TRUE(plan.ok()) << plan.status().message();
  EXPECT_EQ(PhysicalPlanToString(**plan), "main: IndexScan | Filter(#2 > ?1)");
  auto rows = Run(**plan, "v");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows, ElementsAre(Pair(2, 9), Pair(4, 9)));
}

// An index can be searched on its leading columns alone, whether or not the
// scan reads the others.
TEST_F(PhysicalPlanTest, WhereLooksUpAnIndexWithUnreadColumns) {
  catalog_.AddTable("ix", {"id", "k", "v"},
                    {{0, 7, 1}, {1, 5, 9}, {2, 7, 9}, {3, 5, 4}, {4, 7, 9}});
  catalog_.AddIndex("ix", {1, 2});
  auto plan = Plan("FROM ix |> WHERE k = 7 |> SELECT id, id AS w");
  ASSERT_TRUE(plan.ok()) << plan.status().message();
  EXPECT_EQ(PhysicalPlanToString(**plan), "main: IndexScan");
  auto rows = Run(**plan, "w");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows, ElementsAre(Pair(0, 0), Pair(2, 2), Pair(4, 4)));
}

// A condition the scan cannot answer does not stop it answering the others.
TEST_F(PhysicalPlanTest, WhereSearchesAroundAConditionItCannotAnswer) {
  catalog_.AddTable("ix", {"id", "k", "v"},
                    {{0, 7, 1},
                     {1, 5, 9},
                     {2, 7, 9},
                     {3, 5, 4},
                     {4, 7, 9},
                     {5, 7, std::nullopt}});
  catalog_.AddIndex("ix", {1});
  auto plan = Plan("FROM ix |> WHERE v IS NOT NULL AND k = 7 |> SELECT id, v");
  ASSERT_TRUE(plan.ok()) << plan.status().message();
  EXPECT_EQ(PhysicalPlanToString(**plan),
            "main: IndexScan | Filter(#2 IS NOT NULL)");
  auto rows = Run(**plan, "v");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows, ElementsAre(Pair(0, 1), Pair(2, 9), Pair(4, 9)));
}

// A sorted column's range cuts the rows an index finds, whether the index's
// key is covered or not.
TEST_F(PhysicalPlanTest, WhereCutsAnIndexToASortedRange) {
  for (const char* table : {"whole", "part"}) {
    catalog_.AddTable(table, {"id", "k", "v"},
                      {{0, 7, 1}, {1, 5, 9}, {2, 7, 9}, {3, 5, 4}, {4, 7, 9}});
  }
  catalog_.AddIndex("whole", {1});
  catalog_.AddIndex("part", {1, 2});
  for (const char* table : {"whole", "part"}) {
    auto plan = Plan(std::string("FROM ") + table +
                     " |> WHERE id >= 2 AND k = 7 |> SELECT id, v");
    ASSERT_TRUE(plan.ok()) << plan.status().message();
    EXPECT_EQ(PhysicalPlanToString(**plan), "main: IndexScan");
    auto rows = Run(**plan, "v");
    ASSERT_TRUE(rows.ok()) << rows.status().message();
    EXPECT_THAT(*rows, ElementsAre(Pair(2, 9), Pair(4, 9))) << table;
  }
}

// An equality on a sorted column with no duplicates leaves at most one row, so
// no index is searched for the rest.
TEST_F(PhysicalPlanTest, WhereSearchesAUniqueSortedColumnOverAnIndex) {
  catalog_.AddTable("ix", {"id", "k", "v"},
                    {{0, 7, 1}, {1, 5, 9}, {2, 7, 9}, {3, 5, 4}, {4, 7, 9}});
  catalog_.AddIndex("ix", {1});
  for (int64_t id : {1, 2}) {
    auto plan = Plan("FROM ix |> WHERE id = " + std::to_string(id) +
                     " AND k = 7 |> SELECT id, v");
    ASSERT_TRUE(plan.ok()) << plan.status().message();
    EXPECT_EQ(PhysicalPlanToString(**plan),
              "main: SortedScan | Filter(#1 = ?1)");
    auto rows = Run(**plan, "v");
    ASSERT_TRUE(rows.ok()) << rows.status().message();
    if (id == 2) {
      EXPECT_THAT(*rows, ElementsAre(Pair(2, 9)));
    } else {
      EXPECT_THAT(*rows, ElementsAre());
    }
  }
}

// An equality on a column with no duplicates leaves at most one row, which a
// LIMIT of one or more keeps and which is in every order.
TEST_F(PhysicalPlanTest, StepsWhichKeepEveryRowAreDropped) {
  catalog_.AddTable("ix", {"id", "v"}, {{0, 1}, {1, 9}, {2, 4}});
  auto plan = [&](const std::string& sql) -> std::string {
    auto lowered = Plan(sql);
    EXPECT_TRUE(lowered.ok()) << lowered.status().message();
    return lowered.ok() ? PhysicalPlanToString(**lowered) : "";
  };
  EXPECT_EQ(plan("FROM ix |> WHERE id = 1 |> LIMIT 1"), "main: SortedScan");
  EXPECT_EQ(plan("FROM ix |> WHERE id = 1 |> ORDER BY v DESC |> LIMIT 3"),
            "main: SortedScan");
  EXPECT_EQ(plan("FROM ix |> WHERE id = 1 |> LIMIT 1 OFFSET 1"),
            "main: SortedScan | Limit(1 offset 1)");
  EXPECT_EQ(plan("FROM ix |> WHERE id > 0 |> LIMIT 1"),
            "main: SortedScan | Limit(1)");

  // A filter left after the scan narrows the rows as a search would.
  catalog_.AddTable("u", {"id", "v", "d"}, {{0, 5, 1}, {1, 3, 2}, {2, 9, 1}});
  EXPECT_EQ(plan("FROM u |> WHERE v = 3 |> LIMIT 1"),
            "main: DataframeScan | Filter(#1 = ?0)");
  EXPECT_EQ(plan("FROM u |> WHERE d = 1 |> LIMIT 1"),
            "main: DataframeScan | Filter(#2 = ?0) | Limit(1)");

  auto lowered = Plan("FROM ix |> WHERE id = 1 |> LIMIT 1 |> SELECT id, v");
  ASSERT_TRUE(lowered.ok()) << lowered.status().message();
  auto rows = Run(**lowered, "v");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows, ElementsAre(Pair(1, 9)));
}

// IS NOT NULL on a column with no nulls keeps every row, so is not tested.
TEST_F(PhysicalPlanTest, ConditionsWhichKeepEveryRowAreDropped) {
  catalog_.AddTable("ix", {"id", "k", "v"},
                    {{0, 7, 1}, {1, 5, std::nullopt}, {2, 7, 9}, {3, 5, 4}});
  auto plan = [&](const std::string& sql) -> std::string {
    auto lowered = Plan(sql);
    EXPECT_TRUE(lowered.ok()) << lowered.status().message();
    return lowered.ok() ? PhysicalPlanToString(**lowered) : "";
  };
  EXPECT_EQ(plan("FROM ix |> WHERE k IS NOT NULL |> SELECT id, k"),
            "main: DataframeScan");
  EXPECT_EQ(plan("FROM ix |> WHERE k IS NOT NULL AND id >= 2 |> SELECT id, k"),
            "main: SortedScan");
  EXPECT_EQ(plan("FROM ix |> WHERE k IS NOT NULL AND v IS NOT NULL |> "
                 "SELECT id, k"),
            "main: DataframeScan | Filter(#2 IS NOT NULL)");

  auto lowered = Plan(
      "FROM ix |> WHERE k IS NOT NULL AND v IS NOT NULL AND id >= 1 |> "
      "SELECT id, v");
  ASSERT_TRUE(lowered.ok()) << lowered.status().message();
  auto rows = Run(**lowered, "v");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows, ElementsAre(Pair(2, 9), Pair(3, 4)));
}

// A column of only nulls needs no check, however many types it is made to hold.
TEST_F(PhysicalPlanTest, AllNullColumnConvertedTwiceStaysNull) {
  Exec("CREATE TABLE a(ts INTEGER, dur INTEGER, k)");
  Exec("INSERT INTO a VALUES (0, 10, NULL)");
  Exec("CREATE TABLE b(ts INTEGER, dur INTEGER, k REAL)");
  Exec("INSERT INTO b VALUES (5, 10, 1.5)");
  auto plan = Plan(
      "INTERVAL INTERSECTION OF ((FROM a |> WHERE k = 1) AS p, b AS q) PER k "
      "|> SELECT ts, dur");
  ASSERT_TRUE(plan.ok()) << plan.status().message();
  EXPECT_THAT(PhysicalPlanToString(**plan),
              HasSubstr("NullColumn(#2 as Int64) | Filter(#2 = ?0) | "
                        "NullColumn(#2 as Double)"));
}

// A condition no row can match leaves nothing to read.
TEST_F(PhysicalPlanTest, WhereNoRowCanMatchReadsNothing) {
  catalog_.AddTable("ix", {"id", "k", "v"}, {{0, 7, 1}, {1, 5, 9}});
  auto plan = Plan("FROM ix |> WHERE v > 0 AND k = 2.5 |> SELECT id, v");
  ASSERT_TRUE(plan.ok()) << plan.status().message();
  EXPECT_EQ(PhysicalPlanToString(**plan), "main: EmptySource");
  auto rows = Run(**plan, "v");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows, ElementsAre());
}

struct Args : core::ValueFetcher {
  using Type = int;
  static constexpr Type kInt64 = 0;
  static constexpr Type kDouble = 1;
  static constexpr Type kString = 2;
  static constexpr Type kNull = 3;
  int64_t GetInt64Value(uint32_t i) const { return values[i]; }
  double GetDoubleValue(uint32_t) const { PERFETTO_FATAL("Not a double"); }
  const char* GetStringValue(uint32_t) const { PERFETTO_FATAL("Not a string"); }
  Type GetValueType(uint32_t) const { return kInt64; }
  bool IteratorInit(uint32_t) { PERFETTO_FATAL("Not a list"); }
  bool IteratorNext(uint32_t) { PERFETTO_FATAL("Not a list"); }
  std::vector<int64_t> values;
};

// One plan runs with each set of bound values, alongside a literal.
TEST_F(PhysicalPlanTest, WhereComparesWithParametersEachRunBinds) {
  catalog_.AddTable("ix", {"id", "k", "v"},
                    {{0, 7, 1}, {1, 5, 9}, {2, 7, 9}, {3, 5, 4}, {4, 7, 9}});
  catalog_.AddIndex("ix", {1});
  const dataframe::Dataframe& df = *catalog_.FindDataframe("ix");
  LogicalPlan plan;
  PlanNodeId scan = Scan::AddToPlan(&plan, df, "ix", {0, 1, 2});
  std::vector<NamedColumn> columns = plan.nodes()[scan].Cast<Scan>().columns();
  Where::AddToPlan(
      &plan, {MakePredicate(columns[1].id, core::Eq{}, {Literal::Bound(0)}),
              MakePredicate(columns[2].id, core::Gt{}, {Literal::Bound(1)}),
              MakePredicate(columns[0].id, core::Ne{}, {Literal::Int64(4)})});
  plan.output() = columns;
  BoundPlan bound(std::move(plan));
  Scan::Bind(&bound, scan, df);
  ASSERT_TRUE(RunBoundPasses(&bound, {&pool_}).ok());
  std::unique_ptr<PhysicalPlan> physical = Lower(&bound, {&pool_});
  ASSERT_TRUE(bound.status.ok()) << bound.status.message();
  EXPECT_EQ(PhysicalPlanToString(*physical),
            "main: IndexScan | Filter(#2 > ?1, #0 != ?2)");

  RowCursor cursor(physical->source(), physical->pipelines());
  ParamBindings<Args> params(*physical);
  auto ids = [&](int64_t k, int64_t v) {
    Args args;
    args.values = {k, v};
    std::vector<int64_t> out;
    for (bool row = cursor.Open(params.BindSpan(args)); row;
         row = cursor.Next()) {
      out.push_back(*IntAt(cursor, physical->columns()[0].index));
    }
    return out;
  };
  EXPECT_THAT(ids(7, 1), ElementsAre(2));
  EXPECT_THAT(ids(5, 4), ElementsAre(1));
  EXPECT_THAT(ids(6, 0), ElementsAre());
}

// Each conjunct of a WHERE stays its own test: `k = 7` is answered by searching
// the scan's index, `d > 5` is tested by a kernel, and the OR, which is
// neither, is computed for the rows left.
TEST_F(PhysicalPlanTest, WhereSearchesThenTestsItsConjuncts) {
  catalog_.AddTable("ix", {"id", "k", "v", "d"},
                    {{0, 7, 1, 9},
                     {1, 5, 9, 9},
                     {2, 7, 9, 9},
                     {3, 5, 4, 9},
                     {4, 7, 9, 9},
                     {5, 7, 1, 0}});
  catalog_.AddIndex("ix", {1});
  const dataframe::Dataframe& df = *catalog_.FindDataframe("ix");
  LogicalPlan plan;
  PlanNodeId scan = Scan::AddToPlan(&plan, df, "ix", {0, 1, 2, 3});
  std::vector<NamedColumn> columns = plan.nodes()[scan].Cast<Scan>().columns();
  using ExprOp = core::exec::ExprStep::Op;
  auto node = [](ExprOp op, uint32_t a, uint32_t b) {
    core::exec::ExprStep step;
    step.op = op;
    step.a = a;
    step.b = b;
    return step;
  };
  // `v = 1 OR id = 4`.
  Expr either;
  either.nodes = {node(ExprOp::kColumn, columns[2].id, 0),
                  node(ExprOp::kConstant, 0, 0),
                  node(ExprOp::kEq, 0, 1),
                  node(ExprOp::kColumn, columns[0].id, 0),
                  node(ExprOp::kConstant, 1, 0),
                  node(ExprOp::kEq, 3, 4),
                  node(ExprOp::kOr, 2, 5)};
  either.literals = {Literal::Int64(1), Literal::Int64(4)};
  Where::AddToPlan(
      &plan, {MakePredicate(columns[1].id, core::Eq{}, {Literal::Int64(7)}),
              std::move(either),
              MakePredicate(columns[3].id, core::Gt{}, {Literal::Int64(5)})});
  plan.output() = columns;
  BoundPlan bound(std::move(plan));
  Scan::Bind(&bound, scan, df);
  ASSERT_TRUE(RunBoundPasses(&bound, {&pool_}).ok());
  std::unique_ptr<PhysicalPlan> physical = Lower(&bound, {&pool_});
  ASSERT_TRUE(bound.status.ok()) << bound.status.message();
  EXPECT_EQ(PhysicalPlanToString(*physical),
            "main: IndexScan | Filter(#3 > ?1, ((#2 = 1) OR (#0 = 4)))");

  RowCursor cursor(physical->source(), physical->pipelines());
  ParamBindings<Args> params(*physical);
  std::vector<int64_t> ids;
  Args args;
  for (bool row = cursor.Open(params.BindSpan(args)); row;
       row = cursor.Next()) {
    ids.push_back(*IntAt(cursor, physical->columns()[0].index));
  }
  EXPECT_THAT(ids, ElementsAre(0, 4));
}

// GLOB matches only strings, so a bound pattern still has its column read as
// strings. A bound comparison has no value yet to give a type.
TEST_F(PhysicalPlanTest, WhereReadsStringsForABoundGlob) {
  catalog_.AddTable("g", {"id", "k"}, {{0, 1}});
  const dataframe::Dataframe& df = *catalog_.FindDataframe("g");
  LogicalPlan plan;
  PlanNodeId scan = Scan::AddToPlan(&plan, df, "g", {0, 1});
  std::vector<NamedColumn> columns = plan.nodes()[scan].Cast<Scan>().columns();
  Where::AddToPlan(
      &plan, {MakePredicate(columns[1].id, core::Glob{}, {Literal::Bound(0)}),
              MakePredicate(columns[0].id, core::Gt{}, {Literal::Bound(1)})});

  InputNeeds needs = plan.nodes()[plan.root()].operation().Needs(0);
  ASSERT_EQ(needs.types_first.size(), 1u);
  EXPECT_EQ(needs.types_first[0].column, columns[1].id);
  EXPECT_TRUE(needs.types_first[0].type.Is<core::String>());
  EXPECT_FALSE(needs.types_first[0].if_unknown);
}

// An external literal is cast once, when the caller sets the plan's literals,
// and keeps its value for every run; a bound param takes each run's.
TEST_F(PhysicalPlanTest, WhereComparesWithExternalLiteralsSetOnce) {
  catalog_.AddTable("ix", {"id", "k", "v"},
                    {{0, 7, 1}, {1, 5, 9}, {2, 7, 9}, {3, 5, 4}, {4, 7, 9}});
  const dataframe::Dataframe& df = *catalog_.FindDataframe("ix");
  LogicalPlan plan;
  PlanNodeId scan = Scan::AddToPlan(&plan, df, "ix", {0, 1, 2});
  std::vector<NamedColumn> columns = plan.nodes()[scan].Cast<Scan>().columns();
  Where::AddToPlan(
      &plan, {MakePredicate(columns[1].id, core::Eq{}, {Literal::External(0)}),
              MakePredicate(columns[2].id, core::Gt{}, {Literal::Bound(1)})});
  plan.output() = columns;
  BoundPlan bound(std::move(plan));
  Scan::Bind(&bound, scan, df);
  ASSERT_TRUE(RunBoundPasses(&bound, {&pool_}).ok());
  std::unique_ptr<PhysicalPlan> physical = Lower(&bound, {&pool_});
  ASSERT_TRUE(bound.status.ok()) << bound.status.message();

  RowCursor cursor(physical->source(), physical->pipelines());
  ParamBindings<Args> params(*physical);
  Args literals;
  literals.values = {7, 0};
  params.SetExternalLiterals(literals);
  auto ids = [&](int64_t ignored_k, int64_t v) {
    Args args;
    args.values = {ignored_k, v};
    std::vector<int64_t> out;
    for (bool row = cursor.Open(params.BindSpan(args)); row;
         row = cursor.Next()) {
      out.push_back(*IntAt(cursor, physical->columns()[0].index));
    }
    return out;
  };
  EXPECT_THAT(ids(7, 1), ElementsAre(2, 4));
  EXPECT_THAT(ids(5, 0), ElementsAre(0, 2, 4));
  EXPECT_THAT(ids(5, 9), ElementsAre());
}

// Strings, as SQLite passes a GLOB's pattern.
struct StringArgs : core::ValueFetcher {
  using Type = int;
  static constexpr Type kInt64 = 0;
  static constexpr Type kDouble = 1;
  static constexpr Type kString = 2;
  static constexpr Type kNull = 3;
  int64_t GetInt64Value(uint32_t) const { PERFETTO_FATAL("Not an int"); }
  double GetDoubleValue(uint32_t) const { PERFETTO_FATAL("Not a double"); }
  const char* GetStringValue(uint32_t i) const { return values[i].c_str(); }
  Type GetValueType(uint32_t) const { return kString; }
  bool IteratorInit(uint32_t) { PERFETTO_FATAL("Not a list"); }
  bool IteratorNext(uint32_t) { PERFETTO_FATAL("Not a list"); }
  std::vector<std::string> values;
};

// A GLOB literal is compiled and matched once per execution, however many runs
// read it; a bound GLOB is matched as each run gives it.
TEST_F(PhysicalPlanTest, WhereMatchesAGlobLiteralOncePerExecution) {
  using ColumnType = dataframe::AdhocDataframeBuilder::ColumnType;
  dataframe::AdhocDataframeBuilder::Options options;
  options.types = {ColumnType::kInt64, ColumnType::kString};
  dataframe::AdhocDataframeBuilder builder({"id", "name"}, &pool_, options);
  int64_t id = 0;
  for (const char* name : {"apple", "banana", "avocado", "cherry"}) {
    ASSERT_TRUE(builder.PushNonNull(0, id++));
    ASSERT_TRUE(builder.PushNonNull(1, pool_.InternString(name)));
  }
  auto built = std::move(builder).Build();
  ASSERT_TRUE(built.ok()) << built.status().c_message();
  LogicalPlan plan;
  PlanNodeId scan = Scan::AddToPlan(&plan, *built, "s", {0, 1});
  std::vector<NamedColumn> columns = plan.nodes()[scan].Cast<Scan>().columns();
  Where::AddToPlan(
      &plan,
      {MakePredicate(columns[1].id, core::Glob{}, {Literal::External(0)}),
       MakePredicate(columns[1].id, core::Glob{}, {Literal::Bound(1)})});
  plan.output() = columns;
  BoundPlan bound_plan(std::move(plan));
  Scan::Bind(&bound_plan, scan, *built);
  ASSERT_TRUE(RunBoundPasses(&bound_plan, {&pool_}).ok());
  std::unique_ptr<PhysicalPlan> physical = Lower(&bound_plan, {&pool_});
  ASSERT_TRUE(bound_plan.status.ok()) << bound_plan.status.message();

  RowCursor cursor(physical->source(), physical->pipelines());
  ParamBindings<StringArgs> params(*physical);
  auto ids = [&](const std::string& run_pattern) {
    StringArgs args;
    args.values = {"", run_pattern};
    base::Span<const core::exec::ParamValue> run = params.BindSpan(args);
    EXPECT_NE(run[0].glob(), nullptr);
    EXPECT_EQ(run[1].glob(), nullptr);
    std::vector<int64_t> out;
    for (bool row = cursor.Open(run); row; row = cursor.Next()) {
      out.push_back(*IntAt(cursor, physical->columns()[0].index));
    }
    return out;
  };
  StringArgs literals;
  literals.values = {"a*", ""};
  params.SetExternalLiterals(literals);
  EXPECT_THAT(ids("*"), ElementsAre(0, 2));
  EXPECT_THAT(ids("*o"), ElementsAre(2));
  literals.values = {"[bc]*", ""};
  params.SetExternalLiterals(literals);
  EXPECT_THAT(ids("*"), ElementsAre(1, 3));
}

// A filter reads a column a scan lends sparse, so it needs no Expand first.
TEST_F(PhysicalPlanTest, WhereReadsASparseColumnWhereItLies) {
  catalog_.AddTable(
      "t", {"id", "v"},
      {{0, 5}, {1, std::nullopt}, {2, 9}, {3, std::nullopt}, {4, 5}});
  auto plan = Plan("FROM t |> WHERE v > 4 |> SELECT id, id AS w");
  ASSERT_TRUE(plan.ok()) << plan.status().message();
  auto rows = Run(**plan, "w");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows, ElementsAre(Pair(0, 0), Pair(2, 2), Pair(4, 4)));

  auto equal = Plan("FROM t |> WHERE v = 5 |> SELECT id, id AS w");
  ASSERT_TRUE(equal.ok()) << equal.status().message();
  EXPECT_EQ(PhysicalPlanToString(**equal),
            "main: DataframeScan | Filter(#1 = ?0)");
  auto kept = Run(**equal, "w");
  ASSERT_TRUE(kept.ok()) << kept.status().message();
  EXPECT_THAT(*kept, ElementsAre(Pair(0, 0), Pair(4, 4)));
}

// A caller which reads sparse columns gets them as lent; any other gets them
// expanded before the output.
TEST_F(PhysicalPlanTest, SparseOutputsAreExpandedOnlyForACallerWhichNeedsIt) {
  std::vector<std::vector<std::optional<int64_t>>> rows;
  rows.reserve(core::kChunkSize);
  for (uint32_t i = 0; i < core::kChunkSize; ++i) {
    rows.push_back({static_cast<int64_t>(i),
                    i == 0 ? std::optional<int64_t>{1} : std::nullopt});
  }
  catalog_.AddTable("t", {"id", "v"}, rows);
  const dataframe::Dataframe& df = *catalog_.FindDataframe("t");
  using Sparse = LoweringContext::SparseOutputs;
  for (Sparse sparse : {Sparse(LoweringContext::ExpandSparse{}),
                        Sparse(LoweringContext::LendSparse{})}) {
    LogicalPlan plan;
    PlanNodeId scan = Scan::AddToPlan(&plan, df, "t", {0, 1});
    plan.output() = plan.nodes()[scan].Cast<Scan>().columns();
    BoundPlan bound(std::move(plan));
    Scan::Bind(&bound, scan, df);
    LoweringContext context{&pool_, sparse};
    ASSERT_TRUE(RunBoundPasses(&bound, context).ok());
    std::unique_ptr<PhysicalPlan> physical = Lower(&bound, context);
    ASSERT_TRUE(bound.status.ok()) << bound.status.message();
    EXPECT_EQ(PhysicalPlanToString(*physical),
              sparse.Is<LoweringContext::ExpandSparse>()
                  ? "main: DataframeScan | Expand(#1)"
                  : "main: DataframeScan");
  }
}

// A final sort serving its rows in place holds sparse columns as they are
// lent, sorting by one too; one copying its rows needs them expanded first.
TEST_F(PhysicalPlanTest, SortServingInPlaceKeepsSparseColumns) {
  std::vector<std::vector<std::optional<int64_t>>> rows;
  rows.reserve(core::kChunkSize);
  for (uint32_t i = 0; i < core::kChunkSize; ++i) {
    rows.push_back({static_cast<int64_t>(i),
                    i == 0 ? std::optional<int64_t>{1} : std::nullopt});
  }
  catalog_.AddTable("t", {"id", "v"}, rows);
  const dataframe::Dataframe& df = *catalog_.FindDataframe("t");
  using Sorted = LoweringContext::SortedOutputs;
  for (Sorted sorted : {Sorted(LoweringContext::CopySorted{}),
                        Sorted(LoweringContext::SortedInPlace{})}) {
    LogicalPlan plan;
    PlanNodeId scan = Scan::AddToPlan(&plan, df, "t", {0, 1});
    std::vector<NamedColumn> columns =
        plan.nodes()[scan].Cast<Scan>().columns();
    OrderBy::AddToPlan(&plan, {{columns[1].id, false}});
    plan.output() = columns;
    BoundPlan bound(std::move(plan));
    Scan::Bind(&bound, scan, df);
    LoweringContext context{&pool_, LoweringContext::LendSparse{}, sorted};
    ASSERT_TRUE(RunBoundPasses(&bound, context).ok());
    std::unique_ptr<PhysicalPlan> physical = Lower(&bound, context);
    ASSERT_TRUE(bound.status.ok()) << bound.status.message();
    EXPECT_EQ(PhysicalPlanToString(*physical),
              sorted.Is<LoweringContext::CopySorted>()
                  ? "main: DataframeScan | Expand(#1) | Sort(#1) / Served"
                  : "main: DataframeScan | Sort(#1) / Served");
  }
}

// A join reads only its key, so it passes the other columns a scan lends
// sparse through as they are, and they are expanded only after it.
TEST_F(PhysicalPlanTest, JoinKeepsSparseColumns) {
  std::vector<std::vector<std::optional<int64_t>>> t_rows = {
      {0, 1}, {1, std::nullopt}, {2, 3}, {5, 4}};
  for (uint32_t i = 6; i < core::kChunkSize + 2; ++i) {
    t_rows.push_back({static_cast<int64_t>(i), std::nullopt});
  }
  catalog_.AddTable("t", {"id", "v"}, t_rows);
  Exec("CREATE TABLE u(id INTEGER, name STRING)");
  Exec("INSERT INTO u VALUES (0, 'a'), (1, 'b'), (2, 'c')");
  auto plan = Plan("FROM t |> JOIN u ON u.id = t.id |> SELECT t.id, v");
  ASSERT_TRUE(plan.ok()) << plan.status().message();
  EXPECT_EQ(PhysicalPlanToString(**plan),
            "side: DataframeScan\n"
            "main: DataframeScan | Join(inner; #0 = build 0) | Expand(#1)");
  auto rows = Run(**plan, "v");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows,
              ElementsAre(Pair(0, 1), Pair(1, std::nullopt), Pair(2, 3)));

  auto left = Plan(
      "FROM t |> WHERE id <= 5 |> LEFT JOIN u ON u.id = t.id "
      "|> SELECT t.id, v");
  ASSERT_TRUE(left.ok()) << left.status().message();
  auto left_rows = Run(**left, "v");
  ASSERT_TRUE(left_rows.ok()) << left_rows.status().message();
  EXPECT_THAT(*left_rows, ElementsAre(Pair(0, 1), Pair(1, std::nullopt),
                                      Pair(2, 3), Pair(5, 4)));
}

// Each stage estimates its rows from its input's with core::RowModel.
TEST_F(PhysicalPlanTest, StagesEstimateTheirRows) {
  std::vector<std::vector<std::optional<int64_t>>> rows;
  for (int64_t i = 0; i < 1024; ++i) {
    rows.push_back({i, i % 8, i % 3});
  }
  catalog_.AddTable("t", {"id", "k", "v"}, rows);
  catalog_.AddIndex("t", {1});
  EXPECT_EQ(EstimateOf("FROM t"), "1024/1024");
  EXPECT_EQ(EstimateOf("FROM t |> WHERE id = 5"), "1/1");
  EXPECT_EQ(EstimateOf("FROM t |> WHERE id IN (1, 2, 3)"), "3/1024");
  EXPECT_EQ(EstimateOf("FROM t |> WHERE k = 5"), "128/1024");
  EXPECT_EQ(EstimateOf("FROM t |> WHERE k = 5 AND v = 1"), "128/1024");
  EXPECT_EQ(EstimateOf("FROM t |> WHERE v > 1"), "512/1024");
  EXPECT_EQ(EstimateOf("FROM t |> WHERE k = 5 OR v = 1"), "512/1024");
  EXPECT_EQ(EstimateOf("FROM t |> LIMIT 10 OFFSET 2"), "10/10");
  EXPECT_EQ(EstimateOf("FROM t |> WHERE k = 5 |> LIMIT 1000"), "128/1000");
  EXPECT_EQ(EstimateOf("FROM t |> AGGREGATE COUNT(*) AS n"), "1/1");
  EXPECT_EQ(EstimateOf("FROM t |> AGGREGATE COUNT(*) AS n GROUP BY k"),
            "8/1024");
}

// A GLOB matches the whole pool first only if at least as many rows as it has
// strings are expected to reach it.
TEST_F(PhysicalPlanTest, GlobMatchesThePoolIfEnoughRowsAreExpected) {
  Exec("CREATE TABLE t(id INTEGER, k INTEGER, name TEXT)");
  Exec(
      "WITH RECURSIVE s(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM s "
      "WHERE i < 1023) INSERT INTO t SELECT i, i % 8, 'n' || (i % 4) FROM s");
  for (uint32_t i = 0; i < 200; ++i) {
    pool_.InternString(base::StringView("other" + std::to_string(i)));
  }
  auto planned = [this](const std::string& sql) {
    auto plan = Compile(sql);
    PERFETTO_CHECK(plan.ok());
    auto bound = BindReadingSql(std::move(*plan));
    PERFETTO_CHECK(bound.ok());
    return std::move(bound->planned[bound->plan.root()]);
  };
  EXPECT_TRUE(planned("FROM t |> WHERE name GLOB 'n*'").params[0].match_pool);
  EXPECT_FALSE(planned("FROM t |> LIMIT 10 |> WHERE name GLOB 'n*'")
                   .params[0]
                   .match_pool);

  // The literal the plan runs with holds the results.
  auto lowered = Plan("FROM t |> WHERE name GLOB 'n*'");
  ASSERT_TRUE(lowered.ok()) << lowered.status().message();
  const core::exec::GlobMatch* glob = (*lowered)->params()[0].glob();
  ASSERT_NE(glob, nullptr);
  EXPECT_GT(glob->matched_below, 0u);

  // Only the conditions before it keep rows from it.
  PlannedNode after = planned("FROM t |> WHERE k = 5 AND name GLOB 'n*'");
  EXPECT_FALSE(after.params[1].match_pool);
  PlannedNode before = planned("FROM t |> WHERE name GLOB 'n*' AND k = 5");
  EXPECT_TRUE(before.params[0].match_pool);

  // So does a GLOB inside an expression.
  EXPECT_TRUE(planned("FROM t |> WHERE name GLOB 'n*' OR k = 5")
                  .programs[0]
                  .match_pool);
  EXPECT_FALSE(planned("FROM t |> LIMIT 10 |> EXTEND name GLOB 'n*' AS g")
                   .programs[0]
                   .match_pool);

  // An expression runs after the conditions which are not, wherever it is.
  EXPECT_TRUE(
      planned("FROM t |> WHERE NOT name GLOB 'n*'").programs[0].match_pool);
  EXPECT_FALSE(planned("FROM t |> WHERE k = 5 AND NOT name GLOB 'n*'")
                   .programs[0]
                   .match_pool);
  EXPECT_FALSE(planned("FROM t |> WHERE NOT name GLOB 'n*' AND k = 5")
                   .programs[0]
                   .match_pool);
}

// A join estimates its rows from its keys' domains: a foreign key into a
// unique key keeps the share of rows the filtered dimension keeps.
TEST_F(PhysicalPlanTest, JoinsEstimateTheirRowsFromTheirKeys) {
  std::vector<std::vector<std::optional<int64_t>>> facts;
  for (int64_t i = 0; i < 1000; ++i) {
    facts.push_back({i, i % 100});
  }
  catalog_.AddTable("fact", {"id", "dim"}, facts);
  std::vector<std::vector<std::optional<int64_t>>> dims;
  for (int64_t i = 0; i < 100; ++i) {
    dims.push_back({i, i % 10});
  }
  catalog_.AddTable("dim", {"id", "group_id"}, dims);
  catalog_.AddIndex("dim", {1});
  EXPECT_EQ(EstimateOf("FROM fact |> JOIN dim ON dim.id = fact.dim"),
            "1000/1000");
  EXPECT_EQ(EstimateOf("FROM fact |> JOIN dim ON dim.id = fact.dim "
                       "|> WHERE group_id = 3"),
            "100/1000");
  EXPECT_EQ(EstimateOf("FROM fact |> LEFT JOIN dim ON dim.id = fact.dim "
                       "|> WHERE fact.id < 10"),
            "500/1000");
  EXPECT_EQ(EstimateOf("FROM fact |> JOIN dim ON dim.id = fact.id"), "100/100");
  // A left join keeps the rows without a match too.
  EXPECT_EQ(EstimateOf("FROM dim |> LEFT JOIN fact ON fact.dim = dim.id"),
            "1000/1100");
}

// A composite key has at most as many values as its columns' multiplied.
TEST_F(PhysicalPlanTest, JoinsOnACompositeKeyDivideByItsValues) {
  std::vector<std::vector<std::optional<int64_t>>> rows;
  for (int64_t i = 0; i < 1024; ++i) {
    rows.push_back({i % 8, i % 2});
  }
  catalog_.AddTable("a", {"k", "flag"}, rows);
  catalog_.AddIndex("a", {0});
  rows.resize(40);
  catalog_.AddTable("b", {"k", "flag"}, rows);
  EXPECT_EQ(EstimateOf("FROM a |> JOIN b ON b.k = a.k AND b.flag = a.flag"),
            "2560/40960");
}

// A LEFT JOIN whose unmatched rows a condition above drops becomes an inner
// join; one whose unmatched rows a condition keeps, or can't see, stays.
TEST_F(PhysicalPlanTest, LeftJoinsWhoseNullsAreDroppedBecomeInner) {
  catalog_.AddTable("fact", {"id", "dim"}, {{0, 1}, {1, 2}, {2, 9}});
  catalog_.AddTable("dim", {"dim_id", "name"}, {{1, 10}, {2, std::nullopt}});
  auto kind = [&](const std::string& sql) -> std::string {
    auto plan = Plan(sql);
    if (!plan.ok()) {
      return plan.status().message();
    }
    std::string str = PhysicalPlanToString(**plan);
    std::string kinds;
    for (size_t i = str.find("Join("); i != std::string::npos;
         i = str.find("Join(", i + 1)) {
      kinds += (kinds.empty() ? "" : " ") +
               str.substr(i + 5, str.find(';', i) - i - 5);
    }
    return kinds;
  };
  const char* kJoin = "FROM fact |> LEFT JOIN dim ON dim_id = dim ";
  EXPECT_EQ(kind(std::string(kJoin) + "|> WHERE name > 3"), "inner");
  EXPECT_EQ(kind(std::string(kJoin) + "|> ORDER BY id |> WHERE dim_id = 1"),
            "inner");
  EXPECT_EQ(kind("FROM fact AS f |> JOIN (FROM fact |> LEFT JOIN dim ON "
                 "dim_id = dim) AS j ON j.dim_id = f.id"),
            "inner inner");
  EXPECT_EQ(kind(std::string(kJoin) + "|> WHERE name > id"), "inner");
  EXPECT_EQ(kind(std::string(kJoin) + "|> WHERE name IS NULL"), "left");
  EXPECT_EQ(kind(std::string(kJoin) + "|> WHERE name > 3 OR id = 2"), "left");
  EXPECT_EQ(kind(std::string(kJoin) + "|> LIMIT 2 |> WHERE name > 3"), "left");
  EXPECT_EQ(kind(std::string(kJoin) + "|> EXTEND name + 1 AS n |> WHERE n > 3"),
            "left");

  // The rows are those of the LEFT JOIN, with the condition applied.
  auto rows = RunAll(std::string(kJoin) + "|> WHERE name > 3 |> SELECT id");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_EQ(*rows, (std::vector<std::vector<std::optional<int64_t>>>{{0}}));
}

// A chain of joins is reordered to join the dimension a filter makes small
// first, and the fact table probes the result.
TEST_F(PhysicalPlanTest, JoinsAreReorderedToJoinSelectiveTablesFirst) {
  std::vector<std::vector<std::optional<int64_t>>> facts;
  for (int64_t i = 0; i < 1000; ++i) {
    facts.push_back({i, i % 100});
  }
  catalog_.AddTable("fact", {"id", "mid"}, facts);
  std::vector<std::vector<std::optional<int64_t>>> mids;
  for (int64_t i = 0; i < 100; ++i) {
    mids.push_back({i, i % 10});
  }
  catalog_.AddTable("mid", {"mid_id", "dim"}, mids);
  catalog_.AddTable("dim", {"dim_id", "name"},
                    {{0, 0}, {1, 1}, {2, 2}, {3, 3}, {4, 4}, {5, 5}});
  const char* kSql =
      "FROM fact |> JOIN mid ON mid_id = mid |> JOIN dim ON dim_id = dim "
      "|> WHERE name = 3 |> SELECT id, name";
  auto plan = [&]() -> std::string {
    auto lowered = Plan(kSql);
    EXPECT_TRUE(lowered.ok()) << lowered.status().message();
    return lowered.ok() ? PhysicalPlanToString(**lowered) : "";
  };
  EXPECT_EQ(plan(),
            "side: SortedScan\n"
            "side: DataframeScan | Join(inner; #1 = build 0)\n"
            "main: DataframeScan | Join(inner; #1 = build 1)");
  auto rows = RunAll(kSql);
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_EQ(rows->size(), 100u);

  // An inner join moves below a LEFT JOIN which doesn't read it.
  catalog_.AddTable("note", {"note_id", "text"}, {{0, 1}, {5, 2}});
  auto left = Plan(
      "FROM fact |> LEFT JOIN note ON note_id = id |> JOIN mid ON mid_id = mid "
      "|> JOIN dim ON dim_id = dim |> WHERE name = 3 |> SELECT id, text");
  ASSERT_TRUE(left.ok()) << left.status().message();
  EXPECT_EQ(PhysicalPlanToString(**left),
            "side: SortedScan\n"
            "side: DataframeScan | Join(inner; #1 = build 0)\n"
            "side: DataframeScan\n"
            "main: DataframeScan | Join(inner; #1 = build 1) | "
            "Join(left; #0 = build 2)");
}

// A WHERE moves below every stage it commutes with, so a condition reaching a
// scan searches it. A condition on a column a stage computes stays above it.
TEST_F(PhysicalPlanTest, WhereMovesBelowStagesItCommutesWith) {
  catalog_.AddTable("ix", {"id", "k", "v"},
                    {{0, 7, 1}, {1, 5, 9}, {2, 7, 9}, {3, 5, 4}, {4, 7, 9}});
  auto compiled = Compile(
      "FROM ix |> EXTEND v + 1 AS w |> ORDER BY v |> WHERE id >= 1 "
      "|> WHERE w > 5");
  ASSERT_TRUE(compiled.ok()) << compiled.status().message();
  EXPECT_EQ(LogicalPlanToString(*compiled),
            "Scan(table ix) [#0:uint32 AS id, #1:uint32 AS k, #2:uint32 AS v]\n"
            "Where(#0 >= 1)\n"
            "Compute((#2 + 1) -> #3:int64)\n"
            "Where(#3 > 5)\n"
            "OrderBy(#2)\n"
            "Output(#0 AS id, #1 AS k, #2 AS v, #3 AS w)\n");
  auto plan = Plan(
      "FROM ix |> EXTEND v + 1 AS w |> ORDER BY v |> WHERE id >= 1 "
      "|> WHERE w > 5");
  ASSERT_TRUE(plan.ok()) << plan.status().message();
  EXPECT_EQ(PhysicalPlanToString(**plan),
            "main: SortedScan | Compute((#2 + 1)) | Filter(#3 > ?1) | "
            "CombineBatches | Sort(#2) / Served");
  auto rows = Run(**plan, "w");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows, ElementsAre(Pair(1, 10), Pair(2, 10), Pair(4, 10)));

  // A condition on a group key keeps or drops whole groups; one on an
  // aggregate stays above it.
  auto grouped = Compile(
      "FROM ix |> AGGREGATE COUNT(*) AS n GROUP BY k |> WHERE k = 7 "
      "|> WHERE n > 1");
  ASSERT_TRUE(grouped.ok()) << grouped.status().message();
  EXPECT_EQ(LogicalPlanToString(*grouped),
            "Scan(table ix) [#1:uint32 AS k]\n"
            "Where(#1 = 7)\n"
            "Aggregate(key=#1, COUNT(*) -> #3:int64)\n"
            "Where(#3 > 1)\n"
            "Output(#1 AS k, #3 AS n)\n");
  // A WHERE above a LIMIT stays there: below, it would change which rows the
  // LIMIT keeps.
  auto limited = Compile("FROM ix |> LIMIT 2 |> WHERE id >= 1");
  ASSERT_TRUE(limited.ok()) << limited.status().message();
  EXPECT_EQ(LogicalPlanToString(*limited),
            "Scan(table ix) [#0:uint32 AS id, #1:uint32 AS k, #2:uint32 AS v]\n"
            "Limit(2, 0)\n"
            "Where(#0 >= 1)\n"
            "Output(#0 AS id, #1 AS k, #2 AS v)\n");
  // Above a LIMIT ... PER, one on a PER column keeps or drops whole groups.
  limited = Compile("FROM ix |> LIMIT 2 PER k |> WHERE k = 7 AND id >= 1");
  ASSERT_TRUE(limited.ok()) << limited.status().message();
  EXPECT_EQ(LogicalPlanToString(*limited),
            "Scan(table ix) [#0:uint32 AS id, #1:uint32 AS k, #2:uint32 AS v]\n"
            "Where(#1 = 7)\n"
            "LimitPer(2, 0; #1)\n"
            "Where(#0 >= 1)\n"
            "Output(#0 AS id, #1 AS k, #2 AS v)\n");
}

// A condition on either side of an inner join filters that side before it is
// joined. A left join outputs each input row whatever its right side holds, so
// a condition on a right side column which keeps nulls stays above it.
TEST_F(PhysicalPlanTest, WhereMovesToTheSideOfAJoinItReads) {
  catalog_.AddTable("t", {"id", "v"}, {{0, 1}, {1, 2}, {2, 3}, {5, 4}});
  catalog_.AddTable("u", {"id", "w"}, {{0, 10}, {1, 20}, {2, 30}});
  auto plan = Plan(
      "FROM t |> JOIN u ON u.id = t.id |> WHERE w = 20 |> WHERE v > 1 "
      "|> SELECT t.id, w");
  ASSERT_TRUE(plan.ok()) << plan.status().message();
  EXPECT_EQ(PhysicalPlanToString(**plan),
            "side: SortedScan\n"
            "main: SortedScan | Join(inner; #0 = build 0)");
  auto rows = Run(**plan, "w");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows, ElementsAre(Pair(1, 20)));

  auto left = Plan(
      "FROM t |> LEFT JOIN u ON u.id = t.id |> WHERE w IS NULL "
      "|> WHERE v > 1 |> SELECT t.id, w");
  ASSERT_TRUE(left.ok()) << left.status().message();
  EXPECT_EQ(PhysicalPlanToString(**left),
            "side: DataframeScan\n"
            "main: SortedScan | Join(left; #0 = build 0) | Filter(#2 IS NULL)");

  // A condition of any shape moves if all its columns come from one side; one
  // reading both sides stays above the join.
  auto mixed = Plan(
      "FROM t |> JOIN u ON u.id = t.id |> WHERE v = 1 OR v > 2 "
      "|> WHERE v * 10 <= w |> SELECT t.id, w");
  ASSERT_TRUE(mixed.ok()) << mixed.status().message();
  EXPECT_EQ(PhysicalPlanToString(**mixed),
            "side: DataframeScan\n"
            "main: DataframeScan | Filter(((#1 = 1) OR (#1 > 2))) | "
            "Join(inner; #0 = build 0) | Filter(((#1 * 10) <= #2))");
  auto mixed_rows = Run(**mixed, "w");
  ASSERT_TRUE(mixed_rows.ok()) << mixed_rows.status().message();
  EXPECT_THAT(*mixed_rows, ElementsAre(Pair(0, 10), Pair(2, 30)));
}

// Each operand is grouped by its PER keys and sorted by ts within each group,
// unless it already is.
TEST_F(PhysicalPlanTest, IntersectionOrdersItsOperands) {
  Exec("CREATE TABLE a(ts INTEGER, dur INTEGER, cpu INTEGER)");
  Exec("INSERT INTO a VALUES (5, 10, 1), (0, 10, 0)");
  Exec("CREATE TABLE b(ts INTEGER, dur INTEGER, cpu INTEGER)");
  Exec("INSERT INTO b VALUES (7, 10, 0), (2, 10, 1)");
  auto plan = Plan(
      "INTERVAL INTERSECTION OF (a AS p, b AS q) PER cpu "
      "|> SELECT ts, dur, p.cpu");
  ASSERT_TRUE(plan.ok()) << plan.status().message();
  // ts and dur are converted to Int64. cpu is not: b stores it as an id, but
  // both are read as Uint32.
  EXPECT_EQ(PhysicalPlanToString(**plan),
            "side: DataframeScan | AssertType(#0 to Int64) | "
            "AssertType(#1 to Int64) | GroupedSort(#2; #0) / Served\n"
            "side: DataframeScan | AssertType(#0 to Int64) | "
            "AssertType(#1 to Int64) | GroupedSort(#2; #0) / Served\n"
            "main: IntervalIntersect(#0, #1, keys: #2, groups: #3; #0, #1, "
            "keys: #2, groups: #3)");
}

// The input is grouped by its PER columns and sorted by ts within each group.
// The background is read from a side pipeline and sorted by ts within each of
// its lanes.
TEST_F(PhysicalPlanTest, FillGapsOrdersBothSides) {
  Exec("CREATE TABLE spans(ts INTEGER, dur INTEGER, cpu INTEGER)");
  Exec("INSERT INTO spans VALUES (5, 1, 1), (0, 1, 0)");
  Exec("CREATE TABLE windows(ts INTEGER, dur INTEGER, cpu INTEGER)");
  Exec("INSERT INTO windows VALUES (9, 10, 1), (0, 10, 0)");
  auto plan = Plan("FROM spans |> INTERVAL FILL GAPS WITH windows PER cpu");
  ASSERT_TRUE(plan.ok()) << plan.status().message();
  EXPECT_EQ(PhysicalPlanToString(**plan),
            "side: DataframeScan | AssertType(#0 to Int64) | "
            "AssertType(#1 to Int64) | GroupedSort(#2; #0) / Served\n"
            "main: DataframeScan | AssertType(#0 to Int64) | "
            "AssertType(#1 to Int64) | GroupedSort(#2; #0) / Served | "
            "IntervalFillGaps(#0, #1, keys: #2, groups: #3; "
            "background: #0, #1, keys: #2, groups: #3)");
}

// An intersection needs its operands' bounds and PER columns, but only passes
// on the columns something after it reads: it neither buffers nor gathers
// the rest.
TEST_F(PhysicalPlanTest, ASubpipelineInFromFusesIntoItsParent) {
  Exec("CREATE TABLE spans(ts INTEGER, dur INTEGER, cpu INTEGER)");
  Exec("INSERT INTO spans VALUES (5, 1, 1), (0, 1, 0)");
  auto plan = Plan("FROM (FROM spans |> WHERE cpu > 0) |> DISTINCT");
  ASSERT_TRUE(plan.ok()) << plan.status().message();
  EXPECT_EQ(PhysicalPlanToString(**plan),
            "main: DataframeScan | Filter(#2 > ?0) | Distinct(#0, #1, #2)");
}

TEST_F(PhysicalPlanTest, ASubpipelineBackgroundIsASidePipeline) {
  Exec("CREATE TABLE spans(ts INTEGER, dur INTEGER, cpu INTEGER)");
  Exec("INSERT INTO spans VALUES (5, 1, 1), (0, 1, 0)");
  Exec("CREATE TABLE windows(ts INTEGER, dur INTEGER, cpu INTEGER, x INTEGER)");
  Exec("INSERT INTO windows VALUES (9, 10, 1, 0), (0, 10, 0, 0)");
  auto plan = Plan(
      "FROM spans |> INTERVAL FILL GAPS WITH "
      "(FROM windows |> WHERE x = 0 |> SELECT ts, dur, cpu) PER cpu");
  ASSERT_TRUE(plan.ok()) << plan.status().message();
  EXPECT_EQ(PhysicalPlanToString(**plan),
            "side: SortedScan | AssertType(#0 to Int64) | "
            "AssertType(#1 to Int64) | GroupedSort(#2; #0) / Served\n"
            "main: DataframeScan | AssertType(#0 to Int64) | "
            "AssertType(#1 to Int64) | GroupedSort(#2; #0) / Served | "
            "IntervalFillGaps(#0, #1, keys: #2, groups: #3; "
            "background: #0, #1, keys: #2, groups: #4)");
}

TEST_F(PhysicalPlanTest, IntersectionCarriesOnlyColumnsUsedAfterIt) {
  Exec("CREATE TABLE a(ts INTEGER, dur INTEGER, cpu INTEGER, x INTEGER)");
  Exec("INSERT INTO a VALUES (0, 10, 1, 7)");
  Exec("CREATE TABLE b(ts INTEGER, dur INTEGER, cpu INTEGER, y INTEGER)");
  Exec("INSERT INTO b VALUES (5, 10, 1, 8)");
  auto plan = Plan(
      "INTERVAL INTERSECTION OF (a AS p, b AS q) PER cpu "
      "|> SELECT ts, dur, q.y");
  ASSERT_TRUE(plan.ok()) << plan.status().message();

  const core::exec::Source& source = (*plan)->source();
  core::exec::Context context;
  context.SetPipelines(&(*plan)->pipelines());
  auto state = source.MakeState(context);
  core::exec::RowBatch batch;
  ASSERT_TRUE(source.GetData(batch, *state));
  // The region's ts and dur, and q.y.
  EXPECT_EQ(batch.column_count(), 3u);

  RowCursor cursor(source, (*plan)->pipelines());
  ASSERT_TRUE(cursor.Open());
  std::vector<std::optional<int64_t>> row;
  for (const PhysicalPlan::Column& column : (*plan)->columns()) {
    row.push_back(IntAt(cursor, column.index));
  }
  EXPECT_THAT(row, ElementsAre(5, 5, 8));
  EXPECT_FALSE(cursor.Next());
}

TEST_F(PhysicalPlanTest, OutputBindingsUseIdsRatherThanBatchPositions) {
  CreateTree();
  PerfettoSqlParser parser(macros_, catalog_,
                           /*pipelines_allowed=*/true);
  parser.Reset(SqlSource::FromExecuteQuery(
      "FROM tree |> TREE ACCUMULATE DOWN SUM(self) AS path "
      "|> TREE ACCUMULATE UP SUM(path) AS total"));
  ASSERT_TRUE(parser.Next()) << parser.status().message();
  auto logical = TestCatalog::ExtractPlan(std::move(
      std::get<PerfettoSqlParser::Pipeline>(parser.TakeStatement()).statement));
  ColumnId total = logical.output().back().id;
  ColumnId id = logical.output().front().id;
  // Project and alias the same value twice, independently of the source names.
  logical.output() = {{logical.names().Intern("total"), total},
                      {logical.names().Intern("id"), id},
                      {logical.names().Intern("again"), total}};
  auto plan = std::move(*LowerReadingSql(std::move(logical)));
  EXPECT_THAT(Names(*plan), ElementsAre("total", "id", "again"));
  EXPECT_NE(plan->columns()[0].index, total);
  EXPECT_EQ(plan->columns()[0].index, plan->columns()[2].index);
  auto rows = Run(*plan, "total");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(
      *rows, ElementsAre(Pair(0, 150), Pair(1, 100), Pair(2, 40), Pair(3, 70)));
}

// SQLite has no `df` table, so this only works if the dataframe is scanned
// directly.
TEST_F(PhysicalPlanTest, ADataframeIsScannedDirectly) {
  CreateDataframeTree();
  auto plan = Plan("FROM df |> TREE ACCUMULATE UP SUM(self) AS total");
  ASSERT_TRUE(plan.ok()) << plan.status().message();
  EXPECT_THAT(Names(**plan), ElementsAre("id", "parent_id", "self", "total"));
  auto rows = Run(**plan, "total");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows,
              ElementsAre(Pair(0, 100), Pair(1, 60), Pair(2, 30), Pair(3, 40)));
}

// The scan shares the dataframe's columns, so dropping the table does not
// affect a plan already lowered.
TEST_F(PhysicalPlanTest, APlanOutlivesTheTableItReads) {
  CreateDataframeTree();
  auto plan = Plan("FROM df |> TREE ACCUMULATE UP SUM(self) AS total");
  ASSERT_TRUE(plan.ok()) << plan.status().message();
  catalog_.RemoveTable("df");
  auto rows = Run(**plan, "total");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows,
              ElementsAre(Pair(0, 100), Pair(1, 60), Pair(2, 30), Pair(3, 40)));
}

TEST_F(PhysicalPlanTest, ValuesWhichAreNotIntegersFailLowering) {
  CreateTree();
  Exec("UPDATE tree SET self = 'many'");
  auto plan = Plan("FROM tree |> TREE ACCUMULATE UP SUM(self) AS total");
  EXPECT_THAT(plan.status().message(), HasSubstr("'self'"));
}

TEST_F(PhysicalPlanTest, DiagnosticsUseDefiningNamesAfterProjection) {
  CreateTree();
  Exec("UPDATE tree SET self = 'many'");
  PerfettoSqlParser parser(macros_, catalog_,
                           /*pipelines_allowed=*/true);
  parser.Reset(SqlSource::FromExecuteQuery(
      "FROM tree |> TREE ACCUMULATE UP SUM(self) AS total"));
  ASSERT_TRUE(parser.Next()) << parser.status().message();
  auto logical = TestCatalog::ExtractPlan(std::move(
      std::get<PerfettoSqlParser::Pipeline>(parser.TakeStatement()).statement));
  // Neither the original input name nor its value is exposed in the result.
  logical.output() = {
      {logical.names().Intern("id"), logical.output().front().id},
      {logical.names().Intern("renamed_total"), logical.output().back().id}};
  EXPECT_THAT(LowerReadingSql(std::move(logical)).status().message(),
              HasSubstr("'self'"));
}

TEST_F(PhysicalPlanTest, AnIncompleteTreeFailsTheRun) {
  CreateTree();
  auto plan = Plan(
      "FROM (SELECT * FROM tree WHERE id != 1) "
      "|> TREE ACCUMULATE UP SUM(self) AS total");
  ASSERT_TRUE(plan.ok()) << plan.status().message();
  EXPECT_FALSE(Run(**plan, "total").ok());
}

// A relation which only picks and renames a dataframe's columns is read from
// the dataframe, not through SQLite, and is read back so too.
TEST_F(PhysicalPlanTest, ARenamingOfADataframeIsScannedDirectly) {
  CreateDataframeTree();
  auto plan = Compile(
      "FROM (SELECT id, parent_id, self AS own, self AS copy FROM df) "
      "|> TREE ACCUMULATE UP SUM(own) AS total");
  ASSERT_TRUE(plan.ok()) << plan.status().message();
  auto moved = MoveSqlSourcesToDataframeArgs(std::move(*plan));
  EXPECT_TRUE(moved.args.empty());
  PlanKey key(0, 0);
  auto read = DeserializePlan(SerializePlan(moved.plan, &key), key, catalog_);
  ASSERT_TRUE(read.ok()) << read.status().message();
  ASSERT_TRUE(RunBoundPasses(&*read, {&pool_}).ok());
  std::unique_ptr<PhysicalPlan> lowered = Lower(&*read, {&pool_});
  EXPECT_THAT(Names(*lowered),
              ElementsAre("id", "parent_id", "own", "copy", "total"));
  auto rows = Run(*lowered, "copy");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows,
              ElementsAre(Pair(0, 10), Pair(1, 20), Pair(2, 30), Pair(3, 40)));
}

// 1 -> 2, 1 -> 3, 2 -> 4, 3 -> 4. Each input is read from its own side
// pipeline with its ids as Int64. The rows come out numbered and parent first,
// so a fold down needs nothing more and a fold up only reverses them. Every
// object's parent_id is junk which the tree's own replaces.
TEST_F(PhysicalPlanTest, KeyPathsAfterAGraphTreeNeedsNoReordering) {
  Exec("CREATE TABLE objects(id INTEGER, parent_id INTEGER, self INTEGER)");
  Exec(
      "INSERT INTO objects VALUES (4, 99, 40), (2, 99, 20), (3, 99, 30), "
      "(1, 99, 10)");
  Exec("CREATE TABLE refs(src INTEGER, dst INTEGER)");
  Exec("INSERT INTO refs VALUES (3, 4), (1, 3), (2, 4), (1, 2)");
  auto plan = Plan(
      "GRAPH DOMINATOR TREE NODES objects EDGES refs FROM (SELECT 1 AS id) "
      "|> TREE KEY PATHS BY self AS (key, parent_key)");
  ASSERT_TRUE(plan.ok()) << plan.status().message();
  std::string text = PhysicalPlanToString(**plan);
  EXPECT_NE(text.find("TreeKeyPaths"), std::string::npos) << text;
  EXPECT_EQ(text.find("TreeParentFirst"), std::string::npos) << text;
}

TEST_F(PhysicalPlanTest, FoldsAfterAGraphTreeReuseItsNumbering) {
  Exec("CREATE TABLE objects(id INTEGER, parent_id INTEGER, self INTEGER)");
  Exec(
      "INSERT INTO objects VALUES (4, 99, 40), (2, 99, 20), (3, 99, 30), "
      "(1, 99, 10)");
  Exec("CREATE TABLE refs(src INTEGER, dst INTEGER)");
  Exec("INSERT INTO refs VALUES (3, 4), (1, 3), (2, 4), (1, 2)");
  auto plan = Plan(
      "GRAPH DOMINATOR TREE NODES objects EDGES refs FROM (SELECT 1 AS id) "
      "|> TREE ACCUMULATE DOWN COUNT(*) AS depth "
      "|> TREE ACCUMULATE UP SUM(self) AS retained");
  ASSERT_TRUE(plan.ok()) << plan.status().message();
  EXPECT_EQ(
      PhysicalPlanToString(**plan),
      "side: DataframeScan | AssertType(#0 to Int64)\n"
      "side: DataframeScan | AssertType(#0 to Int64) | "
      "AssertType(#1 to Int64)\n"
      "side: DataframeScan | AssertType(#0 to Int64)\n"
      "main: GraphTree(DOMINATOR; nodes: #0 keeping #0, #1; "
      "edges: #0 -> #1; seeds: #0) | TreeAccumulateDown(#3, #4; "
      "COUNT(*)) | TreeChildFirst(#3, #4) / Served | AssertType(#1 to Int64) | "
      "TreeAccumulateUp(#3, #4; SUM(#1))");
  auto depth = Run(**plan, "depth");
  ASSERT_TRUE(depth.ok()) << depth.status().message();
  EXPECT_THAT(*depth,
              ElementsAre(Pair(1, 1), Pair(2, 2), Pair(3, 2), Pair(4, 2)));
  auto retained = Run(**plan, "retained");
  ASSERT_TRUE(retained.ok()) << retained.status().message();
  EXPECT_THAT(*retained,
              ElementsAre(Pair(1, 100), Pair(2, 20), Pair(3, 30), Pair(4, 40)));
}

// The fold down is written second but reads nothing the fold up computes,
// so it runs first, on the parent-first rows the GraphTree outputs.
TEST_F(PhysicalPlanTest, IndependentFoldsRunDownFirst) {
  Exec("CREATE TABLE objects(id INTEGER, parent_id INTEGER, self INTEGER)");
  Exec(
      "INSERT INTO objects VALUES (4, 99, 40), (2, 99, 20), (3, 99, 30), "
      "(1, 99, 10)");
  Exec("CREATE TABLE refs(src INTEGER, dst INTEGER)");
  Exec("INSERT INTO refs VALUES (3, 4), (1, 3), (2, 4), (1, 2)");
  auto plan = Plan(
      "GRAPH DOMINATOR TREE NODES objects EDGES refs FROM (SELECT 1 AS id) "
      "|> TREE ACCUMULATE UP SUM(self) AS retained "
      "|> TREE ACCUMULATE DOWN COUNT(*) AS depth");
  ASSERT_TRUE(plan.ok()) << plan.status().message();
  EXPECT_EQ(
      PhysicalPlanToString(**plan),
      "side: DataframeScan | AssertType(#0 to Int64)\n"
      "side: DataframeScan | AssertType(#0 to Int64) | "
      "AssertType(#1 to Int64)\n"
      "side: DataframeScan | AssertType(#0 to Int64)\n"
      "main: GraphTree(DOMINATOR; nodes: #0 keeping #0, #1; "
      "edges: #0 -> #1; seeds: #0) | TreeAccumulateDown(#3, #4; "
      "COUNT(*)) | TreeChildFirst(#3, #4) / Served | AssertType(#1 to Int64) | "
      "TreeAccumulateUp(#3, #4; SUM(#1))");
  auto depth = Run(**plan, "depth");
  ASSERT_TRUE(depth.ok()) << depth.status().message();
  EXPECT_THAT(*depth,
              ElementsAre(Pair(1, 1), Pair(2, 2), Pair(3, 2), Pair(4, 2)));
  auto retained = Run(**plan, "retained");
  ASSERT_TRUE(retained.ok()) << retained.status().message();
  EXPECT_THAT(*retained,
              ElementsAre(Pair(1, 100), Pair(2, 20), Pair(3, 30), Pair(4, 40)));
}

// The fold down is pruned: it must not take the place of the fold up below it.
TEST_F(PhysicalPlanTest, PrunedFoldLeavesTheFoldBelowIt) {
  Exec("CREATE TABLE objects(id INTEGER, parent_id INTEGER, self INTEGER)");
  Exec(
      "INSERT INTO objects VALUES (4, 99, 40), (2, 99, 20), (3, 99, 30), "
      "(1, 99, 10)");
  Exec("CREATE TABLE refs(src INTEGER, dst INTEGER)");
  Exec("INSERT INTO refs VALUES (3, 4), (1, 3), (2, 4), (1, 2)");
  auto plan = Plan(
      "GRAPH DOMINATOR TREE NODES objects EDGES refs FROM (SELECT 1 AS id) "
      "|> TREE ACCUMULATE UP SUM(self) AS retained "
      "|> TREE ACCUMULATE DOWN COUNT(*) AS depth "
      "|> SELECT id, retained");
  ASSERT_TRUE(plan.ok()) << plan.status().message();
  auto retained = Run(**plan, "retained");
  ASSERT_TRUE(retained.ok()) << retained.status().message();
  EXPECT_THAT(*retained,
              ElementsAre(Pair(1, 100), Pair(2, 20), Pair(3, 30), Pair(4, 40)));
}

// Rows already child-first stay so: the independent fold up moves below the
// fold down and reuses the walk.
TEST_F(PhysicalPlanTest, IndependentFoldsKeepAChildFirstWalk) {
  CreateDataframeTree();
  auto plan = Plan(
      "FROM df |> TREE ACCUMULATE UP SUM(self) AS total "
      "|> TREE ACCUMULATE DOWN SUM(total) AS path "
      "|> TREE ACCUMULATE UP COUNT(*) AS size");
  ASSERT_TRUE(plan.ok()) << plan.status().message();
  EXPECT_EQ(PhysicalPlanToString(**plan),
            "main: DataframeScan | TreeNumberNodes(#0, #1) | "
            "TreeChildFirst(#3, #4) / Served | AssertType(#2 to Int64) | "
            "TreeAccumulateUp(#3, #4; SUM(#2)) | "
            "TreeAccumulateUp(#3, #4; COUNT(*)) | TreeParentFirst(#3, #4) | "
            "TreeAccumulateDown(#3, #4; SUM(#5))");
  auto size = Run(**plan, "size");
  ASSERT_TRUE(size.ok()) << size.status().message();
  EXPECT_THAT(*size,
              ElementsAre(Pair(0, 4), Pair(1, 2), Pair(2, 1), Pair(3, 1)));
}

}  // namespace
}  // namespace perfetto::trace_processor::pipeline
