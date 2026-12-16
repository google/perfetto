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

#ifndef SRC_TRACE_REDACTION_ATRACE_EVENTS_H_
#define SRC_TRACE_REDACTION_ATRACE_EVENTS_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "perfetto/ext/base/no_destructor.h"

namespace perfetto::trace_redaction {

// Logical categories of atrace BEGIN/END slices collected by AtraceCollector.
// Callers register predicate filters for an AtraceEventType via
// AtraceCollector::Includes().
enum class AtraceEventType : uint8_t {
  kBinder = 0,
};

// Identifies a single ftrace `print` event by (kernel tid, timestamp).
struct AtraceEventKey {
  int32_t tid = 0;  // Kernel-stamped thread ID (ftrace event pid).
  uint64_t ts = 0;  // Ftrace event timestamp in nanoseconds.

  bool operator==(const AtraceEventKey& o) const {
    return tid == o.tid && ts == o.ts;
  }

  struct Hash {
    size_t operator()(const AtraceEventKey& k) const {
      uint64_t h = k.ts * 1000003u ^ static_cast<uint32_t>(k.tid);
      return static_cast<size_t>(h ^ (h >> 32));
    }
  };
};

// A cleanly paired atrace BEGIN/END slice on a single thread, produced by
// AtraceCollector::End().
struct AtraceEvent {
  int32_t tid = 0;        // Kernel-stamped thread ID (ftrace event pid).
  uint64_t begin_ts = 0;  // Timestamp of the atrace BEGIN print event.
  uint64_t end_ts = 0;    // Timestamp of the matching atrace END print event.
};

// Compact in-memory record of an ftrace `print` event (atrace) collected
// during Pass 1 before per-thread sorting and BEGIN/END pairing in End().
// The slice text is not stored: only the fields needed to pair BEGIN/END
// events and track which registered filters matched a BEGIN.
//
// Example ftrace event represented:
//   event {
//     timestamp: 1020
//     pid: 201                  # -> tid (kernel-stamped thread ID)
//     print {
//       buf: "B|200|AIDL::java::IFoo::bar::server\n"
//     }
//   }
struct RawAtracePrint {
  enum class Kind : uint8_t {
    kBegin,      // "B|<tgid>|<name>"
    kEnd,        // "E|<tgid>" or "E"
    kOther,      // Any other text (C|, S|, F|, I|, N|, free-form, ...).
    kMalformed,  // Starts like B/E but cannot be parsed.
  };

  int32_t tid = 0;                  // Kernel-stamped ftrace event pid.
  uint64_t ts = 0;                  // Ftrace event timestamp in nanoseconds.
  Kind kind = Kind::kOther;         // Classification of the atrace payload.
  uint32_t matched_event_mask = 0;  // kBegin only: matched AtraceEventTypes.
};

// Result of parsing an atrace `print` buffer without copying its text.
struct ParsedAtracePrint {
  RawAtracePrint::Kind kind = RawAtracePrint::Kind::kOther;
  // kBegin only: slice name view into the input buffer (excludes trailing
  // '\n').
  std::string_view name;
};

// Parses an atrace `print` buffer. Accepts the exact formats written by
// atrace: "B|%d|%s" and "E|%d" (or a bare "E"), optionally followed by a
// single trailing '\n'. Anything starting with 'B' or 'E' that does not match
// the exact grammar is classified as kMalformed.
ParsedAtracePrint ParseAtracePrint(const char* data, size_t size);

// Rewrites an atrace BEGIN ("B|<tgid>|<name>") or END ("E|<tgid>", "E")
// buffer with `tgid`. Returns false if `buf` is not of the expected kind.
bool RewriteAtraceBuf(std::string_view buf,
                      bool begin,
                      int32_t tgid,
                      std::string* out);

// Paired atrace slices and per-thread stack diagnostics stored on Context by
// AtraceCollector.
struct AtraceEvents {
  // Returns the paired slices for `type`, or an empty vector if none exist.
  const std::vector<AtraceEvent>& GetAtraceEventsByType(
      AtraceEventType type) const {
    static const base::NoDestructor<std::vector<AtraceEvent>> kEmpty;
    auto it = events.find(type);
    return it == events.end() ? kEmpty.ref() : it->second;
  }

  // Returns the number of filter-matched BEGIN slices dropped during pairing
  // for `type` (due to poisoning or never being closed).
  uint64_t GetEventsDroppedByType(AtraceEventType type) const {
    auto it = dropped_by_type.find(type);
    return it == dropped_by_type.end() ? 0 : it->second;
  }

  // Returns the paired AtraceEvent whose BEGIN or END matches `key`, or
  // nullptr if none.
  const AtraceEvent* GetAtraceEventFor(AtraceEventKey key) const {
    auto it = events_by_key.find(key);
    return it == events_by_key.end() ? nullptr : it->second;
  }

  // Returns true if `tid` saw at least one kBegin matching a registered filter.
  bool HasMatchedEvents(int32_t tid) const {
    return tids_with_match.count(tid) != 0;
  }

  // Sorts each event bucket by (tid, begin_ts, end_ts) so outer slices precede
  // nested inner slices (which pop earlier in LIFO order), and rebuilds
  // `events_by_key` for O(1) lookup via GetAtraceEventFor().
  void SortAndIndexSlices() {
    events_by_key.clear();
    for (auto& [type, slices] : events) {
      std::sort(slices.begin(), slices.end(),
                [](const AtraceEvent& l, const AtraceEvent& r) {
                  return std::tie(l.tid, l.begin_ts, l.end_ts) <
                         std::tie(r.tid, r.begin_ts, r.end_ts);
                });
      for (const AtraceEvent& slice : slices) {
        events_by_key[{slice.tid, slice.begin_ts}] = &slice;
        events_by_key[{slice.tid, slice.end_ts}] = &slice;
      }
    }
  }

  // Cleanly paired slices grouped by AtraceEventType, sorted by (tid, begin_ts)
  // within each vector.
  std::unordered_map<AtraceEventType, std::vector<AtraceEvent>> events;

  // Lookup index mapping each paired slice's {tid, begin_ts} and {tid, end_ts}
  // to its AtraceEvent entry in `events`.
  std::unordered_map<AtraceEventKey, const AtraceEvent*, AtraceEventKey::Hash>
      events_by_key;

  // Count of filter-matched BEGIN slices dropped during pairing (due to
  // poisoning or never being closed), keyed by event type.
  std::unordered_map<AtraceEventType, uint64_t> dropped_by_type;

  // Raw print records collected before per-thread sorting and pairing.
  std::vector<RawAtracePrint> raw_prints;

  // Optimization: tracks threads that saw at least one kBegin matching a
  // registered filter, so pairing only needs to sort and scan those threads
  // instead of every thread in the trace.
  std::unordered_set<int32_t> tids_with_match;
};

}  // namespace perfetto::trace_redaction

#endif  // SRC_TRACE_REDACTION_ATRACE_EVENTS_H_
