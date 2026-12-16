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

#include "src/trace_processor/importers/etw/stack_walk_tracker.h"

#include <cstdint>
#include <optional>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/protozero/field.h"
#include "protos/perfetto/trace/etw/etw.pbzero.h"
#include "protos/perfetto/trace/etw/etw_event.pbzero.h"
#include "src/trace_processor/importers/common/cpu_tracker.h"
#include "src/trace_processor/importers/common/profiler_sample_tracker.h"
#include "src/trace_processor/importers/common/stack_profile_tracker.h"
#include "src/trace_processor/importers/proto/packet_sequence_state_generation.h"
#include "src/trace_processor/importers/proto/stack_profile_sequence_state.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/profiler_tables_py.h"
#include "src/trace_processor/types/trace_processor_context.h"

namespace perfetto::trace_processor {

StackWalkTracker::StackWalkTracker(TraceProcessorContext* context)
    : context_(context),
      windows_etw_sample_source_(
          context_->storage->InternString("windows.etw")),
      cswitch_event_name_(context_->storage->InternString("CSWITCH")),
      ready_thread_event_name_(context_->storage->InternString("READY_THREAD")),
      meminfo_event_name_(context_->storage->InternString("MEMINFO")),
      file_io_event_name_(context_->storage->InternString("FILE_IO")),
      disk_io_event_name_(context_->storage->InternString("DISK_IO")) {}

void StackWalkTracker::SetLatestEvent(
    int64_t timestamp,
    const protos::pbzero::EtwTraceEvent::Decoder& decoder) {
  latest_event_ = {timestamp, GetEventName(decoder)};
}

StringId StackWalkTracker::GetEventName(
    const protos::pbzero::EtwTraceEvent::Decoder& decoder) const {
  if (decoder.has_c_switch()) {
    return cswitch_event_name_;
  }
  if (decoder.has_ready_thread()) {
    return ready_thread_event_name_;
  }
  if (decoder.has_mem_info()) {
    return meminfo_event_name_;
  }
  if (decoder.has_disk_io()) {
    return disk_io_event_name_;
  }
  if (decoder.has_file_io_create() || decoder.has_file_io_dir_enum() ||
      decoder.has_file_io_info() || decoder.has_file_io_read_write() ||
      decoder.has_file_io_simple_op() || decoder.has_file_io_op_end() ||
      decoder.has_file_io_path_operation()) {
    return file_io_event_name_;
  }
  return kNullStringId;
}

CallsiteId StackWalkTracker::AddCombinedStack(CallsiteId user_stack,
                                              CallsiteId kernel_stack) {
  const auto& callsites = context_->storage->stack_profile_callsite_table();

  // Walk the kernel stack and add each frame to a vector, so the frames can be
  // appended to the user stack starting from the base of the stack
  // (`CallsiteId`s are linked lists starting at the top of the stack).
  std::vector<FrameId> kernel_frames;
  std::optional<CallsiteId> position = kernel_stack;
  while (position.has_value()) {
    auto frame = callsites[position.value()];
    kernel_frames.push_back(frame.frame_id());
    position = frame.parent_id();
  }

  // Append `kernel_frames` to the top of the user stack.
  CallsiteId combined_id = user_stack;
  uint32_t insert_position = callsites[user_stack].depth() + 1;
  for (auto it = kernel_frames.rbegin(); it != kernel_frames.rend(); ++it) {
    combined_id = context_->stack_profile_tracker->InternCallsite(
        combined_id, *it, insert_position++);
  }

  // Return the top of the combined stack.
  return combined_id;
}

void StackWalkTracker::ParseStackWalk(
    int64_t timestamp,
    uint32_t cpu,
    UniqueTid utid,
    protozero::ConstBytes blob,
    PacketSequenceStateGeneration* sequence_state) {
  protos::pbzero::StackWalkEtwEvent::Decoder event(blob);
  if (!sequence_state || !event.has_callstack_iid()) {
    return;
  }

  // Add the call stack from `event` to the stack-profile tables.
  std::optional<UniquePid> upid =
      context_->storage->thread_table()[utid].upid();
  auto* stack_profile_state =
      sequence_state->GetCustomState<StackProfileSequenceState>();
  std::optional<CallsiteId> callsite_id =
      stack_profile_state->FindOrInsertCallstack(sequence_state, upid,
                                                 event.callstack_iid());
  if (!callsite_id.has_value()) {
    return;
  }

  // If the previous stack sample for this thread has the same timestamp as this
  // call stack, combine them. Windows often emits separate kernel and user
  // `StackWalk` events for a single ETW event (kernel-mode stack first, then
  // user-mode stack).
  auto it = previous_stack_sample_per_thread_.find(utid);
  if (it != previous_stack_sample_per_thread_.end()) {
    // Get the previous stack sample from the sample table.
    const tables::ProfilerSampleTable::Id previous_sample_id = it->second;
    auto& samples = *context_->storage->mutable_profiler_sample_table();
    tables::ProfilerSampleTable::RowReference previous_sample =
        samples[previous_sample_id];
    if (previous_sample.ts() == timestamp) {
      PERFETTO_DCHECK(previous_sample.callsite_id().has_value());
      // The user-mode stack calls the kernel-mode stack.
      auto combined_callsite_id = AddCombinedStack(
          callsite_id.value(), previous_sample.callsite_id().value());
      previous_sample.set_callsite_id(combined_callsite_id);
      previous_stack_sample_per_thread_.erase(it);
      return;
    }
  }

  // Set the new sample's fields (timestamp, call stack, etc.) and add it to the
  // stack-sample tables.
  tables::ProfilerSampleTable::Row row;
  row.ts = timestamp;
  row.source = windows_etw_sample_source_;
  row.task_context_id = context_->profiler_sample_tracker->InternTaskContext(
      tables::ProfilerTaskContextTable::Row{upid, utid});
  row.execution_context_id =
      context_->profiler_sample_tracker->InternExecutionContext(
          tables::ProfilerExecutionContextTable::Row{
              context_->cpu_tracker->GetOrCreateCpu(cpu).value});
  row.callsite_id = *callsite_id;
  // Set the `StackWalk` event's corresponding event type as its name
  // to make it easily identifiable in the UI and tables.
  if (latest_event_.timestamp == timestamp &&
      latest_event_.name != kNullStringId) {
    row.name = latest_event_.name;
  }
  previous_stack_sample_per_thread_[utid] =
      context_->profiler_sample_tracker->AddSample(row);
}

}  // namespace perfetto::trace_processor
