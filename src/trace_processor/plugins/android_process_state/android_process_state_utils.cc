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

#include "src/trace_processor/plugins/android_process_state/android_process_state_utils.h"

#include <cstdint>
#include <optional>

#include "src/trace_processor/importers/common/args_tracker.h"
#include "src/trace_processor/importers/common/clock_tracker.h"
#include "src/trace_processor/importers/common/import_logs_tracker.h"
#include "src/trace_processor/importers/common/process_tracker.h"
#include "src/trace_processor/storage/stats.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/metadata_tables_py.h"
#include "src/trace_processor/types/trace_processor_context.h"
#include "src/trace_processor/types/variadic.h"

#include "protos/perfetto/common/builtin_clock.pbzero.h"

namespace perfetto::trace_processor::android_process_state {
namespace {

void RecordInvalidStartTs(TraceProcessorContext* context,
                          int64_t event_ts,
                          const char* reason,
                          const char* source,
                          const char* field,
                          std::optional<UniquePid> upid,
                          int64_t raw_pid,
                          int64_t start_ns,
                          std::optional<int64_t> start_ts) {
  TraceStorage* storage = context->storage.get();
  int64_t pid =
      upid.has_value() ? storage->process_table()[*upid].pid() : raw_pid;
  context->import_logs_tracker->RecordParserLog(
      stats::android_process_state_invalid_start_ts, event_ts,
      [&](ArgsInserter& inserter) {
        inserter.AddArg(storage->InternString("reason"),
                        Variadic::String(storage->InternString(reason)));
        inserter.AddArg(storage->InternString("source"),
                        Variadic::String(storage->InternString(source)));
        inserter.AddArg(storage->InternString("field"),
                        Variadic::String(storage->InternString(field)));
        inserter.AddArg(storage->InternString("pid"), Variadic::Integer(pid));
        if (upid.has_value()) {
          inserter.AddArg(storage->InternString("upid"),
                          Variadic::Integer(static_cast<int64_t>(*upid)));
        }
        inserter.AddArg(storage->InternString("event_ts"),
                        Variadic::Integer(event_ts));
        inserter.AddArg(storage->InternString("start_ns"),
                        Variadic::Integer(start_ns));
        if (start_ts.has_value()) {
          inserter.AddArg(storage->InternString("start_ts"),
                          Variadic::Integer(*start_ts));
        }
      });
}

}  // namespace

std::optional<UniquePid> ResolveLiveProcess(
    TraceProcessorContext* context,
    UnknownProcessLogger& unknown_process_logger,
    int64_t ts,
    const char* source,
    int64_t pid,
    protozero::ConstChars process_name,
    std::optional<int64_t> start_seq_id) {
  if (pid <= 0) {
    return std::nullopt;
  }
  std::optional<UniquePid> upid =
      context->process_tracker->GetProcessOrNull(static_cast<uint32_t>(pid));
  if (!upid) {
    unknown_process_logger.Record(ts, source, pid, process_name, start_seq_id);
  }
  return upid;
}

std::optional<int64_t> StartNsToTraceTime(TraceProcessorContext* context,
                                          int64_t event_ts,
                                          const char* source,
                                          const char* field,
                                          std::optional<UniquePid> upid,
                                          int64_t raw_pid,
                                          int64_t boottime_ns) {
  if (boottime_ns == 0) {
    return std::nullopt;
  }
  if (boottime_ns < 0) {
    RecordInvalidStartTs(context, event_ts, "negative", source, field, upid,
                         raw_pid, boottime_ns, /*start_ts=*/std::nullopt);
    return std::nullopt;
  }
  std::optional<int64_t> start_ts = context->clock_tracker->ToTraceTime(
      ClockTracker::ClockId::Machine(protos::pbzero::BUILTIN_CLOCK_BOOTTIME),
      boottime_ns);
  if (start_ts && *start_ts > event_ts) {
    RecordInvalidStartTs(context, event_ts, "after_event", source, field, upid,
                         raw_pid, boottime_ns, start_ts);
    return std::nullopt;
  }
  return start_ts;
}

}  // namespace perfetto::trace_processor::android_process_state
