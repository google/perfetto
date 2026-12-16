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

#ifndef SRC_TRACE_PROCESSOR_IMPORTERS_ETW_STACK_WALK_TRACKER_H_
#define SRC_TRACE_PROCESSOR_IMPORTERS_ETW_STACK_WALK_TRACKER_H_

#include <cstdint>
#include <unordered_map>

#include "perfetto/protozero/field.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/profiler_tables_py.h"
#include "src/trace_processor/types/trace_processor_context.h"

namespace perfetto::protos::pbzero {
class EtwTraceEvent_Decoder;
}

namespace perfetto::trace_processor {

class PacketSequenceStateGeneration;

// A class to keep track of stack-walk events recorded by Event Tracing for
// Windows (ETW).
class StackWalkTracker {
 public:
  explicit StackWalkTracker(TraceProcessorContext* context);

  void ParseStackWalk(int64_t timestamp,
                      uint32_t cpu,
                      UniqueTid utid,
                      protozero::ConstBytes blob,
                      PacketSequenceStateGeneration* sequence_state);

  // Sets the timestamp and type of the most recent non-stack-walk ETW event,
  // so that any matching stack-walk events can be labeled with the event type.
  void SetLatestEvent(int64_t timestamp,
                      const protos::pbzero::EtwTraceEvent_Decoder& decoder);

 private:
  struct Event {
    int64_t timestamp = 0;
    StringId name = kNullStringId;
  };

  // Returns the name of the ETW event type represented by `decoder` (e.g.,
  // "DISK_IO" for a disk I/O event) as an interned string. Used to label the
  // event's corresponding call stack (if one exists).
  StringId GetEventName(
      const protos::pbzero::EtwTraceEvent_Decoder& decoder) const;

  // Combines the stacks referenced by `user_stack` and `kernel_stack` and adds
  // the combined stack to the call-site table. Returns the top of the combined
  // stack.
  CallsiteId AddCombinedStack(CallsiteId user_stack, CallsiteId kernel_stack);

  TraceProcessorContext* context_;

  // The most recent event seen in the trace. Used to label the event's
  // corresponding call stack (if one exists).
  Event latest_event_;

  // The most recent call-stack sample added to the stack-sample table, per
  // thread. Used to combine `StackWalk` stacks emitted for a single event
  // (kernel stacks and user stacks are emitted in separate `StackWalk` events).
  std::unordered_map<UniqueTid, tables::ProfilerSampleTable::Id>
      previous_stack_sample_per_thread_;

  // Strings interned in the constructor to improve performance.
  const StringId windows_etw_sample_source_;
  const StringId cswitch_event_name_;
  const StringId ready_thread_event_name_;
  const StringId meminfo_event_name_;
  const StringId file_io_event_name_;
  const StringId disk_io_event_name_;
};

}  // namespace perfetto::trace_processor

#endif  // SRC_TRACE_PROCESSOR_IMPORTERS_ETW_STACK_WALK_TRACKER_H_
