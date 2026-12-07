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
#include <memory>
#include <optional>
#include <string>

#include "perfetto/base/logging.h"
#include "perfetto/trace_processor/basic_types.h"
#include "perfetto/trace_processor/iterator.h"
#include "perfetto/trace_processor/trace_processor.h"
#include "src/trace_processor/perfetto_sql/engine/perfetto_sql_connection.h"
#include "src/trace_processor/sqlite/bindings/sqlite_db.h"
#include "src/trace_processor/trace_processor_impl.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor {
namespace {

using ::testing::HasSubstr;

// Each row takes a few SQLite virtual machine steps, so the rows left after
// the first one take far more steps than the interval between interrupt
// checks.
constexpr int64_t kLongQueryRows = 100000;
constexpr char kLongQuery[] =
    "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c "
    "WHERE x < 100000) SELECT x FROM c";

// Why most interrupt tests are skipped without SQLite progress handlers.
constexpr char kInterruptNeedsProgressHandler[] =
    "InterruptQuery() does nothing without SQLite progress handlers, which "
    "Chromium's SQLite omits";

std::unique_ptr<TraceProcessor> CreateTraceProcessor() {
  auto tp = TraceProcessor::CreateInstance(Config());
  PERFETTO_CHECK(tp->NotifyEndOfFile().ok());
  return tp;
}

// Steps |it| to the end and returns the number of rows it produced.
int64_t CountRows(Iterator& it) {
  int64_t rows = 0;
  while (it.Next()) {
    ++rows;
  }
  return rows;
}

// Reads the first row of |it|, interrupts the query and steps to the end.
void InterruptAfterFirstRow(TraceProcessor* tp, Iterator& it) {
  ASSERT_TRUE(it.Next());
  tp->InterruptQuery();
  CountRows(it);
}

TEST(TraceProcessorImplTest, InterruptStopsRunningQuery) {
  if (!sqlite::db::kHasProgressHandler) {
    GTEST_SKIP() << kInterruptNeedsProgressHandler;
  }
  auto tp = CreateTraceProcessor();
  auto it = tp->ExecuteQuery(kLongQuery);
  InterruptAfterFirstRow(tp.get(), it);
  EXPECT_THAT(it.Status().message(), HasSubstr("interrupted"));
}

TEST(TraceProcessorImplTest, QueryAfterInterruptRunsNormally) {
  if (!sqlite::db::kHasProgressHandler) {
    GTEST_SKIP() << kInterruptNeedsProgressHandler;
  }
  auto tp = CreateTraceProcessor();
  {
    auto it = tp->ExecuteQuery(kLongQuery);
    InterruptAfterFirstRow(tp.get(), it);
    ASSERT_FALSE(it.Status().ok());
  }
  auto it = tp->ExecuteQuery(kLongQuery);
  EXPECT_EQ(CountRows(it), kLongQueryRows);
  EXPECT_TRUE(it.Status().ok()) << it.Status().message();
}

// As before, an interrupt arriving while nothing runs is forgotten when the
// next query starts.
TEST(TraceProcessorImplTest, InterruptWhileIdleDoesNotAffectNextQuery) {
  auto tp = CreateTraceProcessor();
  tp->InterruptQuery();
  auto it = tp->ExecuteQuery(kLongQuery);
  EXPECT_EQ(CountRows(it), kLongQueryRows);
  EXPECT_TRUE(it.Status().ok()) << it.Status().message();
}

// An interrupt arriving between two statements of a query, while no statement
// runs, still stops the next statement.
TEST(TraceProcessorImplTest, InterruptBetweenStatementsStopsNextStatement) {
  if (!sqlite::db::kHasProgressHandler) {
    GTEST_SKIP() << kInterruptNeedsProgressHandler;
  }
  auto tp = CreateTraceProcessor();
  std::string sql = std::string("SELECT 1; ") + kLongQuery;
  uint32_t offset = 0;

  std::optional<Iterator> first = tp->ExecuteNextStatement(sql, &offset);
  ASSERT_TRUE(first.has_value());
  CountRows(*first);
  ASSERT_TRUE(first->Status().ok()) << first->Status().message();
  // As in the RPC server, the first statement's iterator is gone before the
  // next statement starts.
  first.reset();

  tp->InterruptQuery();

  std::optional<Iterator> second = tp->ExecuteNextStatement(sql, &offset);
  ASSERT_TRUE(second.has_value());
  CountRows(*second);
  EXPECT_THAT(second->Status().message(), HasSubstr("interrupted"));
}

// An interrupt arriving between two statements of a query stops the next
// statement before it starts, however short it is.
TEST(TraceProcessorImplTest, InterruptBetweenStatementsStopsShortStatement) {
  if (!sqlite::db::kHasProgressHandler) {
    GTEST_SKIP() << kInterruptNeedsProgressHandler;
  }
  auto tp = CreateTraceProcessor();
  std::string sql = "SELECT 1; SELECT 2";
  uint32_t offset = 0;

  std::optional<Iterator> first = tp->ExecuteNextStatement(sql, &offset);
  ASSERT_TRUE(first.has_value());
  CountRows(*first);
  ASSERT_TRUE(first->Status().ok()) << first->Status().message();
  // As in the RPC server, the first statement's iterator is gone before the
  // next statement starts.
  first.reset();

  tp->InterruptQuery();

  std::optional<Iterator> second = tp->ExecuteNextStatement(sql, &offset);
  ASSERT_TRUE(second.has_value());
  CountRows(*second);
  EXPECT_THAT(second->Status().message(), HasSubstr("interrupted"));
}

// Without SQLite progress handlers, InterruptQuery() does nothing: even the
// next statement of the query runs normally.
TEST(TraceProcessorImplTest, InterruptIsANoOpWithoutProgressHandlers) {
  if (sqlite::db::kHasProgressHandler) {
    GTEST_SKIP() << "Checks SQLite without progress handlers, as in Chromium";
  }
  auto tp = CreateTraceProcessor();
  std::string sql = "SELECT 1; SELECT 2";
  uint32_t offset = 0;

  std::optional<Iterator> first = tp->ExecuteNextStatement(sql, &offset);
  ASSERT_TRUE(first.has_value());
  CountRows(*first);
  ASSERT_TRUE(first->Status().ok()) << first->Status().message();
  // As in the RPC server, the first statement's iterator is gone before the
  // next statement starts.
  first.reset();

  tp->InterruptQuery();

  std::optional<Iterator> second = tp->ExecuteNextStatement(sql, &offset);
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(CountRows(*second), 1);
  EXPECT_TRUE(second->Status().ok()) << second->Status().message();
}

// RestoreInitialTables() replaces the SQLite connection, which must keep
// checking for interrupts.
TEST(TraceProcessorImplTest, InterruptStopsQueryAfterRestoreInitialTables) {
  if (!sqlite::db::kHasProgressHandler) {
    GTEST_SKIP() << kInterruptNeedsProgressHandler;
  }
  auto tp = CreateTraceProcessor();
  tp->RestoreInitialTables();
  auto it = tp->ExecuteQuery(kLongQuery);
  InterruptAfterFirstRow(tp.get(), it);
  EXPECT_THAT(it.Status().message(), HasSubstr("interrupted"));
}

// Whether an interrupt also stops a running INCLUDE (which the SQL connection's
// tests cover) comes from Config::interrupt_includes, or from the
// interrupt-includes dev flag until BigTrace moves over. It holds for the
// connection that RestoreInitialTables() builds too.
TEST(TraceProcessorImplTest, InterruptIncludesFollowsConfig) {
  auto interrupts_includes = [](const Config& config) {
    auto tp = TraceProcessor::CreateInstance(config);
    PERFETTO_CHECK(tp->NotifyEndOfFile().ok());
    auto* impl = static_cast<TraceProcessorImpl*>(tp.get());
    bool initial =
        impl->connection_for_testing()->interrupt_includes_for_testing();
    tp->RestoreInitialTables();
    EXPECT_EQ(impl->connection_for_testing()->interrupt_includes_for_testing(),
              initial);
    return initial;
  };

  EXPECT_FALSE(interrupts_includes(Config()));

  Config option;
  option.interrupt_includes = true;
  EXPECT_TRUE(interrupts_includes(option));

  Config dev_flag;
  dev_flag.enable_dev_features = true;
  dev_flag.dev_flags["interrupt-includes"] = "true";
  EXPECT_TRUE(interrupts_includes(dev_flag));
}

}  // namespace
}  // namespace perfetto::trace_processor
