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

#include "src/trace_processor/importers/common/global_import_logs_tracker.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "perfetto/base/logging.h"
#include "src/trace_processor/containers/null_term_string_view.h"
#include "src/trace_processor/core/dataframe/cursor.h"
#include "src/trace_processor/core/dataframe/cursor_impl.h"  // IWYU pragma: keep
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/importers/common/args_tracker.h"
#include "src/trace_processor/importers/common/global_stats_tracker.h"
#include "src/trace_processor/importers/common/import_logs_tracker.h"
#include "src/trace_processor/importers/common/machine_tracker.h"
#include "src/trace_processor/importers/common/stats_tracker.h"
#include "src/trace_processor/storage/stats.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/metadata_tables_py.h"
#include "src/trace_processor/types/trace_processor_context.h"
#include "src/trace_processor/types/variadic.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor {
namespace {

using Col = tables::TraceImportLogsTable::ColumnIndex;
using MachineId = tables::MachineTable::Id;
using TraceId = tables::TraceFileTable::Id;

struct LogRow {
  std::optional<int64_t> trace_id;
  std::optional<int64_t> machine_id;
  std::optional<int64_t> ts;
  std::optional<int64_t> byte_offset;
  int64_t stat_key = 0;
  std::optional<int64_t> arg_set_id;
};

struct EmptyFetcher : dataframe::ValueFetcher {
  using Type = int;
  static constexpr Type kInt64 = 0;
  static constexpr Type kDouble = 1;
  static constexpr Type kString = 2;
  static constexpr Type kNull = 3;
  [[noreturn]] Type GetValueType(uint32_t) { PERFETTO_FATAL("No filters"); }
  [[noreturn]] int64_t GetInt64Value(uint32_t) { PERFETTO_FATAL("No filters"); }
  [[noreturn]] double GetDoubleValue(uint32_t) { PERFETTO_FATAL("No filters"); }
  [[noreturn]] const char* GetStringValue(uint32_t) {
    PERFETTO_FATAL("No filters");
  }
  [[noreturn]] bool IteratorInit(uint32_t) { PERFETTO_FATAL("No filters"); }
  [[noreturn]] bool IteratorNext(uint32_t) { PERFETTO_FATAL("No filters"); }
};

struct IntCellReader : dataframe::CellCallback {
  std::optional<int64_t> value;
  void OnCell(int64_t v) { value = v; }
  void OnCell(uint32_t v) { value = v; }
  void OnCell(int32_t v) { value = v; }
  [[noreturn]] void OnCell(double) { PERFETTO_FATAL("Unexpected double"); }
  [[noreturn]] void OnCell(NullTermStringView) {
    PERFETTO_FATAL("Unexpected string");
  }
  void OnCell(std::nullptr_t) { value = std::nullopt; }
};

std::vector<LogRow> ReadLogRows(const tables::TraceImportLogsTable& table) {
  const auto& df = table.dataframe();
  std::vector<dataframe::FilterSpec> filters;
  constexpr uint64_t kAllCols = (1ull << (Col::arg_set_id + 1)) - 1;
  auto plan = df.PlanQuery(filters, {}, {}, {}, kAllCols);
  PERFETTO_CHECK(plan.ok());

  dataframe::Cursor<EmptyFetcher> cursor;
  df.PrepareCursor(plan.value(), cursor);
  EmptyFetcher fetcher;
  cursor.Execute(fetcher);

  auto read_col = [&](uint32_t col) {
    IntCellReader reader;
    cursor.Cell(col, reader);
    return reader.value;
  };

  std::vector<LogRow> rows;
  for (; !cursor.Eof(); cursor.Next()) {
    LogRow row;
    row.trace_id = read_col(Col::trace_id);
    row.machine_id = read_col(Col::machine_id);
    row.ts = read_col(Col::ts);
    row.byte_offset = read_col(Col::byte_offset);
    row.stat_key = read_col(Col::stat_key).value();
    row.arg_set_id = read_col(Col::arg_set_id);
    rows.push_back(row);
  }
  return rows;
}

class GlobalImportLogsTrackerTest : public ::testing::Test {
 protected:
  TraceStorage storage_;
  GlobalStatsTracker stats_{&storage_};
  ArgsTracker args_{&storage_};
  GlobalImportLogsTracker tracker_{&storage_, &stats_, &args_};
};

TEST_F(GlobalImportLogsTrackerTest, RecordGlobalParserAndAnalysisLogs) {
  tracker_.RecordGlobalParserLog(
      stats::heap_graph_invalid_field_id, /*timestamp=*/1234,
      [&](ArgsInserter& inserter) {
        inserter.AddArg(storage_.InternString("field_id"),
                        Variadic::UnsignedInteger(77));
      });
  tracker_.RecordGlobalAnalysisLog(
      stats::deobfuscation_field_not_found, [&](ArgsInserter& inserter) {
        inserter.AddArg(storage_.InternString("field_name"),
                        Variadic::String(storage_.InternString("a.b")));
      });

  EXPECT_EQ(stats_.GetGlobalStats(stats::heap_graph_invalid_field_id), 1);
  EXPECT_EQ(stats_.GetGlobalStats(stats::deobfuscation_field_not_found), 1);

  std::vector<LogRow> logs = ReadLogRows(storage_.trace_import_logs_table());
  ASSERT_EQ(logs.size(), 2u);

  EXPECT_EQ(logs[0].trace_id, std::nullopt);
  EXPECT_EQ(logs[0].machine_id, std::nullopt);
  EXPECT_EQ(logs[0].ts, 1234);
  EXPECT_EQ(logs[0].byte_offset, std::nullopt);
  EXPECT_EQ(logs[0].stat_key,
            static_cast<int64_t>(stats::heap_graph_invalid_field_id));
  EXPECT_TRUE(logs[0].arg_set_id.has_value());

  EXPECT_EQ(logs[1].trace_id, std::nullopt);
  EXPECT_EQ(logs[1].machine_id, std::nullopt);
  EXPECT_EQ(logs[1].ts, std::nullopt);
  EXPECT_EQ(logs[1].byte_offset, std::nullopt);
  EXPECT_EQ(logs[1].stat_key,
            static_cast<int64_t>(stats::deobfuscation_field_not_found));
  EXPECT_TRUE(logs[1].arg_set_id.has_value());
}

TEST_F(GlobalImportLogsTrackerTest, NormalizesContextIdsByScope) {
  // kMachineAndTrace stat keeps both machine_id and trace_id.
  tracker_.RecordTokenizationLog(MachineId(2), TraceId(5),
                                 stats::json_tokenizer_failure,
                                 /*byte_offset=*/512);
  // kGlobal stat drops caller context ids so the log matches the stat row.
  tracker_.RecordParserLog(MachineId(2), TraceId(5),
                           stats::heap_graph_invalid_field_id,
                           /*timestamp=*/9000);

  EXPECT_EQ(
      stats_.GetStats(MachineId(2), TraceId(5), stats::json_tokenizer_failure),
      1);
  EXPECT_EQ(stats_.GetGlobalStats(stats::heap_graph_invalid_field_id), 1);

  std::vector<LogRow> logs = ReadLogRows(storage_.trace_import_logs_table());
  ASSERT_EQ(logs.size(), 2u);

  EXPECT_EQ(logs[0].machine_id, 2);
  EXPECT_EQ(logs[0].trace_id, 5);
  EXPECT_EQ(logs[0].byte_offset, 512);
  EXPECT_EQ(logs[0].ts, std::nullopt);

  EXPECT_EQ(logs[1].machine_id, std::nullopt);
  EXPECT_EQ(logs[1].trace_id, std::nullopt);
  EXPECT_EQ(logs[1].ts, 9000);
}

TEST_F(GlobalImportLogsTrackerTest, SupportsDynamicStatKeys) {
  size_t dyn_key = stats_.InternDynamicStatDescriptor(
      "test_dyn_import_log", stats::kError, stats::kTrace, "desc");
  tracker_.RecordCollectionLog(MachineId(1), TraceId(3), dyn_key,
                               /*timestamp=*/42);

  EXPECT_EQ(stats_.GetStats(MachineId(1), TraceId(3), dyn_key), 1);

  std::vector<LogRow> logs = ReadLogRows(storage_.trace_import_logs_table());
  ASSERT_EQ(logs.size(), 1u);
  EXPECT_EQ(logs[0].machine_id, 1);
  EXPECT_EQ(logs[0].trace_id, 3);
  EXPECT_EQ(logs[0].ts, 42);
  EXPECT_EQ(logs[0].stat_key, static_cast<int64_t>(dyn_key));
}

// Each (trace, machine) context owns its own ImportLogsTracker. Logs from a
// remote machine record both the stat and the log row under that machine.
TEST(ImportLogsTrackerTest, AttributesMultiMachineLogsPerMachine) {
  TraceProcessorContext root =
      TraceProcessorContext::CreateRootContext(Config{});
  TraceProcessorContext* host =
      root.ForkContextForTrace(TraceId(0), kDefaultMachineId);
  TraceProcessorContext* remote =
      host->ForkContextForMachineInCurrentTrace(/*raw_machine_id=*/42);

  ASSERT_NE(host->machine_id(), remote->machine_id());

  host->import_logs_tracker->RecordParserLog(stats::slice_negative_duration,
                                             /*timestamp=*/100);
  remote->import_logs_tracker->RecordParserLog(stats::slice_negative_duration,
                                               /*timestamp=*/200);
  remote->import_logs_tracker->RecordParserLog(stats::slice_negative_duration,
                                               /*timestamp=*/300);

  EXPECT_EQ(host->stats_tracker->GetStats(stats::slice_negative_duration), 1);
  EXPECT_EQ(remote->stats_tracker->GetStats(stats::slice_negative_duration), 2);

  std::vector<LogRow> logs =
      ReadLogRows(root.storage->trace_import_logs_table());
  ASSERT_EQ(logs.size(), 3u);
  EXPECT_EQ(logs[0].trace_id, 0);
  EXPECT_EQ(logs[0].machine_id, host->machine_id().value);
  EXPECT_EQ(logs[0].ts, 100);

  EXPECT_EQ(logs[1].trace_id, 0);
  EXPECT_EQ(logs[1].machine_id, remote->machine_id().value);
  EXPECT_EQ(logs[1].ts, 200);

  EXPECT_EQ(logs[2].trace_id, 0);
  EXPECT_EQ(logs[2].machine_id, remote->machine_id().value);
  EXPECT_EQ(logs[2].ts, 300);
}

}  // namespace
}  // namespace perfetto::trace_processor
