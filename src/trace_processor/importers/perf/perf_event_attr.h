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

#ifndef SRC_TRACE_PROCESSOR_IMPORTERS_PERF_PERF_EVENT_ATTR_H_
#define SRC_TRACE_PROCESSOR_IMPORTERS_PERF_PERF_EVENT_ATTR_H_

#include <sys/types.h>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/trace_processor/ref_counted.h"
#include "src/trace_processor/importers/common/clock_tracker.h"
#include "src/trace_processor/importers/perf/perf_counter.h"
#include "src/trace_processor/importers/perf/perf_event.h"
#include "src/trace_processor/tables/profiler_tables_py.h"

namespace perfetto::trace_processor {

class TraceProcessorContext;

namespace perf_importer {

enum class CounterScope {
  kGlobal,
  kCpu,
  kThread,
  kThreadAndCpu,
};

// Wrapper around a `perf_event_attr` object that add some helper methods.
class PerfEventAttr : public RefCounted {
 public:
  PerfEventAttr(TraceProcessorContext* context,
                tables::ProfilerSessionTable::Id perf_session_id_,
                perf_event_attr attr);
  ~PerfEventAttr();
  uint32_t type() const { return attr_.type; }
  uint64_t config() const { return attr_.config; }
  uint64_t sample_type() const { return attr_.sample_type; }
  uint64_t read_format() const { return attr_.read_format; }
  bool sample_id_all() const { return !!attr_.sample_id_all; }

  // Returns period if set.
  std::optional<uint64_t> sample_period() const {
    // attr_.freq tells whether attr_.sample_period or attr_.sample_freq is set.
    return attr_.freq ? std::nullopt : std::make_optional(attr_.sample_period);
  }

  // Returns frequency if set.
  std::optional<uint64_t> sample_freq() const {
    // attr_.freq tells whether attr_.sample_period or attr_.sample_freq is set.
    return attr_.freq ? std::make_optional(attr_.sample_freq) : std::nullopt;
  }

  // Offset from the end of a record's payload to the time filed (if present).
  // To be used with non `PERF_RECORD_SAMPLE` records
  std::optional<size_t> time_offset_from_end() const {
    return time_offset_from_end_;
  }

  // Offset from the start of a record's payload to the time filed (if present).
  // To be used with `PERF_RECORD SAMPLE` records
  std::optional<size_t> time_offset_from_start() const {
    return time_offset_from_start_;
  }

  // Offsets from start and end of record payload to the id field. These offsets
  // are used to determine the event_id and thus the perf_event_attr value of a
  // record. During tokenization we need to determine the `sample_type` to be
  // able to later parse the record. The `sample_type` is stored in the
  // `perf_event_attr` structure.

  // To be used with PERF_SAMPLE_RECORD records
  std::optional<size_t> id_offset_from_start() const {
    return id_offset_from_start_;
  }
  // To be used with non PERF_SAMPLE_RECORD records if `sample_id_all` is set.
  std::optional<size_t> id_offset_from_end() const {
    return id_offset_from_end_;
  }

  tables::ProfilerSessionTable::Id perf_session_id() const {
    return perf_session_id_;
  }

  const std::string& event_name() const { return event_name_; }

  // Whether this is the event perf record --off-cpu creates: a BPF output
  // event whose samples carry their data in the raw payload. The name is only
  // known once the event description feature is read, which can be after the
  // samples, so an unnamed event of that shape counts too.
  bool is_off_cpu() const {
    return attr_.type == PERF_TYPE_SOFTWARE &&
           attr_.config == PERF_COUNT_SW_BPF_OUTPUT &&
           (attr_.sample_type & PERF_SAMPLE_RAW) &&
           (event_name_.empty() || event_name_ == "offcpu-time");
  }
  const perf_event_attr& attr() const { return attr_; }

  void set_event_name(std::string event_name) {
    event_name_ = std::move(event_name);
  }

  std::optional<CounterScope> counter_scope() const { return counter_scope_; }
  void set_counter_scope(CounterScope scope) { counter_scope_ = scope; }

  size_t sample_id_size() const { return sample_id_size_; }

  PerfCounter& GetOrCreateCounter(std::optional<uint32_t> cpu, UniqueTid utid);

  ClockTracker::ClockId clock_id() const { return clock_id_; }

 private:
  PerfCounter& GetOrCreateCpuCounter(std::optional<uint32_t> cpu);
  PerfCounter& GetOrCreateThreadCounter(UniqueTid utid);
  PerfCounter& GetOrCreateThreadCpuCounter(UniqueTid utid, uint32_t cpu);

  bool is_timebase() const {
    // This is what simpleperf uses for events that are not supposed to sample
    // TODO(b/334978369): Determine if there is a better way to figure this out.
    return attr_.sample_period < (1ull << 62);
  }

  PerfCounter CreateGlobalCounter() const;
  PerfCounter CreateCpuCounter(uint32_t cpu) const;
  PerfCounter CreateThreadCounter(UniqueTid utid) const;
  PerfCounter CreateThreadCpuCounter(UniqueTid utid, uint32_t cpu) const;

  TraceProcessorContext* const context_;
  const ClockTracker::ClockId clock_id_;
  tables::ProfilerSessionTable::Id perf_session_id_;
  perf_event_attr attr_;
  std::optional<size_t> time_offset_from_start_;
  std::optional<size_t> time_offset_from_end_;
  std::optional<size_t> id_offset_from_start_;
  std::optional<size_t> id_offset_from_end_;
  size_t sample_id_size_;
  std::optional<CounterScope> counter_scope_;

  // Counter not bound to a specific CPU or thread. Might actually be an
  // aggregate from multiple per-cpu counters in cases such as thread-scoped
  // profiling.
  std::optional<PerfCounter> global_counter_;

  // Keyed by cpu index. Per-cpu counters (pid == -1, cpu >= 0).
  base::FlatHashMap<uint32_t, std::optional<PerfCounter>> cpu_counters_;

  // Keyed by utid. Per-thread counters (pid >= 0, cpu == -1).
  base::FlatHashMap<UniqueTid, std::optional<PerfCounter>> thread_counters_;

  // Keyed by (utid, cpu). Per-(thread, cpu) counters (pid >= 0, cpu >= 0).
  base::FlatHashMap<std::pair<UniqueTid, uint32_t>, std::optional<PerfCounter>>
      thread_cpu_counters_;

  std::string event_name_;
};

}  // namespace perf_importer
}  // namespace perfetto::trace_processor

#endif  // SRC_TRACE_PROCESSOR_IMPORTERS_PERF_PERF_EVENT_ATTR_H_
