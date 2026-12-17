/*
 * Copyright (C) 2025 The Android Open Source Project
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

#include "src/trace_processor/importers/common/import_logs_tracker.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <utility>

#include "src/trace_processor/importers/common/args_tracker.h"
#include "src/trace_processor/importers/common/global_import_logs_tracker.h"
#include "src/trace_processor/types/trace_processor_context.h"

namespace perfetto::trace_processor {

ImportLogsTracker::ImportLogsTracker(TraceProcessorContext* context)
    : context_(context) {}

void ImportLogsTracker::RecordTokenizationLog(
    size_t stat_key,
    int64_t byte_offset,
    std::function<void(ArgsInserter&)> args_callback) {
  context_->global_import_logs_tracker->RecordTokenizationLog(
      context_->machine_id(), context_->trace_id(), stat_key, byte_offset,
      std::move(args_callback));
}

void ImportLogsTracker::RecordParserLog(
    size_t stat_key,
    int64_t timestamp,
    std::function<void(ArgsInserter&)> args_callback) {
  context_->global_import_logs_tracker->RecordParserLog(
      context_->machine_id(), context_->trace_id(), stat_key, timestamp,
      std::move(args_callback));
}

void ImportLogsTracker::RecordCollectionLog(
    size_t stat_key,
    int64_t timestamp,
    std::function<void(ArgsInserter&)> args_callback) {
  context_->global_import_logs_tracker->RecordCollectionLog(
      context_->machine_id(), context_->trace_id(), stat_key, timestamp,
      std::move(args_callback));
}

void ImportLogsTracker::RecordCollectionLog(
    size_t stat_key,
    std::function<void(ArgsInserter&)> args_callback) {
  context_->global_import_logs_tracker->RecordCollectionLog(
      context_->machine_id(), context_->trace_id(), stat_key,
      std::move(args_callback));
}

void ImportLogsTracker::RecordAnalysisLog(
    size_t stat_key,
    std::function<void(ArgsInserter&)> args_callback) {
  context_->global_import_logs_tracker->RecordAnalysisLog(
      context_->machine_id(), context_->trace_id(), stat_key,
      std::move(args_callback));
}

}  // namespace perfetto::trace_processor
