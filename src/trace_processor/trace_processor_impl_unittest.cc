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
#include <cstring>
#include <memory>
#include <optional>
#include <string>

#include "perfetto/base/logging.h"
#include "perfetto/trace_processor/basic_types.h"
#include "perfetto/trace_processor/iterator.h"
#include "perfetto/trace_processor/trace_blob.h"
#include "perfetto/trace_processor/trace_blob_view.h"
#include "perfetto/trace_processor/trace_processor.h"
#include "src/trace_processor/core/memory/memory_budget.h"
#include "src/trace_processor/local_file_system.h"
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
// tests cover) comes from Config::interrupt_includes. It holds for the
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
}

TEST(TraceProcessorImplTest, MemoryLimitSpillsAndQueriesCorrectly) {
  std::string json = "[";
  constexpr int kSlices = 5000;
  for (int i = 0; i < kSlices; ++i) {
    if (i > 0)
      json += ",";
    json += "{\"name\":\"s" + std::to_string(i % 17) +
            "\",\"cat\":\"c\",\"ph\":\"X\",\"ts\":" + std::to_string(i * 100) +
            ",\"dur\":" + std::to_string((i % 50) + 1) +
            ",\"pid\":1,\"tid\":" + std::to_string((i % 4) + 1) +
            ",\"args\":{\"k\":" + std::to_string(i * 3) + "}}";
  }
  json += "]";

  class LocalPlatform final : public TraceProcessor::PlatformInterface {
   public:
    io::FileSystem* GetFileSystem() override {
      return io::CreateLocalFileSystem();
    }
  };
  LocalPlatform platform;

  auto load = [&](uint64_t limit_bytes) {
    Config cfg;
    cfg.memory_limit_bytes = limit_bytes;
    auto tp = TraceProcessor::CreateInstance(cfg, &platform);
    TraceBlob blob = TraceBlob::CopyFrom(json.data(), json.size());
    PERFETTO_CHECK(tp->Parse(TraceBlobView(std::move(blob))).ok());
    PERFETTO_CHECK(tp->NotifyEndOfFile().ok());
    return tp;
  };

  auto tp_unlimited = load(0);
  auto tp_spilled = load(64u * 1024u);

  auto* impl_spilled = static_cast<TraceProcessorImpl*>(tp_spilled.get());
  ASSERT_NE(impl_spilled->context()->memory_budget.get(), nullptr);
  EXPECT_GT(impl_spilled->context()->memory_budget->evicted_count(), 0u);

  const char* kQueries[] = {
      "SELECT count(*), sum(dur), min(ts), max(ts) FROM slice",
      "SELECT count(*), sum(dur) FROM slice WHERE ts >= 100000000 AND ts <= "
      "300000000",
      "SELECT s.name, a.int_value FROM slice s JOIN args a USING (arg_set_id) "
      "ORDER BY s.ts DESC LIMIT 20",
  };
  for (const char* sql : kQueries) {
    auto it1 = tp_unlimited->ExecuteQuery(sql);
    auto it2 = tp_spilled->ExecuteQuery(sql);
    while (it1.Next()) {
      ASSERT_TRUE(it2.Next()) << sql;
      ASSERT_EQ(it1.ColumnCount(), it2.ColumnCount());
      for (uint32_t c = 0; c < it1.ColumnCount(); ++c) {
        SqlValue v1 = it1.Get(c);
        SqlValue v2 = it2.Get(c);
        ASSERT_EQ(v1.type, v2.type);
        if (v1.type == SqlValue::kLong) {
          EXPECT_EQ(v1.AsLong(), v2.AsLong());
        } else if (v1.type == SqlValue::kString) {
          EXPECT_STREQ(v1.AsString(), v2.AsString());
        }
      }
    }
    EXPECT_FALSE(it2.Next());
    ASSERT_TRUE(it1.Status().ok()) << it1.Status().message();
    ASSERT_TRUE(it2.Status().ok()) << it2.Status().message();
  }
}

TEST(TraceProcessorImplTest, QueryBuffersShareMemoryBudgetWithTables) {
  std::string json = "[";
  constexpr int kSlices = 3000;
  for (int i = 0; i < kSlices; ++i) {
    if (i > 0)
      json += ",";
    json += "{\"name\":\"s" + std::to_string(i % 13) +
            "\",\"cat\":\"c\",\"ph\":\"X\",\"ts\":" + std::to_string(i * 100) +
            ",\"dur\":" + std::to_string((i * 37) % 100 + 1) +
            ",\"pid\":1,\"tid\":1}";
  }
  json += "]";

  class LocalPlatform final : public TraceProcessor::PlatformInterface {
   public:
    io::FileSystem* GetFileSystem() override {
      return io::CreateLocalFileSystem();
    }
  };
  LocalPlatform platform;

  // Measure resident table bytes after loading without eviction, then set the
  // budget just above the table footprint so tables stay resident until query
  // buffers push total memory over the limit.
  uint64_t table_bytes = 0;
  {
    Config probe_cfg;
    probe_cfg.memory_limit_bytes = 64u * 1024u * 1024u;
    auto probe = TraceProcessor::CreateInstance(probe_cfg, &platform);
    TraceBlob blob = TraceBlob::CopyFrom(json.data(), json.size());
    ASSERT_TRUE(probe->Parse(TraceBlobView(std::move(blob))).ok());
    ASSERT_TRUE(probe->NotifyEndOfFile().ok());
    auto* impl = static_cast<TraceProcessorImpl*>(probe.get());
    table_bytes = impl->context()->memory_budget->resident_bytes();
    ASSERT_GT(table_bytes, 0u);
    ASSERT_EQ(impl->context()->memory_budget->evicted_count(), 0u);
  }

  Config cfg;
  cfg.memory_limit_bytes = table_bytes + 4096u;
  auto tp = TraceProcessor::CreateInstance(cfg, &platform);
  TraceBlob blob = TraceBlob::CopyFrom(json.data(), json.size());
  ASSERT_TRUE(tp->Parse(TraceBlobView(std::move(blob))).ok());
  ASSERT_TRUE(tp->NotifyEndOfFile().ok());

  auto* impl = static_cast<TraceProcessorImpl*>(tp.get());
  core::MemoryBudget* budget = impl->context()->memory_budget.get();
  ASSERT_NE(budget, nullptr);
  EXPECT_EQ(budget->evicted_count(), 0u);

  {
    // Running a pipeline with computed output + sort allocates BufferPool
    // blocks, pushing total resident memory past the shared budget and
    // evicting cold table chunks.
    auto pragma = tp->ExecuteQuery("PERFETTO PRAGMA pipelines = 1");
    CountRows(pragma);
    ASSERT_TRUE(pragma.Status().ok()) << pragma.Status().message();

    auto it = tp->ExecuteQuery(
        "FROM slice |> EXTEND ts + dur AS end_ts |> ORDER BY end_ts");
    EXPECT_EQ(CountRows(it), kSlices);
    ASSERT_TRUE(it.Status().ok()) << it.Status().message();
  }
  EXPECT_GT(budget->evicted_count(), 0u);
  EXPECT_LE(budget->resident_bytes(), cfg.memory_limit_bytes);
}

}  // namespace
}  // namespace perfetto::trace_processor
