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

#include "src/trace_processor/plugins/android_process_state/android_service_state_parser.h"

#include <cstdint>
#include <optional>

#include "src/trace_processor/importers/common/stats_tracker.h"
#include "src/trace_processor/plugins/android_process_state/android_process_state_utils.h"
#include "src/trace_processor/storage/stats.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/slice_tables_py.h"
#include "src/trace_processor/types/trace_processor_context.h"

#include "protos/third_party/android/frameworks/base/proto/tracing/frameworks_base_trace_packet.pbzero.h"
#include "protos/third_party/android/frameworks/base/proto/tracing/frameworks_base_track_event.pbzero.h"

namespace perfetto::trace_processor::android_process_state {
namespace {
namespace fb = com::android::internal::pbzero;

template <typename T>
std::optional<T> OptionalField(bool present, T value) {
  return present ? std::make_optional(value) : std::nullopt;
}
}  // namespace

AndroidServiceStateParser::AndroidServiceStateParser(
    TraceProcessorContext* context,
    tables::AndroidServiceStateEventTable* event_table,
    tables::AndroidServiceStateSnapshotTable* snapshot_table)
    : context_(context),
      event_table_(event_table),
      snapshot_table_(snapshot_table),
      empty_string_id_(context->storage->InternString("")),
      unknown_process_logger_(context) {}

void AndroidServiceStateParser::ParseServiceStateEvent(
    int64_t ts,
    SliceId slice_id,
    protozero::ConstBytes bytes) {
  std::optional<StringId> event_name =
      context_->storage->slice_table()[slice_id].name();
  const char* source = event_name.has_value()
                           ? context_->storage->GetString(*event_name).c_str()
                           : "service_state_event";
  fb::AndroidServiceStateChangedEvent::Decoder p(bytes);

  tables::AndroidServiceStateEventTable::Row row;
  row.ts = ts;
  row.machine_id = context_->machine_id();
  row.slice_id = slice_id;
  row.upid = ResolveLiveProcess(context_, unknown_process_logger_, ts, source,
                                p.pid());
  row.uid = OptionalField(p.has_uid(), p.uid());
  row.component_name = p.component_name().size > 0
                           ? context_->storage->InternString(p.component_name())
                           : empty_string_id_;
  row.caller_upid = ResolveLiveProcess(context_, unknown_process_logger_, ts,
                                       source, p.caller_pid());
  row.caller_uid = OptionalField(p.has_caller_uid(), p.caller_uid());
  row.bind_id = OptionalField(p.has_bind_id(), p.bind_id());
  row.fgs_type = OptionalField(p.has_foreground_service_type(),
                               p.foreground_service_type());
  row.prev_fgs_type = OptionalField(p.has_prev_foreground_service_type(),
                                    p.prev_foreground_service_type());
  if (p.has_fgs_start_ns()) {
    row.fgs_start_ts = StartNsToTraceTime(context_, ts, source, "fgs_start_ns",
                                          row.upid, p.pid(), p.fgs_start_ns());
  }
  row.bind_flags_32 = OptionalField(p.has_bind_flags_32(), p.bind_flags_32());
  row.bind_flags_32_to_64 =
      OptionalField(p.has_bind_flags_32_to_64(), p.bind_flags_32_to_64());
  row.prev_bind_flags_32 =
      OptionalField(p.has_prev_bind_flags_32(), p.prev_bind_flags_32());
  row.prev_bind_flags_32_to_64 = OptionalField(p.has_prev_bind_flags_32_to_64(),
                                               p.prev_bind_flags_32_to_64());
  if (p.has_bind_start_ns()) {
    row.bind_start_ts =
        StartNsToTraceTime(context_, ts, source, "bind_start_ns", row.upid,
                           p.pid(), p.bind_start_ns());
  }
  row.connection_group =
      OptionalField(p.has_connection_group(), p.connection_group());
  row.connection_importance =
      OptionalField(p.has_connection_importance(), p.connection_importance());
  row.prev_connection_group =
      OptionalField(p.has_prev_connection_group(), p.prev_connection_group());
  row.prev_connection_importance = OptionalField(
      p.has_prev_connection_importance(), p.prev_connection_importance());
  event_table_->Insert(row);
}

void AndroidServiceStateParser::ParseServiceStateDump(
    int64_t ts,
    protozero::ConstBytes bytes) {
  fb::AndroidServiceStateSnapshot::Decoder dump(bytes);
  if (dump.omitted_connections() > 0) {
    context_->stats_tracker->IncrementStats(
        stats::android_service_state_snapshot_omitted_connections,
        dump.omitted_connections());
  }

  for (auto it = dump.record(); it; ++it) {
    fb::AndroidServiceStateSnapshot::Record::Decoder rec(*it);
    tables::AndroidServiceStateSnapshotTable::Row base_row;
    base_row.ts = ts;
    base_row.machine_id = context_->machine_id();
    base_row.host_upid = ResolveLiveProcess(context_, unknown_process_logger_,
                                            ts, "service_dump", rec.host_pid());
    base_row.uid = rec.uid();
    base_row.component_name =
        rec.component_name().size > 0
            ? context_->storage->InternString(rec.component_name())
            : empty_string_id_;
    base_row.start_requested = rec.start_requested();
    base_row.fg_required = rec.fg_required();
    base_row.is_foreground = rec.is_foreground();
    base_row.fgs_type = rec.foreground_service_type();
    if (rec.has_fgs_start_ns()) {
      base_row.fgs_start_ts = StartNsToTraceTime(
          context_, ts, "service_dump", "fgs_start_ns", base_row.host_upid,
          rec.host_pid(), rec.fgs_start_ns());
    }
    base_row.restart_pending = rec.restart_pending();
    base_row.connection_group = rec.connection_group();
    base_row.connection_importance = rec.connection_importance();

    bool has_connections = false;
    for (auto cit = rec.connection(); cit; ++cit) {
      has_connections = true;
      fb::AndroidServiceStateSnapshot::Record::Connection::Decoder conn(*cit);
      auto row = base_row;
      row.bind_id = conn.bind_id();
      row.client_upid =
          ResolveLiveProcess(context_, unknown_process_logger_, ts,
                             "service_dump", conn.client_pid());
      row.client_uid = conn.client_uid();
      row.bind_flags_32 = conn.bind_flags_32();
      row.bind_flags_32_to_64 = conn.bind_flags_32_to_64();
      row.service_dead = static_cast<uint32_t>(conn.service_dead());
      if (conn.has_bind_start_ns()) {
        row.bind_start_ts = StartNsToTraceTime(
            context_, ts, "service_dump", "bind_start_ns", base_row.host_upid,
            rec.host_pid(), conn.bind_start_ns());
      }
      snapshot_table_->Insert(row);
    }
    if (!has_connections) {
      snapshot_table_->Insert(base_row);
    }
  }
}

}  // namespace perfetto::trace_processor::android_process_state
