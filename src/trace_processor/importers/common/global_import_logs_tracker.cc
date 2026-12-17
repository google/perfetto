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
#include <functional>
#include <optional>
#include <utility>

#include "src/trace_processor/importers/common/args_tracker.h"
#include "src/trace_processor/importers/common/global_stats_tracker.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/metadata_tables_py.h"

namespace perfetto::trace_processor {

GlobalImportLogsTracker::GlobalImportLogsTracker(
    TraceStorage* storage,
    GlobalStatsTracker* stats_tracker,
    ArgsTracker* args_tracker)
    : storage_(storage),
      stats_tracker_(stats_tracker),
      args_tracker_(args_tracker) {}

void GlobalImportLogsTracker::RecordTokenizationLog(
    std::optional<MachineId> machine_id,
    std::optional<TraceId> trace_id,
    size_t stat_key,
    int64_t byte_offset,
    std::function<void(ArgsInserter&)> args_callback) {
  RecordImportLog(machine_id, trace_id, stat_key, /*timestamp=*/std::nullopt,
                  byte_offset, std::move(args_callback));
}

void GlobalImportLogsTracker::RecordParserLog(
    std::optional<MachineId> machine_id,
    std::optional<TraceId> trace_id,
    size_t stat_key,
    int64_t timestamp,
    std::function<void(ArgsInserter&)> args_callback) {
  RecordImportLog(machine_id, trace_id, stat_key, timestamp,
                  /*byte_offset=*/std::nullopt, std::move(args_callback));
}

void GlobalImportLogsTracker::RecordCollectionLog(
    std::optional<MachineId> machine_id,
    std::optional<TraceId> trace_id,
    size_t stat_key,
    int64_t timestamp,
    std::function<void(ArgsInserter&)> args_callback) {
  RecordImportLog(machine_id, trace_id, stat_key, timestamp,
                  /*byte_offset=*/std::nullopt, std::move(args_callback));
}

void GlobalImportLogsTracker::RecordCollectionLog(
    std::optional<MachineId> machine_id,
    std::optional<TraceId> trace_id,
    size_t stat_key,
    std::function<void(ArgsInserter&)> args_callback) {
  RecordImportLog(machine_id, trace_id, stat_key, /*timestamp=*/std::nullopt,
                  /*byte_offset=*/std::nullopt, std::move(args_callback));
}

void GlobalImportLogsTracker::RecordAnalysisLog(
    std::optional<MachineId> machine_id,
    std::optional<TraceId> trace_id,
    size_t stat_key,
    std::function<void(ArgsInserter&)> args_callback) {
  RecordImportLog(machine_id, trace_id, stat_key, /*timestamp=*/std::nullopt,
                  /*byte_offset=*/std::nullopt, std::move(args_callback));
}

void GlobalImportLogsTracker::RecordGlobalParserLog(
    size_t stat_key,
    int64_t timestamp,
    std::function<void(ArgsInserter&)> args_callback) {
  RecordParserLog(std::nullopt, std::nullopt, stat_key, timestamp,
                  std::move(args_callback));
}

void GlobalImportLogsTracker::RecordGlobalAnalysisLog(
    size_t stat_key,
    std::function<void(ArgsInserter&)> args_callback) {
  RecordAnalysisLog(std::nullopt, std::nullopt, stat_key,
                    std::move(args_callback));
}

void GlobalImportLogsTracker::RecordImportLog(
    std::optional<MachineId> machine_id,
    std::optional<TraceId> trace_id,
    size_t stat_key,
    std::optional<int64_t> timestamp,
    std::optional<int64_t> byte_offset,
    std::function<void(ArgsInserter&)> args_callback) {
  tables::StatsTable_Id stat_id =
      stats_tracker_->IncrementStats(machine_id, trace_id, stat_key);
  auto stat_row = storage_->stats_table()[stat_id];

  tables::TraceImportLogsTable::Row row;
  row.trace_id = stat_row.trace_id();
  row.machine_id = stat_row.machine_id();
  row.ts = timestamp;
  row.byte_offset = byte_offset;
  row.stat_key = static_cast<int64_t>(stat_key);

  auto id = storage_->mutable_trace_import_logs_table()->Insert(row).id;

  if (args_callback) {
    auto inserter = args_tracker_->AddArgsTo(id);
    args_callback(inserter);
  }
}

}  // namespace perfetto::trace_processor
