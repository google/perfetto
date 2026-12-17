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

#ifndef SRC_TRACE_PROCESSOR_IMPORTERS_COMMON_GLOBAL_IMPORT_LOGS_TRACKER_H_
#define SRC_TRACE_PROCESSOR_IMPORTERS_COMMON_GLOBAL_IMPORT_LOGS_TRACKER_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>

#include "src/trace_processor/importers/common/args_tracker.h"
#include "src/trace_processor/tables/metadata_tables_fwd.h"

namespace perfetto::trace_processor {

class GlobalStatsTracker;
class TraceStorage;

// Global writer for import logs, like GlobalStatsTracker and
// GlobalMetadataTracker. Each call increments the matching kSingle stat in
// GlobalStatsTracker and inserts a row into TraceImportLogsTable with the
// same (machine_id, trace_id).
//
// Per-context importers use ImportLogsTracker, which reads machine_id and
// trace_id from TraceProcessorContext. Global trackers that span traces or
// machines (such as DeobfuscationTracker and HeapGraphTracker) call the
// RecordGlobal*Log helpers directly.
class GlobalImportLogsTracker {
 public:
  using MachineId = tables::MachineTable_Id;
  using TraceId = tables::TraceFileTable_Id;

  GlobalImportLogsTracker(TraceStorage* storage,
                          GlobalStatsTracker* stats_tracker,
                          ArgsTracker* args_tracker);

  void RecordTokenizationLog(
      std::optional<MachineId> machine_id,
      std::optional<TraceId> trace_id,
      size_t stat_key,
      int64_t byte_offset,
      std::function<void(ArgsInserter&)> args_callback = {});

  void RecordParserLog(std::optional<MachineId> machine_id,
                       std::optional<TraceId> trace_id,
                       size_t stat_key,
                       int64_t timestamp,
                       std::function<void(ArgsInserter&)> args_callback = {});

  void RecordCollectionLog(
      std::optional<MachineId> machine_id,
      std::optional<TraceId> trace_id,
      size_t stat_key,
      int64_t timestamp,
      std::function<void(ArgsInserter&)> args_callback = {});

  void RecordCollectionLog(std::optional<MachineId> machine_id,
                           std::optional<TraceId> trace_id,
                           size_t stat_key,
                           std::function<void(ArgsInserter&)> args_callback);

  void RecordAnalysisLog(std::optional<MachineId> machine_id,
                         std::optional<TraceId> trace_id,
                         size_t stat_key,
                         std::function<void(ArgsInserter&)> args_callback);

  // Wrappers for Scope::kGlobal stats. Each records with null machine_id and
  // trace_id, and crashes if |stat_key| requires either id.
  void RecordGlobalParserLog(
      size_t stat_key,
      int64_t timestamp,
      std::function<void(ArgsInserter&)> args_callback = {});

  void RecordGlobalAnalysisLog(
      size_t stat_key,
      std::function<void(ArgsInserter&)> args_callback);

 private:
  void RecordImportLog(std::optional<MachineId> machine_id,
                       std::optional<TraceId> trace_id,
                       size_t stat_key,
                       std::optional<int64_t> timestamp,
                       std::optional<int64_t> byte_offset,
                       std::function<void(ArgsInserter&)> args_callback);

  TraceStorage* const storage_;
  GlobalStatsTracker* const stats_tracker_;
  ArgsTracker* const args_tracker_;
};

}  // namespace perfetto::trace_processor

#endif  // SRC_TRACE_PROCESSOR_IMPORTERS_COMMON_GLOBAL_IMPORT_LOGS_TRACKER_H_
