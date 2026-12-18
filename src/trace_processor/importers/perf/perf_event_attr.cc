/*
 * Copyright (C) 2024 The Android Open Source Project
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

#include "src/trace_processor/importers/perf/perf_event_attr.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <memory>
#include <optional>

#include "perfetto/base/compiler.h"
#include "perfetto/ext/base/string_view.h"
#include "protos/perfetto/common/builtin_clock.pbzero.h"
#include "src/trace_processor/importers/common/args_tracker.h"
#include "src/trace_processor/importers/common/track_tracker.h"
#include "src/trace_processor/importers/common/tracks.h"
#include "src/trace_processor/importers/common/tracks_common.h"
#include "src/trace_processor/importers/perf/perf_counter.h"
#include "src/trace_processor/importers/perf/perf_event.h"
#include "src/trace_processor/importers/perf/reader.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/profiler_tables_py.h"
#include "src/trace_processor/tables/track_tables_py.h"
#include "src/trace_processor/types/trace_processor_context.h"
#include "src/trace_processor/types/variadic.h"
#include "src/trace_processor/util/clock_synchronizer.h"

namespace perfetto::trace_processor::perf_importer {
namespace {

uint8_t RevByte(uint8_t b) {
  int rev = (b >> 4) | ((b & 0xf) << 4);
  rev = ((rev & 0xcc) >> 2) | ((rev & 0x33) << 2);
  rev = ((rev & 0xaa) >> 1) | ((rev & 0x55) << 1);
  return static_cast<uint8_t>(rev);
}

void SwapBitfield(uint8_t* p, size_t len) {
  for (size_t i = 0; i < len; i++) {
    *p = RevByte(*p);
    p++;
  }
}

}  // namespace

perf_event_attr ByteSwap(perf_event_attr v) {
  v.type = ByteSwap(v.type);
  v.size = ByteSwap(v.size);
  v.config = ByteSwap(v.config);
  v.sample_period = ByteSwap(v.sample_period);
  v.sample_type = ByteSwap(v.sample_type);
  v.read_format = ByteSwap(v.read_format);
  SwapBitfield(reinterpret_cast<uint8_t*>(&v.read_format + 1),
               sizeof(uint64_t));
  // Undo the bit reversal within the only multi-bit flag.
  v.precise_ip = ((v.precise_ip & 1u) << 1) | (v.precise_ip >> 1);
  v.wakeup_events = ByteSwap(v.wakeup_events);
  v.bp_type = ByteSwap(v.bp_type);
  v.bp_addr = ByteSwap(v.bp_addr);
  v.bp_len = ByteSwap(v.bp_len);
  v.branch_sample_type = ByteSwap(v.branch_sample_type);
  v.sample_regs_user = ByteSwap(v.sample_regs_user);
  v.sample_stack_user = ByteSwap(v.sample_stack_user);
  v.clockid = ByteSwap(v.clockid);
  v.sample_regs_intr = ByteSwap(v.sample_regs_intr);
  v.aux_watermark = ByteSwap(v.aux_watermark);
  v.sample_max_stack = ByteSwap(v.sample_max_stack);
  v.aux_sample_size = ByteSwap(v.aux_sample_size);
  v.sig_data = ByteSwap(v.sig_data);
  v.config3 = ByteSwap(v.config3);
  return v;
}

namespace {

constexpr auto kBytesPerField = 8;

size_t CountSetFlags(uint64_t sample_type) {
  return static_cast<size_t>(PERFETTO_POPCOUNT(sample_type));
}

std::optional<size_t> TimeOffsetFromEndOfNonSampleRecord(
    const perf_event_attr& attr) {
  constexpr uint64_t kFlagsFromTimeToEnd =
      PERF_SAMPLE_TIME | PERF_SAMPLE_ID | PERF_SAMPLE_STREAM_ID |
      PERF_SAMPLE_CPU | PERF_SAMPLE_IDENTIFIER;
  if (!attr.sample_id_all || !(attr.sample_type & PERF_SAMPLE_TIME)) {
    return std::nullopt;
  }
  return CountSetFlags(attr.sample_type & kFlagsFromTimeToEnd) * kBytesPerField;
}

std::optional<size_t> TimeOffsetFromStartOfSampleRecord(
    const perf_event_attr& attr) {
  constexpr uint64_t kFlagsFromStartToTime =
      PERF_SAMPLE_IDENTIFIER | PERF_SAMPLE_IP | PERF_SAMPLE_TID;
  if (!(attr.sample_type & PERF_SAMPLE_TIME)) {
    return std::nullopt;
  }
  return CountSetFlags(attr.sample_type & kFlagsFromStartToTime) *
         kBytesPerField;
}

std::optional<size_t> IdOffsetFromStartOfSampleRecord(
    const perf_event_attr& attr) {
  constexpr uint64_t kFlagsFromStartToId = PERF_SAMPLE_IDENTIFIER |
                                           PERF_SAMPLE_IP | PERF_SAMPLE_TID |
                                           PERF_SAMPLE_TIME | PERF_SAMPLE_ADDR;

  if (attr.sample_type & PERF_SAMPLE_IDENTIFIER) {
    return 0;
  }

  if (attr.sample_type & PERF_SAMPLE_ID) {
    return CountSetFlags(attr.sample_type & kFlagsFromStartToId) *
           kBytesPerField;
  }
  return std::nullopt;
}

std::optional<size_t> IdOffsetFromEndOfNonSampleRecord(
    const perf_event_attr& attr) {
  constexpr uint64_t kFlagsFromIdToEnd =
      PERF_SAMPLE_ID | PERF_SAMPLE_STREAM_ID | PERF_SAMPLE_CPU |
      PERF_SAMPLE_IDENTIFIER;

  if (attr.sample_type & PERF_SAMPLE_IDENTIFIER) {
    return kBytesPerField;
  }

  if (attr.sample_type & PERF_SAMPLE_ID) {
    return CountSetFlags(attr.sample_type & kFlagsFromIdToEnd) * kBytesPerField;
  }

  return std::nullopt;
}

size_t GetSampleIdSize(const perf_event_attr& attr) {
  constexpr uint64_t kSampleIdFlags = PERF_SAMPLE_TID | PERF_SAMPLE_TIME |
                                      PERF_SAMPLE_ID | PERF_SAMPLE_STREAM_ID |
                                      PERF_SAMPLE_CPU | PERF_SAMPLE_IDENTIFIER;
  return CountSetFlags(attr.sample_type & kSampleIdFlags) * kBytesPerField;
}

ClockTracker::ClockId ExtractClockId(const perf_event_attr& attr) {
  if (!attr.use_clockid) {
    return ClockId::Machine(protos::pbzero::BUILTIN_CLOCK_PERF);
  }
  switch (attr.clockid) {
    // Linux perf uses the values in <time.h> not sure if these are portable
    // across platforms, so using the actual values here just in case.
    case 0:  // CLOCK_REALTIME
      return ClockId::Machine(protos::pbzero::BUILTIN_CLOCK_REALTIME);
    case 1:  // CLOCK_MONOTONIC
      return ClockId::Machine(protos::pbzero::BUILTIN_CLOCK_MONOTONIC);
    case 4:  // CLOCK_MONOTONIC_RAW
      return ClockId::Machine(protos::pbzero::BUILTIN_CLOCK_MONOTONIC_RAW);
    case 5:  // CLOCK_REALTIME_COARSE
      return ClockId::Machine(protos::pbzero::BUILTIN_CLOCK_REALTIME_COARSE);
    case 6:  // CLOCK_MONOTONIC_COARSE
      return ClockId::Machine(protos::pbzero::BUILTIN_CLOCK_MONOTONIC_COARSE);
    case 7:  // CLOCK_BOOTTIME
      return ClockId::Machine(protos::pbzero::BUILTIN_CLOCK_BOOTTIME);
    default:
      return ClockId::Machine(protos::pbzero::BUILTIN_CLOCK_UNKNOWN);
  }
}
}  // namespace

PerfEventAttr::PerfEventAttr(TraceProcessorContext* context,
                             tables::ProfilerSessionTable::Id perf_session_id,
                             perf_event_attr attr)
    : context_(context),
      clock_id_(ExtractClockId(attr)),
      perf_session_id_(perf_session_id),
      attr_(attr),
      time_offset_from_start_(TimeOffsetFromStartOfSampleRecord(attr_)),
      time_offset_from_end_(TimeOffsetFromEndOfNonSampleRecord(attr_)),
      id_offset_from_start_(IdOffsetFromStartOfSampleRecord(attr_)),
      id_offset_from_end_(IdOffsetFromEndOfNonSampleRecord(attr_)),
      sample_id_size_(GetSampleIdSize(attr_)) {}

PerfEventAttr::~PerfEventAttr() = default;

PerfCounter& PerfEventAttr::GetOrCreateCounter(std::optional<uint32_t> cpu,
                                               UniqueTid utid) {
  if (!counter_scope_.has_value()) {
    // Backwards compatibility fallback when neither PERF_RECORD_ID_INDEX nor
    // SIMPLEPERF_META_INFO is present in the trace.
    return GetOrCreateCpuCounter(cpu);
  }
  switch (*counter_scope_) {
    case CounterScope::kThreadAndCpu:
      return cpu.has_value() ? GetOrCreateThreadCpuCounter(utid, *cpu)
                             : GetOrCreateThreadCounter(utid);
    case CounterScope::kThread:
      return GetOrCreateThreadCounter(utid);
    case CounterScope::kCpu:
      return GetOrCreateCpuCounter(cpu);
    case CounterScope::kGlobal:
      return GetOrCreateCpuCounter(std::nullopt);
  }
  PERFETTO_FATAL("For GCC");
}

PerfCounter& PerfEventAttr::GetOrCreateCpuCounter(std::optional<uint32_t> cpu) {
  if (cpu.has_value()) {
    auto [it, inserted] = cpu_counters_.Insert(*cpu, std::nullopt);
    if (inserted) {
      it->emplace(CreateCpuCounter(*cpu));
    }
    return **it;
  }
  if (!global_counter_.has_value()) {
    global_counter_.emplace(CreateGlobalCounter());
  }
  return *global_counter_;
}

PerfCounter& PerfEventAttr::GetOrCreateThreadCounter(UniqueTid utid) {
  auto [it, inserted] = thread_counters_.Insert(utid, std::nullopt);
  if (inserted) {
    it->emplace(CreateThreadCounter(utid));
  }
  return **it;
}

PerfCounter& PerfEventAttr::GetOrCreateThreadCpuCounter(UniqueTid utid,
                                                        uint32_t cpu) {
  auto [it, inserted] =
      thread_cpu_counters_.Insert(std::make_pair(utid, cpu), std::nullopt);
  if (inserted) {
    it->emplace(CreateThreadCpuCounter(utid, cpu));
  }
  return **it;
}

PerfCounter PerfEventAttr::CreateGlobalCounter() const {
  base::StringView name(event_name_);
  TrackId track_id = context_->track_tracker->InternTrack(
      tracks::kPerfGlobalCounterBlueprint,
      tracks::Dimensions(perf_session_id_.value, name),
      tracks::DynamicName(context_->storage->InternString(name)),
      [this](ArgsInserter& inserter) {
        inserter.AddArg(context_->storage->InternString("is_timebase"),
                        Variadic::Boolean(is_timebase()));
      });
  return {context_->storage->mutable_counter_table(), track_id, is_timebase()};
}

PerfCounter PerfEventAttr::CreateCpuCounter(uint32_t cpu) const {
  base::StringView name(event_name_);
  TrackId track_id = context_->track_tracker->InternTrack(
      tracks::kPerfCpuCounterBlueprint,
      tracks::Dimensions(cpu, perf_session_id_.value, name),
      tracks::DynamicName(context_->storage->InternString(name)),
      [this](ArgsInserter& inserter) {
        inserter.AddArg(context_->storage->InternString("is_timebase"),
                        Variadic::Boolean(is_timebase()));
      });
  return {context_->storage->mutable_counter_table(), track_id, is_timebase()};
}

PerfCounter PerfEventAttr::CreateThreadCounter(UniqueTid utid) const {
  base::StringView name(event_name_);
  TrackId track_id = context_->track_tracker->InternTrack(
      tracks::kPerfThreadCounterBlueprint,
      tracks::Dimensions(utid, perf_session_id_.value, name),
      tracks::DynamicName(context_->storage->InternString(name)),
      [this](ArgsInserter& inserter) {
        inserter.AddArg(context_->storage->InternString("is_timebase"),
                        Variadic::Boolean(is_timebase()));
      });
  return {context_->storage->mutable_counter_table(), track_id, is_timebase()};
}

PerfCounter PerfEventAttr::CreateThreadCpuCounter(UniqueTid utid,
                                                  uint32_t cpu) const {
  base::StringView name(event_name_);
  TrackId track_id = context_->track_tracker->InternTrack(
      tracks::kPerfThreadCpuCounterBlueprint,
      tracks::Dimensions(utid, cpu, perf_session_id_.value, name),
      tracks::DynamicName(context_->storage->InternString(name)),
      [this](ArgsInserter& inserter) {
        inserter.AddArg(context_->storage->InternString("is_timebase"),
                        Variadic::Boolean(is_timebase()));
      });
  return {context_->storage->mutable_counter_table(), track_id, is_timebase()};
}

}  // namespace perfetto::trace_processor::perf_importer
