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

#ifndef SRC_TRACE_PROCESSOR_PLUGINS_ANDROID_PROCESS_STATE_ANDROID_SERVICE_STATE_TRACKER_H_
#define SRC_TRACE_PROCESSOR_PLUGINS_ANDROID_PROCESS_STATE_ANDROID_SERVICE_STATE_TRACKER_H_

#include <cstdint>
#include <map>
#include <optional>
#include <utility>
#include <vector>

#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/protozero/field.h"
#include "src/trace_processor/plugins/android_process_state/tables_py.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/util/descriptors.h"

namespace perfetto::trace_processor {
class TraceProcessorContext;
}  // namespace perfetto::trace_processor

namespace perfetto::trace_processor::android_process_state {

class AndroidProcessStateTracker;

// Tracks Android foreground services, service bindings, and isolated service
// group states from TrackEvent extensions (fg_service_state_changed_event and
// service_state_changed_event) and AndroidServiceStateSnapshot dumps, and
// synthesizes initial-state rows (is_initial = 1, ts = NULL) at finalization.
class AndroidServiceStateTracker {
 public:
  AndroidServiceStateTracker(
      TraceProcessorContext* context,
      AndroidProcessStateTracker* process_state_tracker,
      tables::AndroidFgsStateTable* fgs_state_table,
      tables::AndroidServiceConnectionStateTable* connection_state_table,
      tables::AndroidServiceGroupStateTable* service_group_state_table);

  // Handles service_state_changed_event and fg_service_state_changed_event
  // TrackEvent extensions at |ts|.
  void ParseServiceStateEvent(int64_t ts,
                              std::optional<StringId> event_name,
                              protozero::ConstBytes bytes);

  // Handles AndroidServiceStateSnapshot TracePacket at |ts|.
  void ParseServiceStateDump(int64_t ts, protozero::ConstBytes bytes);

  // Synthesizes per-entity initial-state rows (is_initial = 1, ts = NULL).
  void Finalize();

 private:
  using ServiceKey = std::pair<int32_t, StringId>;

  enum class EventKind {
    kFgsStart,
    kFgsStop,
    kFgsTypeChange,
    kBinding,
    kConnectionAdded,
    kConnectionFlagsChanged,
    kConnectionDead,
    kConnectionHostDied,
    kConnectionRemoved,
    kServiceGroupChanged,
    kServiceDestroy,
  };

  struct FgsStateValues {
    std::optional<UniquePid> upid;
    int32_t fgs_type = 0;
    std::optional<int64_t> fgs_start_ts;
  };

  struct ConnectionState {
    bool has_service_binding = false;
    bool has_flags_changed = false;
    std::vector<tables::AndroidServiceConnectionStateTable::Id>
        pending_host_upid_rows;
    // Initial-state fields derived from earliest/pre-death events.
    std::optional<tables::AndroidServiceConnectionStateTable::Row>
        earliest_event;
    // Earliest snapshot (populated once; CLONE wins over END).
    std::optional<tables::AndroidServiceConnectionStateTable::Row> snapshot;
  };

  struct ServiceGroupStateValues {
    std::optional<UniquePid> upid;
    int32_t connection_group = 0;
    int32_t connection_importance = 0;
  };

  // Fills host_upid on earlier connection rows emitted before the host spawned.
  void BackfillHostUpid(ConnectionState& st, UniquePid upid);
  // Decodes foreground_service_type bitmask into args on an FGS row.
  void AddFgsFlagsArgs(tables::AndroidFgsStateTable::Id id, int32_t fgs_type);
  // Decodes 32-bit and upper-32-bit bind flag bitmasks into args on a row.
  void AddConnectionFlagsArgs(tables::AndroidServiceConnectionStateTable::Id id,
                              std::optional<int32_t> bind_flags_32,
                              std::optional<int32_t> bind_flags_32_to_64);
  // Inserts is_initial = 1 connection rows from snapshots and earliest events.
  void EmitInitialConnectionRows();

  TraceProcessorContext* const context_;
  AndroidProcessStateTracker* const process_state_tracker_;
  tables::AndroidFgsStateTable* const fgs_state_table_;
  tables::AndroidServiceConnectionStateTable* const connection_state_table_;
  tables::AndroidServiceGroupStateTable* const service_group_state_table_;

  // Interned fallback string and arg key names for decoded flag bitmasks.
  const StringId empty_string_id_;
  const StringId foreground_service_type_id_;
  const StringId bind_flags_32_id_;
  const StringId bind_flags_32_to_64_id_;

  // Maps TrackEvent slice names (e.g. "fgs_start") to EventKind.
  base::FlatHashMap<StringId, EventKind> event_kinds_;

  DescriptorPool::CachedDescriptor fgs_type_cache_;
  DescriptorPool::CachedDescriptor bind_flags_32_cache_;
  DescriptorPool::CachedDescriptor bind_flags_32_to_64_cache_;

  // Finalize() state (std::map for deterministic row order):
  // First FGS event per service (nullopt suppresses initial row on fgs_start).
  std::map<ServiceKey, std::optional<FgsStateValues>> earliest_fgs_;
  // Earliest snapshot FGS state per service (fallback when no prior event).
  std::map<ServiceKey, std::optional<FgsStateValues>> fgs_dump_;
  // Per-bind_id tracking of earliest event, snapshot, and pending host upids.
  std::map<int32_t, ConnectionState> connections_;
  // Pre-change (group, importance) from the first group change per service.
  std::map<ServiceKey, ServiceGroupStateValues> earliest_group_change_;
  // Earliest snapshot (group, importance) per service (fallback).
  std::map<ServiceKey, ServiceGroupStateValues> service_group_dump_;
};

}  // namespace perfetto::trace_processor::android_process_state

#endif  // SRC_TRACE_PROCESSOR_PLUGINS_ANDROID_PROCESS_STATE_ANDROID_SERVICE_STATE_TRACKER_H_
