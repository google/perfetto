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

#include "src/trace_processor/plugins/android_process_state/android_service_state_tracker.h"

#include <cstdint>
#include <optional>
#include <utility>

#include "src/trace_processor/importers/common/args_tracker.h"
#include "src/trace_processor/importers/common/stats_tracker.h"
#include "src/trace_processor/plugins/android_process_state/android_process_state_tracker.h"
#include "src/trace_processor/storage/stats.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/types/trace_processor_context.h"

#include "protos/third_party/android/frameworks/base/proto/tracing/frameworks_base_trace_packet.pbzero.h"
#include "protos/third_party/android/frameworks/base/proto/tracing/frameworks_base_track_event.pbzero.h"

namespace perfetto::trace_processor::android_process_state {
namespace {
namespace fb = com::android::internal::pbzero;

bool HasNonZero(std::optional<int32_t> mask) {
  return mask.has_value() && *mask != 0;
}
}  // namespace

AndroidServiceStateTracker::AndroidServiceStateTracker(
    TraceProcessorContext* context,
    AndroidProcessStateTracker* process_state_tracker,
    tables::AndroidFgsStateTable* fgs_state_table,
    tables::AndroidServiceConnectionStateTable* connection_state_table,
    tables::AndroidServiceGroupStateTable* service_group_state_table)
    : context_(context),
      process_state_tracker_(process_state_tracker),
      fgs_state_table_(fgs_state_table),
      connection_state_table_(connection_state_table),
      service_group_state_table_(service_group_state_table),
      empty_string_id_(context->storage->InternString("")),
      foreground_service_type_id_(
          context->storage->InternString("foreground_service_type")),
      bind_flags_32_id_(context->storage->InternString("bind_flags_32")),
      bind_flags_32_to_64_id_(
          context->storage->InternString("bind_flags_32_to_64")) {
  // Event slice names emitted by ActiveServices.java in frameworks/base.
  static constexpr std::pair<const char*, EventKind> kEventKinds[] = {
      {"fgs_start", EventKind::kFgsStart},
      {"fgs_stop", EventKind::kFgsStop},
      {"fgs_type_change", EventKind::kFgsTypeChange},
      {"service_binding", EventKind::kBinding},
      {"service_connection_added", EventKind::kConnectionAdded},
      {"service_connection_flags_changed", EventKind::kConnectionFlagsChanged},
      {"service_connection_dead", EventKind::kConnectionDead},
      {"service_connection_host_died", EventKind::kConnectionHostDied},
      {"service_connection_removed", EventKind::kConnectionRemoved},
      {"service_group_changed", EventKind::kServiceGroupChanged},
      {"service_destroy", EventKind::kServiceDestroy},
  };
  for (const auto& [name, kind] : kEventKinds) {
    event_kinds_.Insert(context->storage->InternString(name), kind);
  }
}

void AndroidServiceStateTracker::ParseServiceStateEvent(
    int64_t ts,
    std::optional<StringId> event_name,
    protozero::ConstBytes bytes) {
  const EventKind* kind_ptr =
      event_name ? event_kinds_.Find(*event_name) : nullptr;
  if (!kind_ptr) {
    return;
  }
  const EventKind kind = *kind_ptr;
  const char* source = context_->storage->GetString(*event_name).c_str();
  fb::AndroidServiceStateChangedEvent::Decoder p(bytes);

  // Note: events emitted after binder_died may reference a pid that has
  // already ended in ProcessTracker, in which case ResolveLiveProcess returns
  // std::nullopt.
  const std::optional<UniquePid> upid =
      process_state_tracker_->ResolveLiveProcess(ts, source, p.pid());
  const int32_t uid = p.uid();
  const StringId component_name =
      p.component_name().size > 0
          ? context_->storage->InternString(p.component_name())
          : empty_string_id_;
  const std::optional<UniquePid> caller_upid =
      process_state_tracker_->ResolveLiveProcess(ts, source, p.caller_pid());
  const std::optional<int32_t> caller_uid =
      p.has_caller_uid() ? std::make_optional(p.caller_uid()) : std::nullopt;

  switch (kind) {
    case EventKind::kFgsStart:
    case EventKind::kFgsStop:
    case EventKind::kFgsTypeChange: {
      const int32_t fgs_type = p.foreground_service_type();
      const std::optional<int64_t> fgs_start_ts =
          p.has_fgs_start_ns()
              ? process_state_tracker_->StartNsToTraceTime(
                    ts, source, "fgs_start_ns", upid, p.pid(), p.fgs_start_ns())
              : std::nullopt;
      tables::AndroidFgsStateTable::Row row;
      row.ts = ts;
      row.fgs_start_ts = fgs_start_ts;
      row.upid = upid;
      row.uid = uid;
      row.component_name = component_name;
      row.event_name = *event_name;
      row.fgs_type = fgs_type;
      row.caller_upid = caller_upid;
      row.caller_uid = caller_uid;
      AddFgsFlagsArgs(fgs_state_table_->Insert(row).id, fgs_type);
      if (kind == EventKind::kFgsStart) {
        earliest_fgs_.try_emplace(ServiceKey{uid, component_name},
                                  std::nullopt);
      } else {
        const int32_t initial_type = kind == EventKind::kFgsTypeChange
                                         ? p.prev_foreground_service_type()
                                         : fgs_type;
        earliest_fgs_.try_emplace(
            ServiceKey{uid, component_name},
            FgsStateValues{upid, initial_type, fgs_start_ts});
      }
      return;
    }

    case EventKind::kServiceGroupChanged:
    case EventKind::kServiceDestroy: {
      tables::AndroidServiceGroupStateTable::Row row;
      row.ts = ts;
      row.upid = upid;
      row.uid = uid;
      row.component_name = component_name;
      row.event_name = *event_name;
      row.caller_upid = caller_upid;
      row.caller_uid = caller_uid;
      if (kind == EventKind::kServiceGroupChanged) {
        row.connection_group = p.connection_group();
        row.connection_importance = p.connection_importance();
        earliest_group_change_.try_emplace(
            ServiceKey{uid, component_name},
            ServiceGroupStateValues{upid, p.prev_connection_group(),
                                    p.prev_connection_importance()});
      }
      service_group_state_table_->Insert(row);
      return;
    }

    case EventKind::kBinding:
    case EventKind::kConnectionAdded:
    case EventKind::kConnectionFlagsChanged:
    case EventKind::kConnectionDead:
    case EventKind::kConnectionHostDied:
    case EventKind::kConnectionRemoved: {
      const int32_t bind_id = p.bind_id();
      tables::AndroidServiceConnectionStateTable::Row row;
      row.ts = ts;
      row.bind_id = bind_id;
      row.host_upid = upid;
      row.host_uid = uid;
      row.component_name = component_name;
      row.client_upid = caller_upid;
      row.client_uid = caller_uid;
      row.event_name = *event_name;
      if (p.has_bind_start_ns()) {
        row.bind_start_ts = process_state_tracker_->StartNsToTraceTime(
            ts, source, "bind_start_ns", upid, p.pid(), p.bind_start_ns());
      }
      if (kind == EventKind::kBinding ||
          kind == EventKind::kConnectionFlagsChanged) {
        row.bind_flags_32 = p.bind_flags_32();
        row.bind_flags_32_to_64 = p.bind_flags_32_to_64();
      }
      const bool is_dead = kind == EventKind::kConnectionDead ||
                           kind == EventKind::kConnectionHostDied;
      const bool is_teardown = is_dead || kind == EventKind::kConnectionRemoved;
      if (kind == EventKind::kBinding || kind == EventKind::kConnectionAdded) {
        row.service_dead = 0u;
      } else if (is_dead) {
        row.service_dead = 1u;
      }
      const auto id = connection_state_table_->Insert(row).id;
      AddConnectionFlagsArgs(id, row.bind_flags_32, row.bind_flags_32_to_64);

      ConnectionState& st = connections_[bind_id];
      if (!st.earliest_event.has_value()) {
        auto& ef = st.earliest_event.emplace();
        ef.host_upid = upid;
        ef.host_uid = uid;
        ef.component_name = component_name;
        ef.client_upid = caller_upid;
        ef.client_uid = caller_uid;
        if (is_dead || kind == EventKind::kConnectionFlagsChanged) {
          ef.service_dead = 0u;
        }
      }
      if (kind == EventKind::kBinding) {
        st.has_service_binding = true;
      }
      if (upid.has_value()) {
        BackfillHostUpid(st, *upid);
      } else if (is_teardown) {
        st.pending_host_upid_rows.clear();
      } else if (p.pid() <= 0) {
        st.pending_host_upid_rows.push_back(id);
      }
      if (kind == EventKind::kConnectionFlagsChanged && !st.has_flags_changed) {
        st.has_flags_changed = true;
        st.earliest_event->bind_flags_32 = p.prev_bind_flags_32();
        st.earliest_event->bind_flags_32_to_64 = p.prev_bind_flags_32_to_64();
      }
      if (kind == EventKind::kConnectionRemoved &&
          row.bind_start_ts.has_value()) {
        st.earliest_event->bind_start_ts = row.bind_start_ts;
      }
      return;
    }
  }
}

void AndroidServiceStateTracker::ParseServiceStateDump(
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
    const std::optional<UniquePid> host_upid =
        process_state_tracker_->ResolveLiveProcess(ts, "service_dump",
                                                   rec.host_pid());
    const int32_t uid = rec.uid();
    const StringId component_name =
        rec.component_name().size > 0
            ? context_->storage->InternString(rec.component_name())
            : empty_string_id_;
    const ServiceKey key{uid, component_name};

    if (rec.connection_group() != 0 || rec.connection_importance() != 0) {
      service_group_dump_.try_emplace(
          key, ServiceGroupStateValues{host_upid, rec.connection_group(),
                                       rec.connection_importance()});
    }

    if (rec.is_foreground()) {
      const std::optional<int64_t> fgs_start_ts =
          rec.has_fgs_start_ns()
              ? process_state_tracker_->StartNsToTraceTime(
                    ts, "service_dump", "fgs_start_ns", host_upid,
                    rec.host_pid(), rec.fgs_start_ns())
              : std::nullopt;
      fgs_dump_.try_emplace(
          key, FgsStateValues{host_upid, rec.foreground_service_type(),
                              fgs_start_ts});
    }

    for (auto cit = rec.connection(); cit; ++cit) {
      fb::AndroidServiceStateSnapshot::Record::Connection::Decoder conn(*cit);
      ConnectionState& st = connections_[conn.bind_id()];
      if (!st.snapshot.has_value()) {
        auto& snap = st.snapshot.emplace();
        snap.host_upid = host_upid;
        snap.host_uid = uid;
        snap.component_name = component_name;
        snap.client_upid = process_state_tracker_->ResolveLiveProcess(
            ts, "service_dump", conn.client_pid());
        snap.client_uid = conn.client_uid();
        snap.bind_flags_32 = conn.bind_flags_32();
        snap.bind_flags_32_to_64 = conn.bind_flags_32_to_64();
        snap.service_dead = static_cast<uint32_t>(conn.service_dead());
        if (conn.has_bind_start_ns()) {
          snap.bind_start_ts = process_state_tracker_->StartNsToTraceTime(
              ts, "service_dump", "bind_start_ns", host_upid, rec.host_pid(),
              conn.bind_start_ns());
        }
      }
      if (host_upid.has_value()) {
        BackfillHostUpid(st, *host_upid);
      }
    }
  }
}

void AndroidServiceStateTracker::BackfillHostUpid(ConnectionState& st,
                                                  UniquePid upid) {
  for (auto row_id : st.pending_host_upid_rows) {
    (*connection_state_table_)[row_id].set_host_upid(upid);
  }
  st.pending_host_upid_rows.clear();
}

void AndroidServiceStateTracker::AddFgsFlagsArgs(
    tables::AndroidFgsStateTable::Id id,
    int32_t fgs_type) {
  if (fgs_type == 0) {
    return;
  }
  auto inserter = context_->args_tracker->AddArgsTo(fgs_state_table_, id);
  process_state_tracker_->EmitDecodedFlags(
      inserter, foreground_service_type_id_, "foreground_service_type",
      fgs_type_cache_, ".com.android.internal.ForegroundServiceTypeFlag",
      fgs_type);
}

void AndroidServiceStateTracker::AddConnectionFlagsArgs(
    tables::AndroidServiceConnectionStateTable::Id id,
    std::optional<int32_t> bind_flags_32,
    std::optional<int32_t> bind_flags_32_to_64) {
  if (!HasNonZero(bind_flags_32) && !HasNonZero(bind_flags_32_to_64)) {
    return;
  }
  auto inserter =
      context_->args_tracker->AddArgsTo(connection_state_table_, id);
  if (HasNonZero(bind_flags_32)) {
    process_state_tracker_->EmitDecodedFlags(
        inserter, bind_flags_32_id_, "bind_flags_32", bind_flags_32_cache_,
        ".com.android.internal.ServiceBindFlag", *bind_flags_32);
  }
  if (HasNonZero(bind_flags_32_to_64)) {
    process_state_tracker_->EmitDecodedFlags(
        inserter, bind_flags_32_to_64_id_, "bind_flags_32_to_64",
        bind_flags_32_to_64_cache_,
        ".com.android.internal.ServiceBindFlagLongBits", *bind_flags_32_to_64);
  }
}

void AndroidServiceStateTracker::Finalize() {
  earliest_fgs_.merge(fgs_dump_);
  for (const auto& [key, v] : earliest_fgs_) {
    if (!v.has_value()) {
      continue;
    }
    tables::AndroidFgsStateTable::Row row;
    row.fgs_start_ts = v->fgs_start_ts;
    row.upid = v->upid;
    row.uid = key.first;
    row.component_name = key.second;
    row.fgs_type = v->fgs_type;
    row.is_initial = 1;
    AddFgsFlagsArgs(fgs_state_table_->Insert(row).id, v->fgs_type);
  }

  EmitInitialConnectionRows();

  earliest_group_change_.merge(service_group_dump_);
  for (const auto& [key, v] : earliest_group_change_) {
    tables::AndroidServiceGroupStateTable::Row row;
    row.upid = v.upid;
    row.uid = key.first;
    row.component_name = key.second;
    row.connection_group = v.connection_group;
    row.connection_importance = v.connection_importance;
    row.is_initial = 1;
    service_group_state_table_->Insert(row);
  }
}

void AndroidServiceStateTracker::EmitInitialConnectionRows() {
  for (const auto& [bind_id, st] : connections_) {
    if (st.has_service_binding ||
        (!st.earliest_event.has_value() && !st.snapshot.has_value())) {
      continue;
    }

    // Seed from the earliest snapshot, then overlay earliest/pre-death event
    // fields (events take precedence for host_upid, service_dead, and prev_*
    // flags; snapshot fills fields the events don't carry).
    auto row =
        st.snapshot.value_or(tables::AndroidServiceConnectionStateTable::Row{});
    row.bind_id = bind_id;
    row.is_initial = 1;
    if (st.earliest_event.has_value()) {
      const auto& ef = *st.earliest_event;
      row.host_upid = ef.host_upid;
      row.service_dead = ef.service_dead;
      row.host_uid = ef.host_uid;
      if (ef.component_name != empty_string_id_ || !st.snapshot.has_value()) {
        row.component_name = ef.component_name;
      }
      if (ef.client_upid.has_value()) {
        row.client_upid = ef.client_upid;
      }
      if (ef.client_uid.has_value()) {
        row.client_uid = ef.client_uid;
      }
      if (ef.bind_start_ts.has_value()) {
        row.bind_start_ts = ef.bind_start_ts;
      }
      if (st.has_flags_changed) {
        row.bind_flags_32 = ef.bind_flags_32;
        row.bind_flags_32_to_64 = ef.bind_flags_32_to_64;
      }
    }

    AddConnectionFlagsArgs(connection_state_table_->Insert(row).id,
                           row.bind_flags_32, row.bind_flags_32_to_64);
  }
}

}  // namespace perfetto::trace_processor::android_process_state
