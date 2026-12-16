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

#include "src/trace_redaction/atrace_collector.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "perfetto/base/logging.h"

#include "protos/perfetto/trace/ftrace/ftrace.pbzero.h"
#include "protos/perfetto/trace/ftrace/ftrace_event.pbzero.h"
#include "protos/perfetto/trace/ftrace/ftrace_event_bundle.pbzero.h"
#include "protos/perfetto/trace/trace_packet.pbzero.h"

namespace perfetto::trace_redaction {
namespace {

using FtraceEvent = protos::pbzero::FtraceEvent;
using FtraceEventBundle = protos::pbzero::FtraceEventBundle;
using PrintFtraceEvent = protos::pbzero::PrintFtraceEvent;
using Kind = RawAtracePrint::Kind;

constexpr uint32_t kMaxEventTypes = 32;

uint32_t TypeBit(AtraceEventType type) {
  auto idx = static_cast<uint32_t>(type);
  PERFETTO_DCHECK(idx < kMaxEventTypes);
  return uint32_t{1} << idx;
}

// Invokes `fn(AtraceEventType)` for each set bit in `mask`.
template <typename Fn>
void ForEachEventType(uint32_t mask, Fn&& fn) {
  for (uint32_t bit = 0; mask != 0; ++bit, mask >>= 1) {
    if (mask & 1u) {
      fn(static_cast<AtraceEventType>(bit));
    }
  }
}

bool IsDigit(char c) {
  return c >= '0' && c <= '9';
}

// Consumes "<digits>" at the start of `s`. Returns false if there is none.
bool ConsumeDigits(std::string_view* s) {
  size_t n = 0;
  while (n < s->size() && IsDigit((*s)[n])) {
    ++n;
  }
  if (n == 0) {
    return false;
  }
  s->remove_prefix(n);
  return true;
}

// Returns true if `prints[at_index]` shares a timestamp with an immediate
// neighbor in the chronologically sorted per-thread vector.
//
// Adjacent events sharing a timestamp have an ambiguous nesting order, and
// downstream transforms key kept print events solely by {tid, ts}. If a
// matched slice shared a timestamp with an unrelated foreign print event,
// keeping that {tid, ts} would match and rewrite the foreign event too,
// leaking its payload. Checking both neighbors ensures neither the first event
// (before seeing the duplicate) nor the last event (if an earlier event
// drained the stack and cleared poisoning) can ever be emitted.
bool HasAdjacentDuplicateTsAtIndex(
    const std::vector<const RawAtracePrint*>& prints,
    size_t at_index) {
  const uint64_t ts = prints[at_index]->ts;
  return (at_index > 0 && prints[at_index - 1]->ts == ts) ||
         (at_index + 1 < prints.size() && prints[at_index + 1]->ts == ts);
}

// Tracks a single thread's synchronous atrace B/E slice stack, emitting
// cleanly paired slices and counting filter-matched drops.
//
// Invariant: whenever `atrace_stack_` is empty, `poisoned_` is false.
class ThreadAtraceStack {
 public:
  ThreadAtraceStack(uint32_t enabled_mask, AtraceEvents* out)
      : enabled_mask_(enabled_mask), out_(out) {}

  // Marks the thread's open frames untrustworthy: clears `active_event_mask`
  // on every open frame and prevents newly opened frames from being emitted
  // (counting them as dropped instead) until the stack drains completely.
  // No-op when the stack is already empty (no open frames can be misaligned).
  void Poison() {
    if (atrace_stack_.empty()) {
      return;
    }
    poisoned_ = true;
    for (auto& entry : atrace_stack_) {
      entry.active_event_mask = 0;
    }
  }

  // Pushes a BEGIN frame. Non-matching BEGINs are still pushed so nested inner
  // slices balance their own ENDs without closing an outer matched slice. If
  // `poison_frame` is true (e.g. duplicate timestamp on an empty stack), the
  // stack enters the poisoned state so this frame cannot be emitted.
  void Push(const RawAtracePrint* begin, bool poison_frame) {
    uint32_t matched = begin->matched_event_mask & enabled_mask_;
    if (poison_frame) {
      poisoned_ = true;
    }
    uint32_t active = poisoned_ ? 0u : matched;
    atrace_stack_.push_back({begin, active, matched});
  }

  // Pops the innermost BEGIN frame for `end`, emitting it if healthy and
  // filter-matched or counting it as dropped if poisoned. Clears poisoning once
  // the stack drains completely.
  void Pop(const RawAtracePrint* end) {
    if (atrace_stack_.empty()) {
      // Unmatched END on an empty stack (BEGIN lost before trace start):
      // depth stays 0 so subsequent slices can still pair cleanly.
      return;
    }
    AtraceStackEntry top = atrace_stack_.back();
    atrace_stack_.pop_back();
    if (!poisoned_ && top.active_event_mask != 0) {
      // Cleanly paired slice: emit {tid, begin_ts, end_ts} into every enabled
      // AtraceEventType bucket whose bit is set in active_event_mask.
      ForEachEventType(top.active_event_mask, [&](AtraceEventType type) {
        out_->events[type].push_back({end->tid, top.begin->ts, end->ts});
      });
    } else if (top.matched_event_mask != 0) {
      // Slice matched an enabled filter on BEGIN but was invalidated by
      // poisoning before END: drop it and increment dropped_by_type.
      RecordDropped(top.matched_event_mask);
    }
    // Once the stack drains completely, no misaligned frames remain and the
    // thread can safely pair subsequent slices.
    if (atrace_stack_.empty()) {
      poisoned_ = false;
    }
  }

  // Records any matched BEGINs still open at trace end as dropped.
  void DropUnclosed() {
    for (const auto& entry : atrace_stack_) {
      if (entry.matched_event_mask != 0) {
        RecordDropped(entry.matched_event_mask);
      }
    }
    atrace_stack_.clear();
    poisoned_ = false;
  }

 private:
  struct AtraceStackEntry {
    const RawAtracePrint* begin;
    // Bitmask of enabled AtraceEventTypes still eligible to be emitted when
    // this BEGIN is closed by its matching END. Initialized to
    // matched_event_mask when healthy (or 0 if opened while poisoned) and
    // cleared to 0 if the stack is poisoned before END arrives.
    uint32_t active_event_mask;
    // Original enabled filter bits matched by this BEGIN (never cleared on
    // poison, used to count dropped slices if active_event_mask becomes 0 or
    // the slice is never closed).
    uint32_t matched_event_mask;
  };

  void RecordDropped(uint32_t mask) {
    ForEachEventType(
        mask, [&](AtraceEventType type) { out_->dropped_by_type[type]++; });
  }

  uint32_t enabled_mask_;
  AtraceEvents* out_;
  std::vector<AtraceStackEntry> atrace_stack_;
  bool poisoned_ = false;
};

// Pairs the chronologically sorted print events of a single thread and appends
// verified BEGIN/END slices whose filter bits are enabled in `enabled_mask`.
void PairThreadPrints(const std::vector<const RawAtracePrint*>& prints,
                      uint32_t enabled_mask,
                      AtraceEvents* out) {
  ThreadAtraceStack stack(enabled_mask, out);

  for (size_t at_index = 0; at_index < prints.size(); ++at_index) {
    const RawAtracePrint* p = prints[at_index];
    const bool is_duplicate_ts =
        HasAdjacentDuplicateTsAtIndex(prints, at_index);
    if (is_duplicate_ts) {
      stack.Poison();
    }

    switch (p->kind) {
      case Kind::kOther:
        // Non-B/E atrace payloads (e.g. counters C|, async S|/F|) do not push
        // or pop the synchronous thread slice stack.
        break;
      case Kind::kMalformed:
        stack.Poison();
        break;
      case Kind::kBegin:
        stack.Push(p, /*poison_frame=*/is_duplicate_ts);
        break;
      case Kind::kEnd:
        stack.Pop(p);
        break;
    }
  }

  stack.DropUnclosed();
}

// Parses an atrace END buffer starting with 'E' ("E", "E|<digits>", or
// "E|<digits>|...") with any trailing '\n' already stripped.
ParsedAtracePrint ParseAtraceEnd(std::string_view buf) {
  ParsedAtracePrint result;
  result.kind = Kind::kMalformed;
  if (buf.size() == 1) {
    result.kind = Kind::kEnd;
    return result;
  }
  if (buf[1] != '|') {
    return result;
  }
  std::string_view rest = buf.substr(2);
  if (!ConsumeDigits(&rest)) {
    return result;
  }
  if (rest.empty() || rest[0] == '|') {
    result.kind = Kind::kEnd;
  }
  return result;
}

// Parses an atrace BEGIN buffer starting with 'B' ("B|<digits>|<name>") with
// any trailing '\n' already stripped.
ParsedAtracePrint ParseAtraceBegin(std::string_view buf) {
  ParsedAtracePrint result;
  result.kind = Kind::kMalformed;
  if (buf.size() < 2 || buf[1] != '|') {
    return result;
  }
  std::string_view rest = buf.substr(2);
  if (!ConsumeDigits(&rest) || rest.empty() || rest[0] != '|') {
    return result;
  }
  result.kind = Kind::kBegin;
  result.name = rest.substr(1);
  return result;
}

// Filters `out->raw_prints` to threads that matched at least one filter, sorts
// chronologically per thread, and pairs BEGIN/END slices for enabled types.
void PairMatchedThreads(uint32_t enabled_mask, AtraceEvents* out) {
  std::vector<const RawAtracePrint*> prints;
  for (const auto& p : out->raw_prints) {
    if (out->HasMatchedEvents(p.tid)) {
      prints.push_back(&p);
    }
  }
  // Stable: keeps collection order for equal timestamps.
  std::stable_sort(prints.begin(), prints.end(),
                   [](const RawAtracePrint* l, const RawAtracePrint* r) {
                     return std::tie(l->tid, l->ts) < std::tie(r->tid, r->ts);
                   });

  std::vector<const RawAtracePrint*> thread_prints;
  for (size_t begin = 0; begin < prints.size();) {
    // Because `prints` is sorted by (tid, ts), all events for a single thread
    // form a contiguous range [begin, end). Scan forward to locate the end of
    // this thread's slice before pairing it independently.
    size_t end = begin;
    while (end < prints.size() && prints[end]->tid == prints[begin]->tid) {
      ++end;
    }
    thread_prints.assign(prints.begin() + static_cast<ptrdiff_t>(begin),
                         prints.begin() + static_cast<ptrdiff_t>(end));
    PairThreadPrints(thread_prints, enabled_mask, out);
    begin = end;
  }
}

}  // namespace

ParsedAtracePrint ParseAtracePrint(const char* data, size_t size) {
  std::string_view buf(data, size);
  if (!buf.empty() && buf.back() == '\n') {
    buf.remove_suffix(1);
  }
  if (buf.empty() || (buf[0] != 'B' && buf[0] != 'E')) {
    return {Kind::kOther, {}};
  }
  // Anything starting with 'B' or 'E' that is not an exact atrace BEGIN / END
  // may still be interpreted as one by trace processor, so ParseAtraceBegin /
  // ParseAtraceEnd return kMalformed to poison the thread's B/E stack.
  return buf[0] == 'E' ? ParseAtraceEnd(buf) : ParseAtraceBegin(buf);
}

bool RewriteAtraceBuf(std::string_view buf,
                      bool begin,
                      int32_t tgid,
                      std::string* out) {
  auto parsed = ParseAtracePrint(buf.data(), buf.size());
  out->clear();
  if (begin) {
    if (parsed.kind != RawAtracePrint::Kind::kBegin) {
      return false;
    }
    *out = "B|" + std::to_string(tgid) + "|" + std::string(parsed.name);
  } else {
    if (parsed.kind != RawAtracePrint::Kind::kEnd) {
      return false;
    }
    *out = "E|" + std::to_string(tgid);
  }
  if (!buf.empty() && buf.back() == '\n') {
    out->push_back('\n');
  }
  return true;
}

void AtraceCollector::Includes(FilterFn filter,
                               AtraceEventType type,
                               StateFn state) {
  PERFETTO_DCHECK(filter != nullptr);
  filters_.push_back({filter, type, state});
}

bool AtraceCollector::HasPotentiallyActiveFilter(const Context& context) const {
  for (const auto& filter : filters_) {
    if (!filter.state || filter.state(context) != FilterState::kDisabled) {
      return true;
    }
  }
  return false;
}

uint32_t AtraceCollector::MatchFilters(std::string_view name,
                                       const Context& context) const {
  uint32_t mask = 0;
  for (const auto& filter : filters_) {
    if (filter.state && filter.state(context) == FilterState::kDisabled) {
      continue;
    }
    if (filter.match(name)) {
      mask |= TypeBit(filter.type);
    }
  }
  return mask;
}

uint32_t AtraceCollector::ComputeEnabledMask(const Context& context) const {
  uint32_t enabled_mask = 0;
  for (const auto& filter : filters_) {
    if (!filter.state || filter.state(context) == FilterState::kEnabled) {
      enabled_mask |= TypeBit(filter.type);
    }
  }
  return enabled_mask;
}

base::Status AtraceCollector::Begin(Context* context) const {
  context->atrace_events.emplace();
  return base::OkStatus();
}

base::Status AtraceCollector::Collect(
    const protos::pbzero::TracePacket::Decoder& packet,
    Context* context) const {
  // Fast-skip decoding ftrace bundles when no filter is registered or every
  // registered filter is already known disabled for this trace.
  if (!HasPotentiallyActiveFilter(*context)) {
    return base::OkStatus();
  }
  // Atrace print events are only trusted from traced_probes (the same writer
  // the timeline trusts).
  if (packet.has_ftrace_events() &&
      IsWrittenBy(packet, Context::kTracedProbesUid)) {
    OnFtraceEvents(packet.ftrace_events(), context);
  }
  return base::OkStatus();
}

void AtraceCollector::OnFtraceEvents(protozero::ConstBytes bytes,
                                     Context* context) const {
  PERFETTO_DCHECK(context->atrace_events.has_value());
  auto& out = *context->atrace_events;

  // Scan every ftrace `print` event in the bundle, classify its atrace payload
  // without copying slice text, evaluate registered filters on BEGIN names,
  // and record a compact RawAtracePrint for per-thread pairing in End().
  FtraceEventBundle::Decoder bundle(bytes);
  for (auto it = bundle.event(); it; ++it) {
    FtraceEvent::Decoder event(*it);
    // Events without a thread or timestamp cannot be ordered or paired.
    if (!event.has_print() || !event.has_pid() || !event.has_timestamp()) {
      continue;
    }

    PrintFtraceEvent::Decoder print(event.print());
    RawAtracePrint record;
    record.tid = static_cast<int32_t>(event.pid());
    record.ts = event.timestamp();
    if (print.has_buf()) {
      auto buf = print.buf();
      auto parsed = ParseAtracePrint(buf.data, buf.size);
      record.kind = parsed.kind;
      if (parsed.kind == Kind::kBegin) {
        record.matched_event_mask = MatchFilters(parsed.name, *context);
        if (record.matched_event_mask != 0) {
          out.tids_with_match.insert(record.tid);
        }
      }
    }
    out.raw_prints.push_back(record);
  }
}

base::Status AtraceCollector::End(Context* context) const {
  PERFETTO_DCHECK(context->atrace_events.has_value());
  auto& out = *context->atrace_events;

  // Determine which registered event types are enabled now that all Pass-1
  // collectors have finished (e.g. binder_enabled is finalized).
  const uint32_t enabled_mask = ComputeEnabledMask(*context);

  // Skip sorting/pairing if no filter is enabled or no thread matched.
  if (enabled_mask != 0 && !out.tids_with_match.empty()) {
    PairMatchedThreads(enabled_mask, &out);
    out.SortAndIndexSlices();
  }

  // Free temporary raw print records.
  out.raw_prints = {};
  out.tids_with_match = {};
  return base::OkStatus();
}

}  // namespace perfetto::trace_redaction
