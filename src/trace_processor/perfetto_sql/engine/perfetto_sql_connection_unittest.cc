/*
 * Copyright (C) 2023 The Android Open Source Project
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

#include "src/trace_processor/perfetto_sql/engine/perfetto_sql_connection.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <sqlite3.h>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/status_macros.h"
#include "perfetto/ext/base/status_or.h"
#include "perfetto/ext/base/string_utils.h"
#include "src/base/test/status_matchers.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/core/dataframe/typed_cursor.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/filter.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/pipeline.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/scannable.h"
#include "src/trace_processor/sqlite/bindings/sqlite_column.h"
#include "src/trace_processor/sqlite/bindings/sqlite_db.h"
#include "src/trace_processor/sqlite/bindings/sqlite_function.h"
#include "src/trace_processor/sqlite/bindings/sqlite_result.h"
#include "src/trace_processor/sqlite/sql_source.h"
#include "src/trace_processor/sqlite/sqlite_utils.h"
#include "src/trace_processor/util/sql_modules.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor {
namespace {

using base::gtest_matchers::IsError;

constexpr char kInterruptNeedsProgressHandler[] =
    "Interrupt() does nothing without SQLite progress handlers, which "
    "Chromium's SQLite omits";

class PerfettoSqlConnectionTest : public ::testing::Test {
 protected:
  StringPool pool_;
  std::unique_ptr<PerfettoSqlConnection> connection_ =
      PerfettoSqlConnection::CreateConnectionToNewDatabase(&pool_, true);
};

// Takes const char* literals (static storage) — RegisteredPackage stores
// string_views, so the bodies must outlive every connection that holds it.
sql_modules::RegisteredPackage CreateTestPackage(
    std::initializer_list<std::pair<const char*, const char*>> files) {
  sql_modules::RegisteredPackage result;
  for (const auto& file : files) {
    result.modules.Insert(file.first, std::string_view(file.second));
  }
  return result;
}

// These are the smoke tests for the perfetto SQL connection, focusing on
// ensuring that the correct statements do not return an error and that
// incorrect statements do.
//
// Functional tests are covered by the diff tests in
// test/trace_processor/diff_tests/syntax/perfetto_sql.

// A column with no values, or only nulls, has no type to check. It does not
// default to integer.
TEST_F(PerfettoSqlConnectionTest, Table_Schema_ColumnWithNoValues) {
  auto res = connection_->Execute(
      SqlSource::FromExecuteQuery("CREATE PERFETTO TABLE foo(bar STRING) AS "
                                  "SELECT 'bar' as bar WHERE bar = 'foo'"));
  ASSERT_TRUE(res.ok()) << res.status().c_message();
  res = connection_->Execute(SqlSource::FromExecuteQuery(
      "CREATE PERFETTO TABLE foo2(bar STRING) AS SELECT NULL as bar"));
  ASSERT_TRUE(res.ok()) << res.status().c_message();
}

TEST_F(PerfettoSqlConnectionTest, Table_IncorrectSchema_MissingColumn) {
  auto res = connection_->Execute(SqlSource::FromExecuteQuery(
      "CREATE PERFETTO TABLE foo(x INT) AS SELECT 1 as y"));
  ASSERT_FALSE(res.ok());
  EXPECT_THAT(
      res.status().c_message(),
      testing::EndsWith("CREATE PERFETTO TABLE: the following columns are "
                        "declared in the schema, but do not exist: x; and the "
                        "following columns exist, but are not declared: y"));
}

TEST_F(PerfettoSqlConnectionTest, Table_IncorrectSchema_IncorrectType) {
  auto res = connection_->Execute(SqlSource::FromExecuteQuery(
      "CREATE PERFETTO TABLE foo(x INT) AS SELECT '1' as x"));
  ASSERT_FALSE(res.ok());
  EXPECT_THAT(
      res.status().c_message(),
      testing::EndsWith("CREATE PERFETTO TABLE(foo): column 'x' declared as "
                        "LONG in the schema, but STRING found"));
}

TEST_F(PerfettoSqlConnectionTest, Include_Module) {
  connection_->RegisterPackage(
      "foo", CreateTestPackage({
                 {"foo.foo1", "CREATE PERFETTO TABLE foo1 AS SELECT 42 AS x"},
                 {"foo.foo2", "CREATE PERFETTO TABLE foo2 AS SELECT 42 AS x"},
             }));
  connection_->RegisterPackage(
      "bar",
      CreateTestPackage(
          {{"bar.bar", "CREATE PERFETTO TABLE bar AS SELECT 42 AS x "}}));

  auto res_create = connection_->Execute(
      SqlSource::FromExecuteQuery("INCLUDE PERFETTO MODULE foo.*"));
  ASSERT_TRUE(res_create.ok()) << res_create.status().c_message();
  auto* db = connection_->database_for_testing();
  ASSERT_TRUE(db->IsModuleIncluded("foo.foo1"));
  ASSERT_TRUE(db->IsModuleIncluded("foo.foo2"));
  ASSERT_FALSE(db->IsModuleIncluded("bar.bar"));
}

TEST_F(PerfettoSqlConnectionTest, Include_FailingModulePoisons) {
  // A module with a syntactically broken body. The first INCLUDE fails;
  // subsequent INCLUDEs of the same key short-circuit with a poison
  // error rather than re-running the broken body.
  connection_->RegisterPackage(
      "foo", CreateTestPackage({{"foo.bad", "this is not valid sql"}}));

  ASSERT_THAT(connection_->Execute(SqlSource::FromExecuteQuery(
                  "INCLUDE PERFETTO MODULE foo.bad")),
              IsError());
  ASSERT_TRUE(connection_->database_for_testing()->IsModulePoisoned("foo.bad"));

  auto second = connection_->Execute(
      SqlSource::FromExecuteQuery("INCLUDE PERFETTO MODULE foo.bad"));
  ASSERT_THAT(second, IsError());
  EXPECT_THAT(second.status().c_message(),
              testing::HasSubstr("poisoned by earlier failure"));
}

TEST_F(PerfettoSqlConnectionTest, Include_AlreadyIncludedShortCircuits) {
  // A module body whose successful execution has a side-effect (CREATE
  // TABLE). The second INCLUDE must NOT re-run the body — if it did,
  // SQLite would return "table already exists" and the second INCLUDE
  // would fail.
  connection_->RegisterPackage(
      "foo", CreateTestPackage(
                 {{"foo.t", "CREATE PERFETTO TABLE foo AS SELECT 42 AS x"}}));

  ASSERT_OK(connection_->Execute(
      SqlSource::FromExecuteQuery("INCLUDE PERFETTO MODULE foo.t")));
  ASSERT_OK(connection_->Execute(
      SqlSource::FromExecuteQuery("INCLUDE PERFETTO MODULE foo.t")));
}

TEST_F(PerfettoSqlConnectionTest, Include_PoisonPropagatesUpStack) {
  // foo.bad's body is broken; foo.good's body INCLUDEs foo.bad. Including
  // foo.good fails, and BOTH foo.bad AND foo.good should be poisoned —
  // poisoning walks up the stack as include frames are unwound on error.
  connection_->RegisterPackage(
      "foo",
      CreateTestPackage({{"foo.bad", "this is not valid sql"},
                         {"foo.good", "INCLUDE PERFETTO MODULE foo.bad"}}));

  ASSERT_THAT(connection_->Execute(SqlSource::FromExecuteQuery(
                  "INCLUDE PERFETTO MODULE foo.good")),
              IsError());

  auto* db = connection_->database_for_testing();
  ASSERT_TRUE(db->IsModulePoisoned("foo.bad"));
  ASSERT_TRUE(db->IsModulePoisoned("foo.good"));
}

TEST_F(PerfettoSqlConnectionTest,
       Include_PoisonError_Wildcard_HasImmediateTraceback) {
  // Same as above but the retry happens via a wildcard expansion. The
  // wildcard's own statement line should appear in the traceback.
  connection_->RegisterPackage(
      "foo", CreateTestPackage({{"foo.bad", "this is not valid sql"}}));
  ASSERT_THAT(connection_->Execute(SqlSource::FromExecuteQuery(
                  "INCLUDE PERFETTO MODULE foo.bad")),
              IsError());

  auto retry = connection_->Execute(
      SqlSource::FromExecuteQuery("INCLUDE PERFETTO MODULE foo.*"));
  ASSERT_THAT(retry, IsError());
  EXPECT_THAT(retry.status().c_message(),
              testing::HasSubstr("INCLUDE PERFETTO MODULE foo.*"));
  EXPECT_THAT(retry.status().c_message(),
              testing::HasSubstr("poisoned by earlier failure"));
}

TEST_F(PerfettoSqlConnectionTest, Include_CycleDetected) {
  // foo.a includes foo.b, foo.b includes foo.a. Walking the connection's
  // own execution stack catches the re-entry and surfaces a cycle error
  // rather than re-entering |TryClaimInclude| (which would deadlock on its
  // own claim).
  connection_->RegisterPackage("foo",
                               CreateTestPackage({
                                   {"foo.a", "INCLUDE PERFETTO MODULE foo.b"},
                                   {"foo.b", "INCLUDE PERFETTO MODULE foo.a"},
                               }));

  auto res = connection_->Execute(
      SqlSource::FromExecuteQuery("INCLUDE PERFETTO MODULE foo.a"));
  ASSERT_THAT(res, IsError());
  EXPECT_THAT(res.status().c_message(), testing::HasSubstr("cycle detected"));
}

TEST_F(PerfettoSqlConnectionTest, RegisterPackage_FailsAfterModuleIncluded) {
  // Re-registering a package whose module has already been imported is
  // rejected: silently shadowing the imported body would surprise callers
  // that have built on top of the original SQL.
  ASSERT_OK(connection_->RegisterPackage(
      "foo", CreateTestPackage(
                 {{"foo.t", "CREATE PERFETTO TABLE foo AS SELECT 42 AS x"}})));
  ASSERT_OK(connection_->Execute(
      SqlSource::FromExecuteQuery("INCLUDE PERFETTO MODULE foo.t")));

  auto status = connection_->RegisterPackage(
      "foo", CreateTestPackage(
                 {{"foo.t", "CREATE PERFETTO TABLE bar AS SELECT 1 AS x"}}));
  ASSERT_THAT(status, IsError());
  EXPECT_THAT(status.c_message(), testing::HasSubstr("foo.t"));
  EXPECT_THAT(status.c_message(), testing::HasSubstr("already been included"));
}

TEST_F(PerfettoSqlConnectionTest, DelegatingFunction_Error_TargetNotFound) {
  // Test error when target function doesn't exist in registry
  auto res = connection_->Execute(
      SqlSource::FromExecuteQuery("CREATE PERFETTO FUNCTION my_alias() RETURNS "
                                  "INT DELEGATES TO nonexistent_func"));
  ASSERT_FALSE(res.ok());
  EXPECT_THAT(res.status().c_message(),
              testing::HasSubstr(
                  "Target function 'nonexistent_func' not found in registry"));
}

// A RETURNS TABLE function reuses its statement across calls, so an error in
// one call (here an overflow; an interrupt behaves the same) must not stick to
// the statement and fail every later call.
TEST_F(PerfettoSqlConnectionTest, TableFunction_ErrorDoesNotBreakLaterCalls) {
  ASSERT_OK(connection_->Execute(SqlSource::FromExecuteQuery(
      "CREATE PERFETTO FUNCTION f(x LONG) RETURNS TABLE(y LONG) AS "
      "SELECT abs($x) AS y")));

  // abs() of the smallest 64-bit integer overflows.
  ASSERT_THAT(connection_->Execute(SqlSource::FromExecuteQuery(
                  "SELECT * FROM f(-9223372036854775808)")),
              IsError());

  auto res = connection_->ExecuteUntilLastStatement(
      SqlSource::FromExecuteQuery("SELECT y FROM f(-5)"));
  ASSERT_OK(res);
  ASSERT_FALSE(res->stmt.IsDone());
  EXPECT_EQ(sqlite3_column_int64(res->stmt.sqlite_stmt(), 0), 5);
}

// A table still being added to is read as it is at each query, and is
// filtered, made distinct, sorted and limited as a finalized one is.
TEST_F(PerfettoSqlConnectionTest, Dataframe_ReadsATableStillBeingAddedTo) {
  static constexpr auto kSpec = dataframe::CreateTypedDataframeSpec(
      {"id", "k", "v"},
      dataframe::CreateTypedColumnSpec(dataframe::Id{}, dataframe::NonNull{},
                                       dataframe::IdSorted{},
                                       dataframe::NoDuplicates{}),
      dataframe::CreateTypedColumnSpec(dataframe::Int64{}, dataframe::NonNull{},
                                       dataframe::Unsorted{}),
      dataframe::CreateTypedColumnSpec(dataframe::Int64{}, dataframe::NonNull{},
                                       dataframe::Unsorted{}));
  dataframe::Dataframe df =
      dataframe::Dataframe::CreateFromTypedSpec(kSpec, &pool_);
  for (auto [k, v] : std::vector<std::pair<int64_t, int64_t>>{
           {1, 10}, {2, 30}, {2, 20}, {3, 40}}) {
    df.InsertUnchecked(kSpec, std::monostate{}, k, v);
  }
  PerfettoSqlConnection::Initializer init;
  init.static_tables.push_back({&df, "t"});
  connection_->Initialize(std::move(init));

  auto rows = [&](const std::string& sql) {
    auto result = connection_->ExecuteUntilLastStatement(
        SqlSource::FromExecuteQuery(sql));
    EXPECT_TRUE(result.ok()) << result.status().c_message();
    std::vector<std::string> out;
    for (; result.ok() && !result->stmt.IsDone(); result->stmt.Step()) {
      sqlite3_stmt* stmt = result->stmt.sqlite_stmt();
      std::string row;
      for (int i = 0; i < sqlite3_column_count(stmt); ++i) {
        row += (i ? "," : "") + std::to_string(sqlite3_column_int64(stmt, i));
      }
      out.push_back(row);
    }
    return out;
  };
  EXPECT_THAT(rows("SELECT k, v FROM t WHERE k >= 2 ORDER BY v DESC LIMIT 2"),
              testing::ElementsAre("3,40", "2,30"));
  EXPECT_THAT(rows("SELECT DISTINCT k FROM t ORDER BY k"),
              testing::ElementsAre("1", "2", "3"));

  df.InsertUnchecked(kSpec, std::monostate{}, int64_t{4}, int64_t{50});
  EXPECT_THAT(rows("SELECT k, v FROM t WHERE k >= 2 ORDER BY v DESC LIMIT 2"),
              testing::ElementsAre("4,50", "3,40"));
  EXPECT_THAT(rows("SELECT count(*) FROM t WHERE k = 2"),
              testing::ElementsAre("2"));
}

// A sort can serve some batches where they are held, where the id column is
// a sequence, and copy others, where it is stored: every cell is read as its
// batch stores it.
TEST_F(PerfettoSqlConnectionTest,
       Dataframe_ReadsSortedBatchesStoredDifferently) {
  static constexpr auto kSpec = dataframe::CreateTypedDataframeSpec(
      {"id", "v"},
      dataframe::CreateTypedColumnSpec(dataframe::Id{}, dataframe::NonNull{},
                                       dataframe::IdSorted{},
                                       dataframe::NoDuplicates{}),
      dataframe::CreateTypedColumnSpec(dataframe::Int64{}, dataframe::NonNull{},
                                       dataframe::Unsorted{}));
  dataframe::Dataframe df =
      dataframe::Dataframe::CreateFromTypedSpec(kSpec, &pool_);
  constexpr int64_t kWindow = 2048;
  for (int64_t i = 0; i < 3 * kWindow; ++i) {
    int64_t w = i / kWindow;
    int64_t v =
        w == 1 ? i - kWindow : kWindow + 2 * (i % kWindow) + (w == 2 ? 1 : 0);
    df.InsertUnchecked(kSpec, std::monostate{}, v);
  }
  df.Finalize();
  PerfettoSqlConnection::Initializer init;
  init.static_tables.push_back({&df, "t"});
  connection_->Initialize(std::move(init));

  auto result = connection_->ExecuteUntilLastStatement(
      SqlSource::FromExecuteQuery("SELECT id FROM t ORDER BY v LIMIT 6000"));
  ASSERT_TRUE(result.ok()) << result.status().c_message();
  std::vector<int64_t> ids;
  for (; !result->stmt.IsDone(); result->stmt.Step()) {
    ids.push_back(sqlite3_column_int64(result->stmt.sqlite_stmt(), 0));
  }
  std::vector<int64_t> expected;
  for (int64_t i = kWindow; i < 2 * kWindow; ++i) {
    expected.push_back(i);
  }
  for (int64_t i = 0; expected.size() < 6000; ++i) {
    expected.push_back(i);
    expected.push_back(2 * kWindow + i);
  }
  EXPECT_EQ(ids, expected);
}

TEST(SqlModulesTest, IsPackagePrefixOf) {
  // Exact match
  EXPECT_TRUE(sql_modules::IsPackagePrefixOf("foo", "foo"));
  EXPECT_TRUE(sql_modules::IsPackagePrefixOf("foo.bar", "foo.bar"));

  // Proper prefix (followed by dot)
  EXPECT_TRUE(sql_modules::IsPackagePrefixOf("foo", "foo.bar"));
  EXPECT_TRUE(sql_modules::IsPackagePrefixOf("foo.bar", "foo.bar.baz"));

  // Not a prefix (no dot separator)
  EXPECT_FALSE(sql_modules::IsPackagePrefixOf("foo", "foobar"));
  EXPECT_FALSE(sql_modules::IsPackagePrefixOf("foo.bar", "foo.barbaz"));

  // Prefix longer than string
  EXPECT_FALSE(sql_modules::IsPackagePrefixOf("foo.bar", "foo"));
  EXPECT_FALSE(sql_modules::IsPackagePrefixOf("foo.bar.baz", "foo.bar"));
}

TEST_F(PerfettoSqlConnectionTest, FindPackageForModule_MultiLevel) {
  // Register a multi-level package
  connection_->RegisterPackage(
      "foo.bar",
      CreateTestPackage(
          {{"foo.bar.baz", "CREATE PERFETTO TABLE t AS SELECT 1 AS x"}}));

  // FindPackageForModule should find it
  EXPECT_NE(connection_->FindPackageForModule("foo.bar.baz"), nullptr);
  EXPECT_NE(connection_->FindPackageForModule("foo.bar.baz.qux"), nullptr);

  // But not for unrelated modules
  EXPECT_EQ(connection_->FindPackageForModule("foo.other"), nullptr);
  EXPECT_EQ(connection_->FindPackageForModule("other.bar"), nullptr);
}

// ExecuteNextStatement tests. These simulate the caller-side cursor loop:
// pass the full SQL each time, substr'd at the offset from the previous call.

TEST_F(PerfettoSqlConnectionTest, NextStatement_EveryResultSetReturned) {
  std::string sql = "SELECT 1; SELECT 2";
  auto src = SqlSource::FromExecuteQuery(sql);
  auto size = static_cast<uint32_t>(sql.size());

  uint32_t end = 0;
  auto res = connection_->ExecuteNextStatement(src.Substr(0, size), &end);
  ASSERT_TRUE(res.ok()) << res.status().c_message();
  ASSERT_TRUE(res->has_value());
  ASSERT_FALSE((*res)->stmt.IsDone());
  ASSERT_EQ(sqlite3_column_int64((*res)->stmt.sqlite_stmt(), 0), 1);
  ASSERT_FALSE((*res)->stmt.Step());
  ASSERT_EQ((*res)->stats.statement_count, 1u);
  ASSERT_GT(end, 0u);
  ASSERT_LT(end, size);

  uint32_t start = end;
  end = 0;
  res =
      connection_->ExecuteNextStatement(src.Substr(start, size - start), &end);
  ASSERT_TRUE(res.ok()) << res.status().c_message();
  ASSERT_TRUE(res->has_value());
  ASSERT_FALSE((*res)->stmt.IsDone());
  ASSERT_EQ(sqlite3_column_int64((*res)->stmt.sqlite_stmt(), 0), 2);
  ASSERT_FALSE((*res)->stmt.Step());
  ASSERT_EQ(start + end, size);

  res =
      connection_->ExecuteNextStatement(SqlSource::FromExecuteQuery(""), &end);
  ASSERT_TRUE(res.ok()) << res.status().c_message();
  ASSERT_FALSE(res->has_value());
  ASSERT_EQ(end, 0u);
}

TEST_F(PerfettoSqlConnectionTest, NextStatement_CommentsOnly) {
  std::string sql = "-- comment\n/* another */";
  uint32_t end = 0;
  auto res =
      connection_->ExecuteNextStatement(SqlSource::FromExecuteQuery(sql), &end);
  ASSERT_TRUE(res.ok()) << res.status().c_message();
  ASSERT_FALSE(res->has_value());
  ASSERT_EQ(end, static_cast<uint32_t>(sql.size()));
}

TEST_F(PerfettoSqlConnectionTest, NextStatement_ErrorInLaterStatement) {
  std::string sql = "SELECT 1; SELECT * FROM not_a_table";
  auto src = SqlSource::FromExecuteQuery(sql);
  auto size = static_cast<uint32_t>(sql.size());

  uint32_t end = 0;
  auto res = connection_->ExecuteNextStatement(src.Substr(0, size), &end);
  ASSERT_TRUE(res.ok()) << res.status().c_message();
  ASSERT_TRUE(res->has_value());
  ASSERT_EQ(sqlite3_column_int64((*res)->stmt.sqlite_stmt(), 0), 1);

  // The second statement fails to prepare; |end| must be left untouched.
  uint32_t start = end;
  end = 0xdeadbeef;
  res =
      connection_->ExecuteNextStatement(src.Substr(start, size - start), &end);
  ASSERT_THAT(res, IsError());
  ASSERT_EQ(end, 0xdeadbeef);

  // The connection must remain usable after the mid-loop error.
  end = 0;
  res = connection_->ExecuteNextStatement(
      SqlSource::FromExecuteQuery("SELECT 3"), &end);
  ASSERT_TRUE(res.ok()) << res.status().c_message();
  ASSERT_TRUE(res->has_value());
  ASSERT_EQ(sqlite3_column_int64((*res)->stmt.sqlite_stmt(), 0), 3);
}

TEST_F(PerfettoSqlConnectionTest, NextStatement_TrailingSemicolon) {
  std::string sql = "SELECT 1;";
  auto src = SqlSource::FromExecuteQuery(sql);
  auto size = static_cast<uint32_t>(sql.size());

  uint32_t end = 0;
  auto res = connection_->ExecuteNextStatement(src.Substr(0, size), &end);
  ASSERT_TRUE(res.ok()) << res.status().c_message();
  ASSERT_TRUE(res->has_value());
  ASSERT_EQ(sqlite3_column_int64((*res)->stmt.sqlite_stmt(), 0), 1);

  // The leftover tail (";" or "") must report exhaustion, not loop or error.
  uint32_t start = end;
  end = 0;
  res =
      connection_->ExecuteNextStatement(src.Substr(start, size - start), &end);
  ASSERT_TRUE(res.ok()) << res.status().c_message();
  ASSERT_FALSE(res->has_value());
  ASSERT_EQ(start + end, size);
}

TEST_F(PerfettoSqlConnectionTest, NextStatement_ZeroRowResultSet) {
  std::string sql = "SELECT 1 AS a WHERE 0";
  uint32_t end = 0;
  auto res =
      connection_->ExecuteNextStatement(SqlSource::FromExecuteQuery(sql), &end);
  ASSERT_TRUE(res.ok()) << res.status().c_message();

  // Zero rows is still a result set: the statement must be returned (not
  // classified as no-statement) with its column intact.
  ASSERT_TRUE(res->has_value());
  ASSERT_TRUE((*res)->stmt.IsDone());
  ASSERT_EQ((*res)->stats.column_count, 1u);
  ASSERT_EQ(end, static_cast<uint32_t>(sql.size()));
}

TEST_F(PerfettoSqlConnectionTest, NextStatement_TrailingDummyStatement) {
  std::string sql = "SELECT 1; CREATE PERFETTO TABLE u AS SELECT 2 AS x";
  auto src = SqlSource::FromExecuteQuery(sql);
  auto size = static_cast<uint32_t>(sql.size());

  uint32_t end = 0;
  auto res = connection_->ExecuteNextStatement(src.Substr(0, size), &end);
  ASSERT_TRUE(res.ok()) << res.status().c_message();
  ASSERT_TRUE(res->has_value());
  ASSERT_EQ(sqlite3_column_int64((*res)->stmt.sqlite_stmt(), 0), 1);

  // The trailing transpiled statement executes via a dummy: it must not leak
  // the dummy's phantom column.
  uint32_t start = end;
  end = 0;
  res =
      connection_->ExecuteNextStatement(src.Substr(start, size - start), &end);
  ASSERT_TRUE(res.ok()) << res.status().c_message();
  ASSERT_TRUE(res->has_value());
  ASSERT_TRUE((*res)->stmt.IsDone());
  ASSERT_EQ((*res)->stats.column_count, 0u);
  ASSERT_EQ(start + end, size);

  uint32_t unused = 0;
  res = connection_->ExecuteNextStatement(
      SqlSource::FromExecuteQuery("SELECT x FROM u"), &unused);
  ASSERT_TRUE(res.ok()) << res.status().c_message();
  ASSERT_TRUE(res->has_value());
  ASSERT_EQ(sqlite3_column_int64((*res)->stmt.sqlite_stmt(), 0), 2);
}

// An interrupt stops each statement of an interruptible execution before it
// starts, however short it is. The same SQL runs normally when the execution
// is not interruptible, as for trace processor's own SQL.
TEST_F(PerfettoSqlConnectionTest, Interrupt_StopsOnlyInterruptibleExecutions) {
  if (!sqlite::db::kHasProgressHandler) {
    GTEST_SKIP() << kInterruptNeedsProgressHandler;
  }
  connection_->Interrupt();

  auto plain = connection_->Execute(SqlSource::FromExecuteQuery("SELECT 1"));
  ASSERT_TRUE(plain.ok()) << plain.status().c_message();

  auto interruptible = connection_->ExecuteUntilLastStatement(
      SqlSource::FromExecuteQuery("SELECT 1"), /*interruptible=*/true);
  ASSERT_THAT(interruptible, IsError());
  EXPECT_THAT(interruptible.status().c_message(),
              testing::HasSubstr("interrupted"));
}

// test_interrupt(): interrupts the connection which runs it. It returns no
// value, so a module can call it with a plain SELECT.
struct TestInterrupt : public sqlite::Function<TestInterrupt> {
  static constexpr char kName[] = "test_interrupt";
  static constexpr int kArgCount = 0;

  using UserData = PerfettoSqlConnection;
  static void Step(sqlite3_context* ctx, int, sqlite3_value**) {
    GetUserData(ctx)->Interrupt();
    return sqlite::utils::ReturnVoidFromFunction(ctx);
  }
};

// Makes the module foo.bar available on |connection|. Its first statement
// interrupts the connection, and its second runs long enough for the progress
// handler to check the interrupt.
base::Status RegisterInterruptingModule(PerfettoSqlConnection* connection) {
  RETURN_IF_ERROR(connection->RegisterFunction<TestInterrupt>(connection));
  return connection->RegisterPackage(
      "foo", CreateTestPackage(
                 {{"foo.bar",
                   "SELECT test_interrupt(); "
                   "CREATE PERFETTO TABLE t AS WITH RECURSIVE c(x) AS ("
                   "SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 100000) "
                   "SELECT x FROM c"}}));
}

// An interrupt arriving while an INCLUDE runs lets it finish, so that its
// module isn't left poisoned. The query is stopped right after it.
TEST_F(PerfettoSqlConnectionTest, Interrupt_LetsRunningIncludeFinish) {
  if (!sqlite::db::kHasProgressHandler) {
    GTEST_SKIP() << kInterruptNeedsProgressHandler;
  }
  ASSERT_OK(RegisterInterruptingModule(connection_.get()));

  auto res = connection_->ExecuteUntilLastStatement(
      SqlSource::FromExecuteQuery("INCLUDE PERFETTO MODULE foo.bar; SELECT 1"),
      /*interruptible=*/true);
  ASSERT_THAT(res, IsError());
  EXPECT_THAT(res.status().c_message(), testing::HasSubstr("interrupted"));

  connection_->ClearInterrupt();
  ASSERT_OK(connection_->Execute(
      SqlSource::FromExecuteQuery("INCLUDE PERFETTO MODULE foo.bar")));
  auto count = connection_->ExecuteUntilLastStatement(
      SqlSource::FromExecuteQuery("SELECT COUNT(*) FROM t"));
  ASSERT_OK(count);
  EXPECT_EQ(sqlite::column::Int64(count->stmt.sqlite_stmt(), 0), 100000);
}

// With SetInterruptIncludes(true), as for BigTrace, an interrupt stops a
// running INCLUDE halfway, which leaves its module poisoned.
TEST_F(PerfettoSqlConnectionTest,
       Interrupt_StopsRunningIncludeWithInterruptIncludes) {
  if (!sqlite::db::kHasProgressHandler) {
    GTEST_SKIP() << kInterruptNeedsProgressHandler;
  }
  connection_->SetInterruptIncludes(true);
  ASSERT_OK(RegisterInterruptingModule(connection_.get()));

  auto res = connection_->ExecuteUntilLastStatement(
      SqlSource::FromExecuteQuery("INCLUDE PERFETTO MODULE foo.bar; SELECT 1"),
      /*interruptible=*/true);
  ASSERT_THAT(res, IsError());
  EXPECT_THAT(res.status().c_message(), testing::HasSubstr("interrupted"));

  connection_->ClearInterrupt();
  auto again = connection_->Execute(
      SqlSource::FromExecuteQuery("INCLUDE PERFETTO MODULE foo.bar"));
  ASSERT_THAT(again, IsError());
  EXPECT_THAT(again.status().c_message(), testing::HasSubstr("poisoned"));
}

TEST_F(PerfettoSqlConnectionTest, PipelinePragmaIncludeChangesCaller) {
  ASSERT_OK(connection_->RegisterPackage(
      "foo", CreateTestPackage(
                 {{"foo.enable",
                   "PERFETTO PRAGMA pipelines = 1; "
                   "CREATE PERFETTO TABLE enabled AS FROM (SELECT 1 AS x)"},
                  {"foo.disable", "PERFETTO PRAGMA pipelines = 0"}})));
  auto res = connection_->Execute(SqlSource::FromExecuteQuery(
      "INCLUDE PERFETTO MODULE foo.enable; FROM (SELECT 1 AS x)"));
  ASSERT_TRUE(res.ok()) << res.status().c_message();
  res = connection_->Execute(SqlSource::FromExecuteQuery(
      "INCLUDE PERFETTO MODULE foo.disable; FROM (SELECT 1 AS x)"));
  ASSERT_FALSE(res.ok());
  EXPECT_THAT(res.status().message(),
              testing::HasSubstr("Pipelines are not enabled"));
}

TEST_F(PerfettoSqlConnectionTest, PipelinePragmaBuiltinExemption) {
  auto package = CreateTestPackage(
      {{"foo.pipeline",
        "PERFETTO PRAGMA pipelines = 0; "
        "CREATE PERFETTO TABLE builtin AS FROM (SELECT 1 AS x)"}});
  package.builtin = true;
  ASSERT_OK(connection_->RegisterPackage("foo", std::move(package)));
  auto res = connection_->Execute(SqlSource::FromExecuteQuery(
      "INCLUDE PERFETTO MODULE foo.*; FROM (SELECT 1 AS x)"));
  ASSERT_FALSE(res.ok());
  EXPECT_TRUE(
      connection_->database_for_testing()->IsModuleIncluded("foo.pipeline"));
  EXPECT_THAT(res.status().message(),
              testing::HasSubstr("Pipelines are not enabled"));
}

class PerfettoSqlConnectionPipelineTest : public PerfettoSqlConnectionTest {
 protected:
  void SetUp() override {
    auto res = connection_->Execute(SqlSource::FromExecuteQuery(R"(
      PERFETTO PRAGMA pipelines = 1;
      CREATE TABLE tree(id INTEGER, parent_id INTEGER, self INTEGER,
                        name TEXT);
      INSERT INTO tree VALUES
        (0, NULL, 10, 'root'), (1, 0, 20, 'a'), (2, 0, 30, NULL),
        (3, 1, 40, 'c');
    )"));
    ASSERT_TRUE(res.ok()) << res.status().c_message();
  }

  // Runs `sql` and returns the rows of the last statement as text, sorted
  // unless the order they came in is wanted.
  base::StatusOr<std::vector<std::string>> Rows(const std::string& sql,
                                                bool in_order = false) {
    auto res = connection_->ExecuteUntilLastStatement(
        SqlSource::FromExecuteQuery(sql));
    RETURN_IF_ERROR(res.status());
    std::vector<std::string> rows;
    sqlite3_stmt* stmt = res->stmt.sqlite_stmt();
    for (bool more = !res->stmt.IsDone(); more; more = res->stmt.Step()) {
      std::string row;
      for (int i = 0; i < sqlite3_column_count(stmt); ++i) {
        const auto* text =
            reinterpret_cast<const char*>(sqlite3_column_text(stmt, i));
        row += (i ? "," : "") + std::string(text ? text : "NULL");
      }
      rows.push_back(std::move(row));
    }
    RETURN_IF_ERROR(res->stmt.status());
    if (!in_order) {
      std::sort(rows.begin(), rows.end());
    }
    return rows;
  }

  // The SQL a pipeline statement is prepared as.
  std::string PipelineSql(const std::string& pipeline) {
    auto res = connection_->ExecuteUntilLastStatement(
        SqlSource::FromExecuteQuery(pipeline));
    if (!res.ok()) {
      PERFETTO_FATAL("%s", res.status().c_message());
    }
    return res->stmt.sql();
  }

  // The FROM clause of `sql`, from its leading space.
  static std::string From(const std::string& sql) {
    return sql.substr(sql.find(" FROM "));
  }

  std::vector<std::string> ColumnNames(const std::string& sql) {
    auto res = connection_->ExecuteUntilLastStatement(
        SqlSource::FromExecuteQuery(sql));
    PERFETTO_CHECK(res.ok());
    std::vector<std::string> names;
    for (uint32_t i = 0; i < res->stats.column_count; ++i) {
      names.push_back(
          sqlite3_column_name(res->stmt.sqlite_stmt(), static_cast<int>(i)));
    }
    return names;
  }
};

TEST_F(PerfettoSqlConnectionPipelineTest, StartsFromSqlWithCtes) {
  auto rows = Rows(R"(
    FROM (
      WITH nodes AS (SELECT id, parent_id, self FROM tree)
      SELECT * FROM nodes
    )
    |> TREE ACCUMULATE UP SUM(self) AS total
  )");
  ASSERT_TRUE(rows.ok()) << rows.status().c_message();
  EXPECT_THAT(*rows, testing::ElementsAre("0,NULL,10,100", "1,0,20,60",
                                          "2,0,30,30", "3,1,40,40"));
}

// A table has the same columns however a pipeline reads it: directly as a
// dataframe, or through SQL, as SQLite's own `SELECT *` shows it. Its hidden
// `_auto_id` is left out either way.
TEST_F(PerfettoSqlConnectionPipelineTest, SourcesAgreeOnColumnNames) {
  ASSERT_TRUE(connection_
                  ->Execute(SqlSource::FromExecuteQuery(R"(
    CREATE PERFETTO TABLE spans AS SELECT 0 AS ts, 10 AS dur, 'a' AS name;
    CREATE PERFETTO VIEW spans_view AS SELECT * FROM spans;
  )"))
                  .ok());
  std::vector<std::string> expected = {"ts", "dur", "name"};
  EXPECT_EQ(ColumnNames("SELECT * FROM spans"), expected);
  EXPECT_EQ(ColumnNames("FROM spans"), expected);
  EXPECT_EQ(ColumnNames("FROM (SELECT * FROM spans)"), expected);
  EXPECT_EQ(ColumnNames("FROM spans_view"), expected);
}

// A source's columns need valid names, but a pipeline can give its own
// columns any name, which must reach SQLite intact.
TEST_F(PerfettoSqlConnectionPipelineTest, OutputNamesAreQuoted) {
  const char* kSql =
      R"(FROM (SELECT 1 AS x, 2 AS y) |> SELECT x AS "", y AS "a""b")";
  EXPECT_THAT(ColumnNames(kSql), testing::ElementsAre("", "a\"b"));
  auto rows = Rows(kSql);
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows, testing::ElementsAre("1,2"));
}

// Replacing a table mid-read must not affect a running pipeline.
TEST_F(PerfettoSqlConnectionPipelineTest, AReadTableCanBeReplaced) {
  ASSERT_TRUE(connection_
                  ->Execute(SqlSource::FromExecuteQuery(
                      "CREATE PERFETTO TABLE df AS SELECT * FROM tree"))
                  .ok());
  auto res = connection_->ExecuteUntilLastStatement(SqlSource::FromExecuteQuery(
      "FROM df |> TREE ACCUMULATE UP SUM(self) AS total"));
  ASSERT_TRUE(res.ok()) << res.status().c_message();
  ASSERT_FALSE(res->stmt.IsDone());

  auto replace = connection_->Execute(SqlSource::FromExecuteQuery(
      "CREATE OR REPLACE PERFETTO TABLE df AS SELECT 1 AS id"));
  ASSERT_TRUE(replace.ok()) << replace.status().c_message();

  uint32_t rows = 1;
  while (res->stmt.Step()) {
    ++rows;
  }
  ASSERT_TRUE(res->stmt.status().ok()) << res->stmt.status().c_message();
  EXPECT_EQ(rows, 4u);
}

TEST_F(PerfettoSqlConnectionPipelineTest,
       DifferentSchemasAndConcurrentStatements) {
  auto first =
      connection_->ExecuteUntilLastStatement(SqlSource::FromExecuteQuery(
          "FROM tree |> TREE ACCUMULATE UP SUM(self) AS total"));
  ASSERT_TRUE(first.ok()) << first.status().message();
  auto second = connection_->ExecuteUntilLastStatement(
      SqlSource::FromExecuteQuery("FROM (SELECT name FROM tree)"));
  ASSERT_TRUE(second.ok()) << second.status().message();
  EXPECT_EQ(first->stats.column_count, 5u);
  EXPECT_EQ(second->stats.column_count, 1u);
  uint32_t rows = 1;
  while (first->stmt.Step())
    ++rows;
  EXPECT_EQ(rows, 4u);
  EXPECT_TRUE(first->stmt.status().ok());
  rows = 1;
  while (second->stmt.Step())
    ++rows;
  EXPECT_EQ(rows, 4u);
  EXPECT_TRUE(second->stmt.status().ok());
  // The schema changed after preparing the first statement. Resetting and
  // rerunning it loads the pipeline again from its plan.
  ASSERT_EQ(sqlite3_reset(first->stmt.sqlite_stmt()), SQLITE_OK);
  rows = 0;
  while (first->stmt.Step())
    ++rows;
  EXPECT_EQ(rows, 4u);
  EXPECT_TRUE(first->stmt.status().ok());
}

// SQL holding a pipeline's plan can be stored and run later, against the
// tables as they are by then.
TEST_F(PerfettoSqlConnectionPipelineTest, StoredPipelinesRunLater) {
  std::string sql = PipelineSql(
      "FROM tree |> TREE ACCUMULATE UP SUM(self) AS total |> SELECT id, total");
  ASSERT_TRUE(Rows("CREATE VIEW totals AS " + sql).ok());
  auto rows = Rows("SELECT id, total FROM totals");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows, testing::ElementsAre("0,100", "1,60", "2,30", "3,40"));

  ASSERT_TRUE(Rows("DELETE FROM tree WHERE id = 3").ok());
  rows = Rows("SELECT id, total FROM totals");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows, testing::ElementsAre("0,60", "1,20", "2,30"));
}

TEST_F(PerfettoSqlConnectionPipelineTest, BadPlans) {
  auto rows = Rows("SELECT c0 FROM __intrinsic_pipeline('FROM tree')");
  EXPECT_THAT(rows.status().message(), testing::HasSubstr("expected a plan"));
  rows = Rows("SELECT c0 FROM __intrinsic_pipeline(X'00')");
  EXPECT_THAT(rows.status().message(), testing::HasSubstr("malformed plan"));
  rows = Rows("SELECT c1" + From(PipelineSql("FROM (SELECT 1 AS x)")));
  EXPECT_THAT(rows.status().message(), testing::HasSubstr("no such column"));
}

// Anyone can write SQL running a plan, so the dataframes it is passed are
// checked.
TEST_F(PerfettoSqlConnectionPipelineTest, BadDataframeArgs) {
  std::string sql = PipelineSql("FROM (SELECT 1 AS x)");
  size_t start = sql.find("X'");
  std::string plan = sql.substr(start, sql.find('\'', start + 2) + 1 - start);
  auto run = [&](const std::string& args) {
    return Rows("SELECT c0 FROM __intrinsic_pipeline(" + plan + args + ")")
        .status();
  };
  EXPECT_THAT(run("").message(), testing::HasSubstr("no dataframe argument 0"));
  EXPECT_THAT(run(", 1").message(), testing::HasSubstr("expected dataframes"));
  EXPECT_THAT(run(", __intrinsic_dataframes(1)").message(),
              testing::HasSubstr("expected dataframes"));
  EXPECT_THAT(run(", __intrinsic_dataframes((SELECT "
                  "__intrinsic_dataframe_agg('y', 1)))")
                  .message(),
              testing::HasSubstr("dataframe argument 0 has no column 'x'"));
  EXPECT_THAT(run(", __intrinsic_dataframes("
                  "(SELECT __intrinsic_dataframe_agg('x,y', 1)))")
                  .message(),
              testing::HasSubstr("expected 2 values, not 1"));
  EXPECT_THAT(run(R"(, __intrinsic_dataframes(
                (SELECT __intrinsic_dataframe_agg('x', v)
                 FROM (SELECT 1 AS v UNION ALL SELECT 'a'))))")
                  .message(),
              testing::HasSubstr("column 'x' was inferred to be"));
  EXPECT_THAT(run(", __intrinsic_dataframes("
                  "(SELECT __intrinsic_dataframe_agg('x', X'00')))")
                  .message(),
              testing::HasSubstr("holds a blob"));
  auto rows = Rows(
      "SELECT c0 FROM __intrinsic_pipeline(" + plan +
      ", __intrinsic_dataframes((SELECT __intrinsic_dataframe_agg('x', 7))))");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows, testing::ElementsAre("7"));
  // A relation with no rows is passed as NULL.
  EXPECT_TRUE(run(", __intrinsic_dataframes(NULL)").ok());
}

// A cursor keeps the dataframes it loaded, so SQL passing it others later
// cannot free them from under it.
TEST_F(PerfettoSqlConnectionPipelineTest, NewDataframeArgsAreSafe) {
  std::string sql = PipelineSql("FROM (SELECT 1 AS x)");
  size_t start = sql.find("X'");
  std::string plan = sql.substr(start, sql.find('\'', start + 2) + 1 - start);
  auto rows =
      Rows("SELECT v, (SELECT c0 FROM __intrinsic_pipeline(" + plan +
           ", __intrinsic_dataframes((SELECT __intrinsic_dataframe_agg('x', y)"
           " FROM (SELECT v AS y)))))"
           " FROM (SELECT 1 AS v UNION ALL SELECT 2 UNION ALL SELECT 3)");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_EQ(rows->size(), 3u);
}

// Nulls agree with each other, as under GROUP BY.
TEST_F(PerfettoSqlConnectionPipelineTest, IntervalIntersectionPerAnyType) {
  ASSERT_TRUE(Rows(R"(
    CREATE TABLE a(ts INTEGER, dur INTEGER, name TEXT, n INTEGER);
    CREATE TABLE b(ts INTEGER, dur INTEGER, name TEXT, n INTEGER);
    INSERT INTO a VALUES (0, 10, 'x', 1), (0, 10, 'y', 2), (0, 10, NULL, 3);
    INSERT INTO b VALUES (5, 10, 'x', 1), (5, 10, NULL, 2), (5, 10, 'z', 3);
  )")
                  .ok());
  auto rows = Rows(R"(
    INTERVAL INTERSECTION OF (a AS a, b AS b) PER name
    |> SELECT ts, dur, name
  )");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows, testing::ElementsAre("5,5,NULL", "5,5,x"));

  // A bare ts, dur or key is the region's, and an operand's other columns
  // are found by their bare names too. So a star, or no stage at all, gives
  // the region and what each operand carries, without the operands' own ts
  // and dur.
  const std::string kIntersection =
      "INTERVAL INTERSECTION OF ("
      "(SELECT ts, dur, name, n AS a_n FROM a) AS a, b AS b) PER name ";
  for (const char* stage : {"", "|> SELECT *"}) {
    SCOPED_TRACE(stage);
    EXPECT_THAT(ColumnNames(kIntersection + stage),
                testing::ElementsAre("ts", "dur", "name", "a_n", "n"));
    rows = Rows(kIntersection + stage);
    ASSERT_TRUE(rows.ok()) << rows.status().message();
    EXPECT_THAT(*rows, testing::ElementsAre("5,5,NULL,3,2", "5,5,x,1,1"));
  }
  rows = Rows(kIntersection + "|> SELECT a_n, n, a.ts, b.ts AS b_ts");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows, testing::ElementsAre("1,1,0,5", "3,2,0,5"));
  // A new alias covers those same columns, so its ts is the region's.
  rows = Rows(kIntersection + "|> AS u |> SELECT u.ts, u.a_n");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows, testing::ElementsAre("5,1", "5,3"));
  // Two operands with a column of one name make that name ambiguous.
  EXPECT_THAT(Rows("INTERVAL INTERSECTION OF (a AS a, b AS b) PER name "
                   "|> SELECT n")
                  .status()
                  .message(),
              testing::HasSubstr("column 'n' is ambiguous"));

  // A key that holds strings in one operand and numbers in another is an
  // error when the plan is lowered.
  EXPECT_THAT(Rows(R"(
    INTERVAL INTERSECTION OF (
      a AS a, (SELECT ts, dur, n AS name FROM b) AS b
    ) PER name
  )")
                  .status()
                  .message(),
              testing::HasSubstr("holds strings in one input and numbers"));
}

TEST_F(PerfettoSqlConnectionPipelineTest, IntervalFlatten) {
  ASSERT_TRUE(Rows(R"(
    CREATE TABLE spans(ts INTEGER, dur INTEGER, cpu INTEGER, weight INTEGER);
    INSERT INTO spans VALUES
      (0, 10, 1, 5), (5, 10, 1, NULL), (15, 5, 1, 2), (7, 0, 1, 1),
      (30, 5, 2, 4), (40, 5, NULL, 1), (NULL, 5, 1, 1);
  )")
                  .ok());
  // Overlaps are cut at every boundary; a point makes an instant counting the
  // rows spanning it; rows which only meet stay apart; nulls sum to nothing.
  auto rows = Rows(R"(
    FROM spans
    |> INTERVAL FLATTEN PER cpu
       AGGREGATE COUNT(*) AS n, SUM(weight) AS w
  )");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows,
              testing::ElementsAre("0,5,1,1,5", "10,5,1,1,NULL", "15,5,1,1,2",
                                   "30,5,2,1,4", "40,5,NULL,1,1", "5,2,1,2,5",
                                   "7,0,1,3,6", "7,3,1,2,5"));

  // Input order doesn't matter.
  for (const char* order : {"ts", "ts DESC"}) {
    rows = Rows(base::StackString<256>(R"(
      FROM (SELECT * FROM spans ORDER BY %s)
      |> INTERVAL FLATTEN PER cpu
         AGGREGATE COUNT(*) AS n, SUM(weight) AS w
    )",
                                       order)
                    .ToStdString());
    ASSERT_TRUE(rows.ok()) << rows.status().message();
    EXPECT_THAT(*rows,
                testing::ElementsAre("0,5,1,1,5", "10,5,1,1,NULL", "15,5,1,1,2",
                                     "30,5,2,1,4", "40,5,NULL,1,1", "5,2,1,2,5",
                                     "7,0,1,3,6", "7,3,1,2,5"));
  }

  // Segments never overlap, so flattening again keeps each.
  rows = Rows(R"(
    FROM (SELECT * FROM spans WHERE dur > 0)
    |> INTERVAL FLATTEN PER cpu AGGREGATE COUNT(*) AS n
    |> INTERVAL FLATTEN PER cpu AGGREGATE COUNT(*) AS m, SUM(n) AS n
  )");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows,
              testing::ElementsAre("0,5,1,1,1", "10,5,1,1,1", "15,5,1,1,1",
                                   "30,5,2,1,1", "40,5,NULL,1,1", "5,5,1,1,2"));

  // Aliases can repeat a logical key, which is grouped by and output once.
  // Grouping by (a, b) cannot be reused when the next stage groups by a.
  rows = Rows(R"(
    FROM (SELECT 0 AS ts, 10 AS dur, 1 AS a, 1 AS b
          UNION ALL SELECT 0, 10, 1, 2)
    |> INTERVAL FLATTEN PER a, b AGGREGATE COUNT(*) AS n
    |> SELECT ts, dur, a AS x, a AS y, n
    |> INTERVAL FLATTEN PER x, y AGGREGATE SUM(n) AS n
  )");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows, testing::ElementsAre("0,10,1,2"));

  // Check accumulation, removal, instant/live combination and endpoint
  // arithmetic. Each case must fail rather than wrapping a signed integer.
  for (const char* values : {
           "(0, 2, 9223372036854775807), (0, 2, 1)",
           "(0, 2, -9223372036854775808), (0, 2, -1)",
           "(0, 1, -1), (0, 2, 9223372036854775807), (0, 2, 1)",
           "(0, 1, 1), (0, 2, -9223372036854775808), (0, 2, -1)",
           "(0, 1, -9223372036854775808), (0, 2, 9223372036854775807), "
           "(0, 2, 1)",
           "(0, 2, 9223372036854775807), (1, 0, 1)",
           "(9223372036854775807, 1, 0)",
       }) {
    SCOPED_TRACE(values);
    auto result =
        Rows(std::string("FROM (WITH v(ts, dur, weight) AS (VALUES ") + values +
             ") SELECT ts, dur, weight FROM v) "
             "|> INTERVAL FLATTEN AGGREGATE SUM(weight) AS w");
    ASSERT_FALSE(result.ok());
    EXPECT_THAT(result.status().message(), testing::HasSubstr("overflow"));
  }
  // The limits themselves are valid, including subtracting the minimum value
  // when its interval ends, and intervals and points at the maximum timestamp.
  rows = Rows(R"(
    FROM (SELECT 0 AS ts, 1 AS dur, -9223372036854775808 AS weight
          UNION ALL SELECT 1, 1, 9223372036854775807
          UNION ALL SELECT 9223372036854775806, 1, 0
          UNION ALL SELECT 9223372036854775807, 0, 7)
    |> INTERVAL FLATTEN AGGREGATE SUM(weight) AS w
  )");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows, testing::ElementsAre(
                         "0,1,-9223372036854775808", "1,1,9223372036854775807",
                         "9223372036854775806,1,0", "9223372036854775807,0,7"));
}

TEST_F(PerfettoSqlConnectionPipelineTest, Aggregate) {
  ASSERT_TRUE(Rows(R"(
    CREATE TABLE spans(ts INTEGER, dur INTEGER, cpu INTEGER, name TEXT);
    INSERT INTO spans VALUES
      (0, 10, 1, 'a'), (5, NULL, 1, 'b'), (15, 5, 2, 'a'), (7, 3, NULL, 'a'),
      (30, 5, 2, NULL), (40, 7, NULL, 'b');
  )")
                  .ok());
  // A null key forms its own group. Null values are skipped.
  auto rows = Rows(R"(
    FROM spans
    |> AGGREGATE COUNT(*) AS n, SUM(dur) AS d, MIN(ts) AS lo, MAX(dur) AS hi
       GROUP BY cpu
  )");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows, testing::ElementsAre("1,2,10,0,10", "2,2,10,15,5",
                                          "NULL,2,10,7,7"));

  // Keys of any type can be renamed with AS, and the next stage sees the new
  // names.
  rows = Rows(R"(
    FROM spans
    |> AGGREGATE COUNT(*) AS n GROUP BY name AS label, cpu
    |> SELECT label, cpu, n
  )");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows, testing::ElementsAre("NULL,2,1", "a,1,1", "a,2,1",
                                          "a,NULL,1", "b,1,1", "b,NULL,1"));

  // Without GROUP BY, the whole input is one group, which outputs a row even
  // if the input is empty.
  rows = Rows("FROM spans |> AGGREGATE COUNT(*) AS n, SUM(dur) AS d");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows, testing::ElementsAre("6,30"));
  rows = Rows(
      "FROM (SELECT dur FROM spans WHERE ts < 0) "
      "|> AGGREGATE COUNT(*) AS n, SUM(dur) AS d");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows, testing::ElementsAre("0,NULL"));

  EXPECT_THAT(Rows("FROM (SELECT 9223372036854775807 AS v UNION ALL SELECT 1) "
                   "|> AGGREGATE SUM(v) AS s")
                  .status()
                  .message(),
              testing::HasSubstr("overflow"));
  // As in any row, two columns can share a name, which is then ambiguous to
  // refer to.
  rows = Rows("FROM spans |> AGGREGATE COUNT(*) AS cpu GROUP BY cpu");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows, testing::ElementsAre("1,2", "2,2", "NULL,2"));
  EXPECT_THAT(Rows("FROM spans |> AGGREGATE COUNT(*) AS cpu GROUP BY cpu "
                   "|> SELECT cpu")
                  .status()
                  .message(),
              testing::HasSubstr("column 'cpu' is ambiguous"));
  // A key listed again groups nothing new, and is output once.
  rows = Rows(
      "FROM spans AS s |> AGGREGATE COUNT(*) AS n GROUP BY cpu, s.cpu AS c");
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows, testing::ElementsAre("1,2", "2,2", "NULL,2"));
}

// Every alias in pipe syntax needs AS, so a keyword after a relation, like
// PER, is never taken for one.
TEST_F(PerfettoSqlConnectionPipelineTest, AliasNeedsAs) {
  ASSERT_TRUE(Rows("CREATE TABLE t(ts INTEGER, dur INTEGER)").ok());
  for (const char* query :
       {"FROM t AS x |> SELECT x.ts", "FROM t |> SELECT ts AS start",
        "FROM t |> SELECT t.ts AS start", "FROM t |> RENAME ts AS start"}) {
    EXPECT_TRUE(Rows(query).ok()) << query;
  }
  for (const char* query :
       {"FROM t x |> SELECT x.ts", "FROM t |> SELECT ts start",
        "FROM t |> SELECT t.ts start", "FROM t |> RENAME ts start",
        "FROM t |> AGGREGATE COUNT(*) AS n GROUP BY ts start"}) {
    EXPECT_THAT(Rows(query).status().message(),
                testing::HasSubstr("syntax error"))
        << query;
  }
}

TEST_F(PerfettoSqlConnectionPipelineTest, OrderBy) {
  ASSERT_TRUE(Rows(R"(
    CREATE TABLE points(a INTEGER, b INTEGER, name TEXT);
    INSERT INTO points VALUES
      (2, 1, 'x'), (1, 5, 'y'), (NULL, 3, 'z'), (2, 0, 'w'), (1, 7, 'v');
    CREATE PERFETTO TABLE typed AS SELECT a, b, name FROM points;
  )")
                  .ok());
  // A fold's rows can be put back in order, and folded again afterwards.
  auto rows = Rows(R"(
    FROM tree
    |> TREE ACCUMULATE UP SUM(self) AS total
    |> ORDER BY id
    |> TREE ACCUMULATE UP SUM(total) AS again
    |> ORDER BY id DESC
    |> SELECT id, total, again
  )",
                   true);
  ASSERT_TRUE(rows.ok()) << rows.status().message();
  EXPECT_THAT(*rows, testing::ElementsAre("3,40,40", "2,30,30", "1,60,100",
                                          "0,100,230"));

  // A string key sorts by its contents, whether its type is known when the
  // pipeline compiles or only once it runs.
  auto typed = Rows("FROM typed |> ORDER BY name DESC |> SELECT name", true);
  ASSERT_TRUE(typed.ok()) << typed.status().message();
  EXPECT_THAT(*typed, testing::ElementsAre("z", "y", "x", "w", "v"));
  auto untyped = Rows("FROM points |> ORDER BY name |> SELECT name", true);
  ASSERT_TRUE(untyped.ok()) << untyped.status().message();
  EXPECT_THAT(*untyped, testing::ElementsAre("v", "w", "x", "y", "z"));

  // A key parses as an expression, but only a column is supported.
  for (const char* key : {"(a | b) DESC", "abs(a)"}) {
    EXPECT_THAT(
        Rows(std::string("FROM points |> ORDER BY ") + key).status().message(),
        testing::HasSubstr(
            "an expression other than a column is not supported yet"));
  }
}

TEST_F(PerfettoSqlConnectionPipelineTest, ForksRunPipelinesIndependently) {
  auto fork = connection_->Fork();
  auto first = connection_->ExecuteUntilLastStatement(
      SqlSource::FromExecuteQuery("FROM (SELECT 123 AS value)"));
  auto second = fork->ExecuteUntilLastStatement(SqlSource::FromExecuteQuery(
      "FROM (SELECT 456 AS value, 'fork' AS name)"));
  ASSERT_TRUE(first.ok()) << first.status().message();
  ASSERT_TRUE(second.ok()) << second.status().message();
  EXPECT_EQ(sqlite3_column_int(first->stmt.sqlite_stmt(), 0), 123);
  EXPECT_EQ(sqlite3_column_int(second->stmt.sqlite_stmt(), 0), 456);
  EXPECT_EQ(first->stats.column_count, 1u);
  EXPECT_EQ(second->stats.column_count, 2u);
}

// A position in one run of a pipeline need not be the same row in another,
// filtered differently, so its rows have no rowid rather than a misleading one.
TEST_F(PerfettoSqlConnectionPipelineTest, RowsHaveNoRowid) {
  std::string from = From(PipelineSql("FROM tree"));
  EXPECT_THAT(Rows("SELECT rowid" + from).status().message(),
              testing::HasSubstr("no rowid"));
  EXPECT_THAT(Rows("SELECT c0" + from + " WHERE rowid = 1").status().message(),
              testing::HasSubstr("no rowid"));
}

TEST_F(PerfettoSqlConnectionPipelineTest, ColumnReadersRefreshAcrossBatches) {
  ASSERT_TRUE(connection_
                  ->Execute(SqlSource::FromExecuteQuery(R"(
    CREATE PERFETTO TABLE values_table AS
    WITH RECURSIVE numbers(n) AS (SELECT 0 UNION ALL SELECT n + 1 FROM numbers WHERE n < 4999)
    SELECT n AS id, n - 5000 AS negative, n + 10000000000 AS large,
           n + 0.5 AS real_value, CASE WHEN n % 2 = 0 THEN n END AS nullable,
           CASE WHEN n % 3 = 0 THEN 'text' END AS text_value
    FROM numbers;
  )"))
                  .ok());
  auto res = connection_->ExecuteUntilLastStatement(
      SqlSource::FromExecuteQuery("FROM values_table"));
  ASSERT_TRUE(res.ok()) << res.status().message();
  uint32_t count = 0;
  for (bool more = !res->stmt.IsDone(); more; more = res->stmt.Step()) {
    sqlite3_stmt* stmt = res->stmt.sqlite_stmt();
    EXPECT_EQ(sqlite3_column_int64(stmt, 0), static_cast<int64_t>(count));
    EXPECT_EQ(sqlite3_column_int64(stmt, 1),
              static_cast<int64_t>(count) - 5000);
    EXPECT_EQ(sqlite3_column_int64(stmt, 2),
              static_cast<int64_t>(count) + 10000000000LL);
    EXPECT_EQ(sqlite3_column_double(stmt, 3), count + 0.5);
    if (count % 2 == 0)
      EXPECT_EQ(sqlite3_column_int64(stmt, 4), static_cast<int64_t>(count));
    else
      EXPECT_EQ(sqlite3_column_type(stmt, 4), SQLITE_NULL);
    if (count % 3 == 0)
      EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(stmt, 5)),
                   "text");
    else
      EXPECT_EQ(sqlite3_column_type(stmt, 5), SQLITE_NULL);
    ++count;
  }
  EXPECT_TRUE(res->stmt.status().ok());
  EXPECT_EQ(count, 5000u);
  // A pipeline reads SQL as a dataframe, whose columns each hold one type, so
  // a column changing type part way through is refused.
  EXPECT_THAT(Rows(R"(
    FROM (
      SELECT CASE WHEN id < 3000 THEN id ELSE 'last' END AS value
      FROM values_table
    )
  )")
                  .status()
                  .message(),
              testing::HasSubstr("column 'value' was inferred to be"));
}

// A non-Dataframe Scannable split into row groups that supports both exact
// `id = ?` lookup and coarse `ts >= ?` zone-map pruning (pruning_only = true).
class RowGroupScannable final : public core::exec::Scannable {
 public:
  struct RowGroup {
    std::vector<uint32_t> ids;
    std::vector<int64_t> ts;
    int64_t max_ts = 0;
  };

  RowGroupScannable(StringPool* pool,
                    std::vector<RowGroup> groups,
                    uint32_t* groups_read)
      : pool_(pool), groups_(std::move(groups)), groups_read_(groups_read) {
    for (const auto& g : groups_) {
      row_count_ += static_cast<uint32_t>(g.ids.size());
    }
  }

  uint32_t column_count() const override { return 2; }
  std::string_view column_name(uint32_t col) const override {
    return col == 0 ? "id" : "ts";
  }
  core::exec::ScannableColumn column_info(uint32_t col) const override {
    if (col == 0) {
      return {core::Id{},           core::NonNull{}, core::IdSorted{},
              core::NoDuplicates{}, row_count_,      row_count_ == 0};
    }
    return {core::Int64{},         core::NonNull{}, core::Unsorted{},
            core::HasDuplicates{}, row_count_,      row_count_ == 0};
  }
  uint32_t row_count() const override { return row_count_; }
  StringPool* string_pool() const override { return pool_; }

  std::optional<core::exec::SearchPlan> PlanSearch(
      base::Span<const core::exec::SearchCondition> conditions) const override {
    core::exec::SearchPlan plan;
    for (uint32_t i = 0; i < conditions.size(); ++i) {
      const auto& c = conditions[i];
      if (c.table_col == 0 && c.op.Is<core::Eq>()) {
        plan.steps.push_back(core::exec::SearchPlan::Step{
            i, core::exec::SearchStepKind::kDirect, /*pruning_only=*/false});
      } else if (c.table_col == 1 && c.op.Is<core::Ge>()) {
        plan.steps.push_back(core::exec::SearchPlan::Step{
            i, core::exec::SearchStepKind::kZoneMap, /*pruning_only=*/true});
      }
    }
    if (plan.steps.empty()) {
      return std::nullopt;
    }
    return plan;
  }

  core::exec::Source* MakeSource(
      core::ObjectArena* arena,
      const core::exec::ScanSpec& spec) const override {
    std::optional<uint32_t> id_eq_param;
    std::optional<uint32_t> ts_ge_param;
    for (const auto& c : spec.conditions) {
      if (c.table_col == 0 && !c.pruning_only) {
        id_eq_param = c.param;
      } else if (c.table_col == 1 && c.pruning_only) {
        ts_ge_param = c.param;
      }
    }
    std::vector<uint32_t> cols(spec.columns.b, spec.columns.e);
    return arena->New<RowGroupSource>(&groups_, std::move(cols), id_eq_param,
                                      ts_ge_param, groups_read_);
  }

 private:
  class RowGroupSource final : public core::exec::Source {
   public:
    static constexpr char kType = 0;
    const void* type() const override { return &kType; }

    RowGroupSource(const std::vector<RowGroup>* groups,
                   std::vector<uint32_t> table_cols,
                   std::optional<uint32_t> id_eq_param,
                   std::optional<uint32_t> ts_ge_param,
                   uint32_t* groups_read)
        : groups_(groups),
          table_cols_(std::move(table_cols)),
          id_eq_param_(id_eq_param),
          ts_ge_param_(ts_ge_param),
          groups_read_(groups_read) {}

    core::exec::OperatorState* MakeState(
        core::exec::Context& context) const override {
      return context.NewState<State>();
    }

    bool GetData(core::exec::RowBatch& out,
                 core::exec::OperatorState& raw_state) const override {
      auto& s = raw_state.Cast<State>();
      const core::exec::Context& ctx = s.context();
      std::optional<int64_t> target_id;
      if (id_eq_param_) {
        const core::exec::ParamValue& p = ctx.params()[*id_eq_param_];
        if (p.validity != core::filter::CastFilterValueResult::kValid) {
          return false;
        }
        target_id = base::unchecked_get<uint32_t>(p.value);
      }
      std::optional<int64_t> min_ts;
      if (ts_ge_param_) {
        const core::exec::ParamValue& p = ctx.params()[*ts_ge_param_];
        if (p.validity == core::filter::CastFilterValueResult::kNoneMatch) {
          return false;
        }
        if (p.validity == core::filter::CastFilterValueResult::kValid) {
          min_ts = base::unchecked_get<int64_t>(p.value);
        }
      }
      while (s.group_idx < groups_->size()) {
        const RowGroup& g = (*groups_)[s.group_idx++];
        if (min_ts && g.max_ts < *min_ts) {
          continue;
        }
        if (target_id) {
          if (g.ids.empty() || *target_id < g.ids.front() ||
              *target_id > g.ids.back()) {
            continue;
          }
          ++(*groups_read_);
          uint32_t offset = static_cast<uint32_t>(*target_id - g.ids.front());
          EmitSlice(g, offset, 1, out);
          return true;
        }
        ++(*groups_read_);
        EmitSlice(g, 0, static_cast<uint32_t>(g.ids.size()), out);
        return true;
      }
      return false;
    }

    void Rewind(core::exec::OperatorState& raw_state) const override {
      raw_state.Cast<State>().group_idx = 0;
    }

   private:
    struct State : core::exec::OperatorState {
      explicit State(core::exec::Context& ctx) : OperatorState(ctx) {}
      uint32_t group_idx = 0;
    };

    void EmitSlice(const RowGroup& g,
                   uint32_t offset,
                   uint32_t count,
                   core::exec::RowBatch& out) const {
      out.Reset();
      out.SetRowCount(count);
      for (uint32_t col : table_cols_) {
        if (col == 0) {
          out.AddBorrowedColumn(core::exec::ColumnView::Reference(
              core::Uint32{}, g.ids.data(), nullptr, offset));
        } else {
          out.AddBorrowedColumn(core::exec::ColumnView::Reference(
              core::Int64{}, g.ts.data(), nullptr, offset));
        }
      }
    }

    const std::vector<RowGroup>* groups_;
    std::vector<uint32_t> table_cols_;
    std::optional<uint32_t> id_eq_param_;
    std::optional<uint32_t> ts_ge_param_;
    uint32_t* groups_read_;
  };

  StringPool* pool_;
  std::vector<RowGroup> groups_;
  uint32_t row_count_ = 0;
  uint32_t* groups_read_;
};

TEST_F(PerfettoSqlConnectionPipelineTest,
       CustomScannableExactLookupAndZoneMapPruning) {
  uint32_t groups_read = 0;
  std::vector<RowGroupScannable::RowGroup> groups = {
      {{0, 1, 2}, {10, 30, 20}, 30},
      {{3, 4, 5}, {100, 150, 120}, 150},
      {{6, 7, 8}, {500, 600, 550}, 600},
  };
  connection_->RegisterScannable(std::make_unique<RowGroupScannable>(
                                     &pool_, std::move(groups), &groups_read),
                                 "custom_rg");

  // Coarse zone-map pruning skips row groups 0 and 1, while post-scan Filter
  // still filters rows inside row group 2 (ts = 500 is excluded).
  groups_read = 0;
  auto pruned = Rows("SELECT id, ts FROM custom_rg WHERE ts >= 550");
  ASSERT_TRUE(pruned.ok()) << pruned.status().message();
  EXPECT_THAT(*pruned, testing::ElementsAre("7,600", "8,550"));
  EXPECT_EQ(groups_read, 1u);

  // Exact id = ? lookup reads only the matching row group.
  groups_read = 0;
  auto exact = Rows("SELECT id, ts FROM custom_rg WHERE id = 4");
  ASSERT_TRUE(exact.ok()) << exact.status().message();
  EXPECT_THAT(*exact, testing::ElementsAre("4,150"));
  EXPECT_EQ(groups_read, 1u);

  // PipeSQL queries work directly against the custom Scannable.
  groups_read = 0;
  auto piped = Rows("FROM custom_rg |> WHERE ts >= 550 |> SELECT id, ts");
  ASSERT_TRUE(piped.ok()) << piped.status().message();
  EXPECT_THAT(*piped, testing::ElementsAre("7,600", "8,550"));
  EXPECT_EQ(groups_read, 1u);

  // TypedCursor over the custom Scannable via Catalog with column projection.
  static constexpr auto kRowGroupSpec = dataframe::CreateTypedDataframeSpec(
      {"id", "ts"},
      dataframe::CreateTypedColumnSpec(dataframe::Id(), dataframe::NonNull(),
                                       dataframe::IdSorted()),
      dataframe::CreateTypedColumnSpec(dataframe::Int64(), dataframe::NonNull(),
                                       dataframe::Unsorted()));
  groups_read = 0;
  {
    const core::exec::Scannable* scannable =
        connection_->GetScannableOrNull("custom_rg");
    ASSERT_NE(scannable, nullptr);
    dataframe::TypedCursor cursor(
        scannable, {dataframe::FilterSpec{0, 0, dataframe::Eq{}, std::nullopt}},
        {}, {1});
    cursor.SetFilterValueUnchecked(0, int64_t(4));
    cursor.ExecuteUnchecked();
    ASSERT_FALSE(cursor.Eof());
    EXPECT_EQ(cursor.GetCellUnchecked<1>(kRowGroupSpec), 150);
    cursor.Next();
    EXPECT_TRUE(cursor.Eof());
    EXPECT_EQ(groups_read, 1u);
  }

  // Static/registered Scannable tables cannot be dropped via SQL.
  EXPECT_FALSE(
      connection_->Execute(SqlSource::FromExecuteQuery("DROP TABLE custom_rg"))
          .ok());
}

}  // namespace
}  // namespace perfetto::trace_processor
