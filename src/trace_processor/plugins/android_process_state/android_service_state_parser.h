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

#ifndef SRC_TRACE_PROCESSOR_PLUGINS_ANDROID_PROCESS_STATE_ANDROID_SERVICE_STATE_PARSER_H_
#define SRC_TRACE_PROCESSOR_PLUGINS_ANDROID_PROCESS_STATE_ANDROID_SERVICE_STATE_PARSER_H_

#include <cstdint>

#include "perfetto/protozero/field.h"
#include "src/trace_processor/importers/android/unknown_process_logger.h"
#include "src/trace_processor/plugins/android_process_state/tables_py.h"
#include "src/trace_processor/storage/trace_storage.h"

namespace perfetto::trace_processor {
class TraceProcessorContext;
}  // namespace perfetto::trace_processor

namespace perfetto::trace_processor::android_process_state {

// Stateless parser that ingests AndroidServiceStateChangedEvent TrackEvent
// extensions and AndroidServiceStateSnapshot TracePackets into append-only
// intrinsic tables (initial-state synthesis and interval building live in SQL).
class AndroidServiceStateParser {
 public:
  AndroidServiceStateParser(
      TraceProcessorContext* context,
      tables::AndroidServiceStateEventTable* event_table,
      tables::AndroidServiceStateSnapshotTable* snapshot_table);

  // Ingests one service_state_changed_event / fg_service_state_changed_event
  // TrackEvent extension at |ts|, linked to |slice_id|.
  void ParseServiceStateEvent(int64_t ts,
                              SliceId slice_id,
                              protozero::ConstBytes bytes);

  // Ingests one AndroidServiceStateSnapshot TracePacket at |ts|.
  void ParseServiceStateDump(int64_t ts, protozero::ConstBytes bytes);

 private:
  TraceProcessorContext* const context_;
  tables::AndroidServiceStateEventTable* const event_table_;
  tables::AndroidServiceStateSnapshotTable* const snapshot_table_;
  const StringId empty_string_id_;
  UnknownProcessLogger unknown_process_logger_;
};

}  // namespace perfetto::trace_processor::android_process_state

#endif  // SRC_TRACE_PROCESSOR_PLUGINS_ANDROID_PROCESS_STATE_ANDROID_SERVICE_STATE_PARSER_H_
