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

#include "src/trace_processor/perfetto_sql/pipeline/plan_serialization.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/ext/base/status_or.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/exec/pipeline.h"
#include "src/trace_processor/perfetto_sql/parser/perfetto_sql_parser.h"
#include "src/trace_processor/perfetto_sql/pipeline/builder.h"
#include "src/trace_processor/perfetto_sql/pipeline/logical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/operation_registry.h"
#include "src/trace_processor/perfetto_sql/pipeline/physical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/pipeline_sql.h"
#include "src/trace_processor/perfetto_sql/pipeline/test_catalog.h"
#include "src/trace_processor/sqlite/sql_source.h"
#include "src/trace_processor/sqlite/sqlite_connection.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::pipeline {
namespace {

using ::testing::HasSubstr;

class PlanSerializationTest : public ::testing::Test {
 protected:
  PlanSerializationTest()
      : connection_(SqliteConnection::CreateConnectionToNewDatabase()),
        catalog_(&pool_, connection_.get()) {
    //   0 (10) -> 1 (20) -> 3 (40)
    //          -> 2 (30)
    catalog_.AddTable(
        "df", {"id", "parent_id", "self"},
        {{3, 1, 40}, {1, 0, 20}, {2, 0, 30}, {0, std::nullopt, 10}});
    Exec("CREATE TABLE spans(ts INTEGER, dur INTEGER, cpu INTEGER)");
    Exec("INSERT INTO spans VALUES (0, 10, 1), (5, 10, 1), (20, 5, 2)");
  }

  void Exec(const std::string& sql) {
    auto statement =
        connection_->PrepareStatement(SqlSource::FromExecuteQuery(sql));
    while (statement.Step()) {
    }
    ASSERT_TRUE(statement.status().ok()) << statement.status().c_message();
  }

  // The plan as it is written into SQL, reading its SQL sources as dataframe
  // arguments, whose dataframes are built into `dataframes_`.
  LogicalPlan Compile(const std::string& sql) {
    auto statement = PerfettoSqlParser::TranslatePipelineText(
        SqlSource::FromExecuteQuery(sql), catalog_, {},
        std::vector<pipeline::PipelineParam>{}, pipesql::PushedFilters{});
    PERFETTO_CHECK(statement.ok());
    LogicalPlan plan = TestCatalog::ExtractPlan(std::move(*statement));
    auto dataframes =
        TestCatalog::BuildSqlSources(connection_.get(), &pool_, plan);
    PERFETTO_CHECK(dataframes.ok());
    dataframes_ = std::move(*dataframes);
    MoveSqlSourcesToDataframeArgs(&plan, 0);
    return plan;
  }

  std::string Serialize(const std::string& sql) {
    return SerializePlan(Compile(sql));
  }

  base::StatusOr<BoundPlan> Deserialize(const std::string& bytes) {
    return ResolveCompiledPlan(DeserializePlan(bytes), catalog_);
  }

  StringPool pool_;
  std::unique_ptr<SqliteConnection> connection_;
  TestCatalog catalog_;
  std::vector<std::unique_ptr<dataframe::Dataframe>> dataframes_;
  base::FlatHashMap<std::string, PerfettoSqlParser::Macro> macros_;
};

const char* const kPipelines[] = {
    "FROM df |> TREE ACCUMULATE UP SUM(self) AS total |> SELECT id, total",
    "FROM df |> TREE KEY PATHS BY self AS (key, parent_key) |> SELECT id, key",
    "FROM df |> TREE ACCUMULATE DOWN SUM(self) AS a, SUM(id) AS b",
    "FROM df |> AGGREGATE PERCENTILE_DISC(self, 0.9) AS a GROUP BY parent_id",
    "FROM (SELECT ts, dur, cpu FROM spans WHERE dur > 1)",
    "INTERVAL INTERSECTION OF (spans AS a, spans AS b) PER cpu",
    "FROM spans |> INTERVAL FLATTEN PER cpu AGGREGATE SUM(dur) AS d",
    "FROM spans |> INTERVAL FLATTEN AGGREGATE COUNT(*) AS n |> SELECT ts, n",
    "FROM spans |> INTERVAL FILL GAPS WITH spans PER cpu",
    "FROM spans |> INTERVAL FILL GAPS WITH (SELECT ts, dur FROM spans)",
    "FROM spans |> INTERVALS FROM EVENTS PER cpu KEEPING LAST OPEN",
    "FROM spans |> INTERVALS FROM EVENTS CLOSING LAST AT (100)",
    "FROM df |> ORDER BY self DESC, id |> SELECT id",
    "FROM spans |> INTERVAL FLATTEN AGGREGATE COUNT(*) AS n |> ORDER BY n",
    "FROM df |> SELECT parent_id |> DISTINCT",
    "FROM df |> ORDER BY self |> LIMIT 3 OFFSET 1 |> SELECT id",
    "FROM df |> LIMIT 3 OFFSET 1 PER parent_id |> SELECT id",
    "FROM df |> EXTEND 'a''b' AS s, 2.5 AS d, -1 AS n |> SELECT s, d, n",
    "FROM df |> EXTEND self > 5 AS a, 2.5 < id AS b, self != id AS c",
    "FROM df |> EXTEND self IS NULL AS a, id NOTNULL AS b",
    "FROM df |> EXTEND coalesce(self, id, 1) AS a, iif(self, id, NULL) AS b",
    "FROM df |> EXTEND max(self, id, 1) AS a, min(self, 2.5) AS b",
    "FROM (SELECT 'x' AS s) |> EXTEND s GLOB 'x*' AS a",
    "FROM df |> WHERE self > 0 AND id < 10",
    "FROM (SELECT 'x' AS s, 1 AS id) |> WHERE s != 'a''b' AND s IN ('x', 'y')",
    "FROM df |> WHERE id IN (1, 2.5) AND id NOTNULL",
    "FROM spans |> AGGREGATE COUNT(*) AS n, SUM(dur) AS d GROUP BY cpu AS c",
    "FROM spans |> AGGREGATE MAX(dur) AS m |> SELECT m",
    R"(GRAPH DOMINATOR TREE NODES df EDGES (SELECT parent_id AS src, id AS dst
      FROM df) FROM (SELECT 0 AS id) |> TREE ACCUMULATE UP SUM(self) AS t)",
    // Pruning removes the fold, whose node is left behind unread.
    "FROM df |> TREE ACCUMULATE UP SUM(self) AS total |> SELECT id",
};

TEST_F(PlanSerializationTest, PlansRoundTrip) {
  for (const char* sql : kPipelines) {
    auto read = Deserialize(Serialize(sql));
    ASSERT_TRUE(read.ok()) << sql << ": " << read.status().message();
    auto args = DataframeArgs(dataframes_);
    ASSERT_TRUE(BindDataframeArgs(&*read, args, &pool_).ok()) << sql;
    ASSERT_TRUE(RunBoundPasses(&*read, {&pool_}).ok());
    EXPECT_TRUE(Lower(&*read, {&pool_})) << sql;
  }
}

TEST_F(PlanSerializationTest, PipelinesWithTooManyOutputsAreNotWritten) {
  EXPECT_TRUE(
      NestedPipelineSql("", std::vector<std::string>(kMaxPipelineColumns, "a"),
                        {}, {})
          .ok());
  EXPECT_FALSE(
      NestedPipelineSql(
          "", std::vector<std::string>(kMaxPipelineColumns + 1, "a"), {}, {})
          .ok());
}

// A lookup checks no two operations share the tag it finds.
TEST(PlanSerializationTagTest, TagsAreUnique) {
  for (uint32_t tag = 0; tag < 256; ++tag) {
    FindOperationByTag(static_cast<uint8_t>(tag));
  }
}

}  // namespace
}  // namespace perfetto::trace_processor::pipeline
