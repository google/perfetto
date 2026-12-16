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

#include "src/trace_processor/plugins/android_process_state/android_process_state_tracker.h"

#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "perfetto/ext/base/string_utils.h"
#include "perfetto/ext/base/string_view.h"
#include "src/trace_processor/importers/common/args_tracker.h"
#include "src/trace_processor/importers/common/clock_tracker.h"
#include "src/trace_processor/importers/common/import_logs_tracker.h"
#include "src/trace_processor/importers/common/process_tracker.h"
#include "src/trace_processor/storage/stats.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/metadata_tables_py.h"
#include "src/trace_processor/types/trace_processor_context.h"
#include "src/trace_processor/types/variadic.h"

#include "protos/perfetto/common/builtin_clock.pbzero.h"
#include "protos/third_party/android/frameworks/base/proto/tracing/frameworks_base_common.pbzero.h"
#include "protos/third_party/android/frameworks/base/proto/tracing/frameworks_base_trace_packet.pbzero.h"
#include "protos/third_party/android/frameworks/base/proto/tracing/frameworks_base_track_event.pbzero.h"

namespace perfetto::trace_processor::android_process_state {
namespace {
namespace fb = com::android::internal::pbzero;

template <typename Decoder>
std::optional<uint32_t> UidOf(const Decoder& decoder) {
  if (!decoder.has_uid()) {
    return std::nullopt;
  }
  return static_cast<uint32_t>(decoder.uid());
}

// Records the android_process_state_invalid_start_ts stat and an import log
// with details of a dropped negative or post-event start time.
void RecordInvalidStartTs(TraceProcessorContext* context,
                          int64_t event_ts,
                          const char* reason,
                          const char* source,
                          const char* field,
                          UniquePid upid,
                          int64_t start_ns,
                          std::optional<int64_t> start_ts) {
  TraceStorage* storage = context->storage.get();
  int64_t pid = storage->process_table()[upid].pid();
  context->import_logs_tracker->RecordParserLog(
      stats::android_process_state_invalid_start_ts, event_ts,
      [&](ArgsInserter& inserter) {
        inserter.AddArg(storage->InternString("reason"),
                        Variadic::String(storage->InternString(reason)));
        inserter.AddArg(storage->InternString("source"),
                        Variadic::String(storage->InternString(source)));
        inserter.AddArg(storage->InternString("field"),
                        Variadic::String(storage->InternString(field)));
        inserter.AddArg(storage->InternString("pid"), Variadic::Integer(pid));
        inserter.AddArg(storage->InternString("upid"),
                        Variadic::Integer(static_cast<int64_t>(upid)));
        inserter.AddArg(storage->InternString("event_ts"),
                        Variadic::Integer(event_ts));
        inserter.AddArg(storage->InternString("start_ns"),
                        Variadic::Integer(start_ns));
        if (start_ts.has_value()) {
          inserter.AddArg(storage->InternString("start_ts"),
                          Variadic::Integer(*start_ts));
        }
      });
}
}  // namespace

StringId InternEnum(TraceProcessorContext* context,
                    DescriptorPool::CachedDescriptor& cache,
                    const char* enum_name,
                    int32_t value) {
  std::optional<std::string> name =
      context->descriptor_pool_->FindEnumString(cache, enum_name, value);
  if (name) {
    return context->storage->InternString(*name);
  }
  return context->storage->InternString(std::to_string(value));
}

AndroidProcessStateTracker::AndroidProcessStateTracker(
    TraceProcessorContext* context,
    tables::AndroidProcessStateTable* process_state_table,
    tables::AndroidFreezerStateTable* freezer_state_table,
    tables::AndroidProcessGroupTable* process_group_table)
    : context_(context),
      process_state_table_(process_state_table),
      freezer_state_table_(freezer_state_table),
      process_group_table_(process_group_table),
      capability_flags_id_(context->storage->InternString("capability_flags")),
      cpu_time_reasons_id_(context->storage->InternString("cpu_time_reasons")),
      implicit_cpu_time_reasons_id_(
          context->storage->InternString("implicit_cpu_time_reasons")),
      freeze_policy_flags_id_(
          context->storage->InternString("freeze_policy_flags")),
      unknown_process_logger_(context) {}

std::optional<UniquePid> AndroidProcessStateTracker::ResolveLiveProcess(
    int64_t ts,
    const char* source,
    int64_t pid,
    std::optional<uint32_t> uid,
    protozero::ConstChars process_name,
    std::optional<int64_t> start_seq_id) {
  // A missing pid decodes as 0. pids <= 0 don't identify a target process.
  if (pid <= 0) {
    return std::nullopt;
  }
  std::optional<UniquePid> upid =
      context_->process_tracker->GetProcessOrNull(pid);
  if (upid && uid) {
    std::optional<uint32_t> known =
        context_->storage->process_table()[*upid].uid();
    if (known && *known != *uid) {
      upid = std::nullopt;
    }
  }
  if (!upid) {
    unknown_process_logger_.Record(ts, source, pid, process_name, start_seq_id);
  }
  return upid;
}

std::optional<int64_t> AndroidProcessStateTracker::StartNsToTraceTime(
    int64_t event_ts,
    const char* source,
    const char* field,
    UniquePid upid,
    int64_t boottime_ns) {
  if (boottime_ns == 0) {
    return std::nullopt;
  }
  if (boottime_ns < 0) {
    RecordInvalidStartTs(context_, event_ts, "negative", source, field, upid,
                         boottime_ns, /*start_ts=*/std::nullopt);
    return std::nullopt;
  }
  std::optional<int64_t> start_ts = context_->clock_tracker->ToTraceTime(
      ClockTracker::ClockId::Machine(protos::pbzero::BUILTIN_CLOCK_BOOTTIME),
      boottime_ns);
  if (start_ts && *start_ts > event_ts) {
    RecordInvalidStartTs(context_, event_ts, "after_event", source, field, upid,
                         boottime_ns, start_ts);
    return std::nullopt;
  }
  return start_ts;
}

template <typename Decoder>
void AndroidProcessStateTracker::UpdateInitialStateFromDelta(
    int64_t ts,
    UniquePid upid,
    const char* source,
    const Decoder& event) {
  EarliestDelta& earliest = earliest_prev_[upid];
  if (ts >= earliest.ts) {
    return;
  }
  earliest.ts = ts;
  ProcessStateValues& prev = earliest.values;
  prev = ProcessStateValues();
  prev.upid = upid;
  if (event.has_prev_proc_state()) {
    prev.proc_state = static_cast<int32_t>(event.prev_proc_state());
  }
  if (event.has_prev_oom_score()) {
    prev.oom_score = event.prev_oom_score();
  }
  if (event.has_prev_capability_flags()) {
    prev.capability_flags = event.prev_capability_flags();
  }
  if (event.has_prev_process_group()) {
    prev.process_group = static_cast<int32_t>(event.prev_process_group());
  }
  if (event.has_prev_proc_state_start_ns()) {
    prev.start_ts = StartNsToTraceTime(ts, source, "prev_proc_state_start_ns",
                                       upid, event.prev_proc_state_start_ns());
  }
}

void AndroidProcessStateTracker::ParseProcessStateChange(
    int64_t ts,
    protozero::ConstBytes bytes) {
  fb::AndroidProcessStateChangedEvent::Decoder p(bytes);
  std::optional<UniquePid> opt_upid =
      ResolveLiveProcess(ts, "process_state_changed", p.pid(), UidOf(p));
  if (!opt_upid) {
    return;
  }
  UniquePid upid = *opt_upid;

  UpdateInitialStateFromDelta(ts, upid, "process_state_changed", p);

  // Insert the change row.
  tables::AndroidProcessStateTable::Row row;
  row.upid = upid;
  row.ts = ts;
  row.is_initial = 0;
  if (p.has_cur_proc_state()) {
    row.proc_state = InternEnum(context_, proc_state_cache_,
                                ".com.android.internal.ProcessStateEnum",
                                static_cast<int32_t>(p.cur_proc_state()));
  }
  if (p.has_cur_oom_score()) {
    row.oom_score = p.cur_oom_score();
  }
  if (p.has_cur_capability_flags()) {
    row.capability_flags = p.cur_capability_flags();
  }
  if (p.has_cur_process_group()) {
    row.process_group = InternEnum(context_, process_group_cache_,
                                   ".com.android.internal.ProcessGroup",
                                   static_cast<int32_t>(p.cur_process_group()));
  }
  if (p.has_reason()) {
    row.reason = InternEnum(context_, reason_cache_,
                            ".com.android.internal.OomChangeReasonEnum",
                            static_cast<int32_t>(p.reason()));
  }
  if (p.has_seq_id()) {
    row.seq_id = p.seq_id();
  }
  if (p.has_cpu_time_reasons()) {
    row.cpu_time_reasons = p.cpu_time_reasons();
  }
  if (p.has_implicit_cpu_time_reasons()) {
    row.implicit_cpu_time_reasons = p.implicit_cpu_time_reasons();
  }
  if (p.has_freeze_policy_flags()) {
    row.freeze_policy_flags = p.freeze_policy_flags();
  }
  auto id = process_state_table_->Insert(row).id;
  AddFlagsArgs(id, row);
}

// A process that dies without changing state during the trace is not in the
// trace-stop snapshot, so its died event's prev_* fields are the only source
// of its initial state. The event is fed into the same earliest-delta logic as
// state changes, so an earlier change event still wins. It inserts no row: the
// death itself comes from the process table.
void AndroidProcessStateTracker::ParseProcessStateDied(
    int64_t ts,
    protozero::ConstBytes bytes) {
  fb::AndroidProcessStateDiedEvent::Decoder p(bytes);
  // AndroidProcessStateDiedEvent carries no start_seq_id, so this assumes the
  // pid is still live (not yet ended by e.g. sched_process_free) and has not
  // already been reused for another process.
  std::optional<UniquePid> opt_upid =
      ResolveLiveProcess(ts, "process_state_died", p.pid(), UidOf(p));
  if (!opt_upid) {
    return;
  }
  UpdateInitialStateFromDelta(ts, *opt_upid, "process_state_died", p);
}

void AndroidProcessStateTracker::ParseProcessStateDump(
    int64_t ts,
    protozero::ConstBytes blob) {
  fb::AndroidProcessStateSnapshot::Decoder dump(blob);
  // The trace-start dump carries no state. It is handled by
  // android_framework_track_event, which creates the processes it lists.
  if (dump.dump_reason() ==
      fb::AndroidProcessStateSnapshot::DUMP_REASON_START) {
    return;
  }
  for (auto it = dump.record(); it; ++it) {
    fb::AndroidProcessStateSnapshot::Record::Decoder rec(*it);
    std::optional<UniquePid> opt_upid = ResolveLiveProcess(
        ts, "process_dump", rec.pid(), UidOf(rec), rec.process_name(),
        rec.has_start_seq_id() ? std::make_optional(rec.start_seq_id())
                               : std::nullopt);
    if (!opt_upid) {
      continue;
    }
    ProcessStateValues v;
    v.upid = *opt_upid;

    // Note: android.util.proto.ProtoOutputStream ignores/omits 0 data points
    // during serialization on Android, so unset fields in the dump snapshot
    // represent 0.
    v.proc_state = rec.has_proc_state()
                       ? static_cast<int32_t>(rec.proc_state())
                       : static_cast<int32_t>(
                             fb::ProcessStateEnum::PROCESS_STATE_UNSPECIFIED);
    v.oom_score = rec.has_oom_score() ? rec.oom_score() : 0;
    v.capability_flags =
        rec.has_capability_flags() ? rec.capability_flags() : 0;
    v.process_group =
        rec.has_process_group()
            ? static_cast<int32_t>(rec.process_group())
            : static_cast<int32_t>(fb::ProcessGroup::PROCESS_GROUP_UNKNOWN);
    if (rec.has_proc_state_start_ns()) {
      v.start_ts = StartNsToTraceTime(ts, "process_dump", "proc_state_start_ns",
                                      v.upid, rec.proc_state_start_ns());
    }
    process_dump_[v.upid] = v;
  }
}

void AndroidProcessStateTracker::ParseFreezerEvent(
    int64_t ts,
    protozero::ConstBytes bytes) {
  fb::AndroidFreezerEvent::Decoder evt(bytes);
  std::optional<UniquePid> opt_upid =
      ResolveLiveProcess(ts, "freezer_event", evt.pid(), UidOf(evt));
  if (!opt_upid) {
    return;
  }
  tables::AndroidFreezerStateTable::Row row;
  row.ts = ts;
  row.upid = *opt_upid;
  if (evt.has_unfrozen_dur_ms()) {
    row.unfrozen_dur_ms = evt.unfrozen_dur_ms();
  }
  if (evt.has_frozen_dur_ms()) {
    row.frozen_dur_ms = evt.frozen_dur_ms();
  }
  // system_server writes these unconditionally (a freeze carries
  // unfrozen_start_ns, an unfreeze frozen_start_ns), so 0 means unknown.
  if (evt.has_unfrozen_start_ns()) {
    row.unfrozen_start_ts =
        StartNsToTraceTime(ts, "freezer_event", "unfrozen_start_ns", *opt_upid,
                           evt.unfrozen_start_ns());
  }
  if (evt.has_frozen_start_ns()) {
    row.frozen_start_ts =
        StartNsToTraceTime(ts, "freezer_event", "frozen_start_ns", *opt_upid,
                           evt.frozen_start_ns());
  }
  if (evt.has_unfreeze_reason()) {
    row.unfreeze_reason =
        InternEnum(context_, unfreeze_reason_cache_,
                   ".com.android.internal.UnfreezeReason",
                   static_cast<int32_t>(evt.unfreeze_reason()));
  }
  row.is_initial = 0;
  freezer_state_table_->Insert(row);
}

void AndroidProcessStateTracker::ParseFreezerDump(int64_t ts,
                                                  protozero::ConstBytes blob) {
  fb::AndroidFreezerStateSnapshot::Decoder dump(blob);
  for (auto it = dump.record(); it; ++it) {
    fb::AndroidFreezerStateSnapshot::Record::Decoder rec(*it);
    std::optional<UniquePid> opt_upid =
        ResolveLiveProcess(ts, "freezer_dump", rec.pid(), UidOf(rec));
    if (!opt_upid) {
      continue;
    }
    FreezerStateValues v;
    v.upid = *opt_upid;
    if (rec.has_unfrozen_start_ns()) {
      v.unfrozen_start_ts =
          StartNsToTraceTime(ts, "freezer_dump", "unfrozen_start_ns", v.upid,
                             rec.unfrozen_start_ns());
    }
    if (rec.has_frozen_start_ns()) {
      v.frozen_start_ts = StartNsToTraceTime(
          ts, "freezer_dump", "frozen_start_ns", v.upid, rec.frozen_start_ns());
    }
    // An unfrozen process in the dump has unfrozen_dur_ms and, on newer
    // producers, a positive unfrozen_start_ns; a frozen one has the frozen_*
    // fields instead. android.util.proto.ProtoOutputStream omits 0 values
    // during serialization, so unfrozen_dur_ms is missing when the process was
    // unfrozen less than 1ms before the dump, and an unset unfreeze_reason on
    // an unfrozen process represents UFR_NONE (0). When the process is frozen,
    // unfreeze_reason is left as std::nullopt so the initial row has NULL.
    if (rec.has_unfrozen_dur_ms() || rec.unfrozen_start_ns() > 0) {
      v.unfreeze_reason =
          rec.has_unfreeze_reason()
              ? static_cast<int32_t>(rec.unfreeze_reason())
              : static_cast<int32_t>(fb::UnfreezeReason::UFR_NONE);
    }
    freezer_dump_[v.upid] = v;
  }
}

void AndroidProcessStateTracker::ParseProcessGroupChange(
    int64_t ts,
    protozero::ConstBytes bytes) {
  fb::AndroidProcessGroupChangedEvent::Decoder evt(bytes);
  // The uid of this event is the one of the process's cgroup, which for an
  // isolated process is its app's and not its own: it can't be matched.
  std::optional<UniquePid> opt_upid = ResolveLiveProcess(
      ts, "process_group_changed", evt.pid(), /*uid=*/std::nullopt);
  if (!opt_upid) {
    return;
  }
  tables::AndroidProcessGroupTable::Row row;
  row.ts = ts;
  row.upid = *opt_upid;
  if (evt.has_uid()) {
    row.uid = evt.uid();
  }
  if (evt.has_cur_process_group()) {
    row.process_group = InternEnum(
        context_, process_group_cache_, ".com.android.internal.ProcessGroup",
        static_cast<int32_t>(evt.cur_process_group()));
  }
  process_group_table_->Insert(row);
}

// Combines the trace-stop snapshot dump with earliest observed delta events:
// 1. Processes that never changed state during the trace have their initial
//    state recovered directly from `process_dump_` (the trace-stop snapshot).
// 2. Processes that changed state during the trace have their initial state
//    recovered from the `prev_*` fields of their earliest delta in
//    `earliest_prev_`.
// When a process has a change event, the time the initial proc_state was
// entered (start_ts) always comes from its earliest delta, even if the
// proc_state itself falls back to the snapshot (the delta omits
// prev_proc_state when it is PROCESS_STATE_UNSPECIFIED).
std::map<UniquePid, AndroidProcessStateTracker::ProcessStateValues>
AndroidProcessStateTracker::ComputeInitialProcessStates() const {
  std::map<UniquePid, ProcessStateValues> initial = process_dump_;

  for (const auto& [upid, earliest] : earliest_prev_) {
    auto& v = initial[upid];
    v.upid = upid;
    if (earliest.values.proc_state.has_value()) {
      v.proc_state = earliest.values.proc_state;
    }
    if (earliest.values.oom_score.has_value()) {
      v.oom_score = earliest.values.oom_score;
    }
    if (earliest.values.capability_flags.has_value()) {
      v.capability_flags = earliest.values.capability_flags;
    }
    if (earliest.values.process_group.has_value()) {
      v.process_group = earliest.values.process_group;
    }
    // The start time belongs to the earliest delta's prev_proc_state, so never
    // keep the trace-stop snapshot's (which is the start of the *last* state),
    // even when the delta has none: system_server omits
    // prev_proc_state_start_ns when it is 0, e.g. on the first transition out
    // of PROCESS_STATE_NONEXISTENT.
    v.start_ts = earliest.values.start_ts;
  }

  return initial;
}

void AndroidProcessStateTracker::Finalize() {
  for (const auto& [upid, v] : ComputeInitialProcessStates()) {
    EmitInitialProcessStateRow(v);
  }
  for (const auto& [upid, v] : freezer_dump_) {
    EmitInitialFreezerRow(v);
  }
}

void AndroidProcessStateTracker::EmitInitialProcessStateRow(
    const ProcessStateValues& v) {
  tables::AndroidProcessStateTable::Row row;
  row.upid = v.upid;
  row.ts = std::nullopt;
  row.is_initial = 1;
  if (v.proc_state.has_value()) {
    row.proc_state =
        InternEnum(context_, proc_state_cache_,
                   ".com.android.internal.ProcessStateEnum", *v.proc_state);
  }
  if (v.oom_score.has_value()) {
    row.oom_score = *v.oom_score;
  }
  if (v.capability_flags.has_value()) {
    row.capability_flags = *v.capability_flags;
  }
  if (v.process_group.has_value()) {
    row.process_group =
        InternEnum(context_, process_group_cache_,
                   ".com.android.internal.ProcessGroup", *v.process_group);
  }
  row.state_start_ts = v.start_ts;
  auto id = process_state_table_->Insert(row).id;
  AddFlagsArgs(id, row);
}

void AndroidProcessStateTracker::AddFlagsArgs(
    tables::AndroidProcessStateTable::Id id,
    const tables::AndroidProcessStateTable::Row& row) {
  auto has_non_zero = [](std::optional<int32_t> mask) {
    return mask.has_value() && *mask != 0;
  };
  if (!has_non_zero(row.capability_flags) &&
      !has_non_zero(row.cpu_time_reasons) &&
      !has_non_zero(row.implicit_cpu_time_reasons) &&
      !has_non_zero(row.freeze_policy_flags)) {
    return;
  }

  auto inserter = context_->args_tracker->AddArgsTo(process_state_table_, id);
  if (has_non_zero(row.capability_flags)) {
    EmitDecodedFlags(inserter, capability_flags_id_, "capability_flags",
                     capability_flags_cache_,
                     ".com.android.internal.ProcessCapabilityEnum",
                     *row.capability_flags);
  }
  if (has_non_zero(row.cpu_time_reasons)) {
    EmitDecodedFlags(inserter, cpu_time_reasons_id_, "cpu_time_reasons",
                     cpu_time_reasons_cache_,
                     ".com.android.internal.CpuTimeReason",
                     *row.cpu_time_reasons);
  }
  if (has_non_zero(row.implicit_cpu_time_reasons)) {
    EmitDecodedFlags(inserter, implicit_cpu_time_reasons_id_,
                     "implicit_cpu_time_reasons", cpu_time_reasons_cache_,
                     ".com.android.internal.CpuTimeReason",
                     *row.implicit_cpu_time_reasons);
  }
  if (has_non_zero(row.freeze_policy_flags)) {
    EmitDecodedFlags(inserter, freeze_policy_flags_id_, "freeze_policy_flags",
                     freeze_policy_flags_cache_,
                     ".com.android.internal.FreezerPolicyFlag",
                     *row.freeze_policy_flags);
  }
}

void AndroidProcessStateTracker::EmitDecodedFlags(
    ArgsInserter& inserter,
    StringId flat_key_id,
    const char* key_prefix,
    DescriptorPool::CachedDescriptor& cache,
    const char* enum_name,
    int32_t mask) {
  flag_views_.clear();
  int64_t unmatched = context_->descriptor_pool_->FlagSetToViews(
      cache, enum_name, static_cast<int64_t>(static_cast<uint32_t>(mask)),
      &flag_views_);

  auto emit = [&](size_t i, base::StringView flag) {
    base::StackString<64> key("%s[%zu]", key_prefix, i);
    StringId key_id = context_->storage->InternString(key.string_view());
    inserter.AddArg(flat_key_id, key_id,
                    Variadic::String(context_->storage->InternString(flag)));
  };
  size_t i = 0;
  for (; i < flag_views_.size(); ++i) {
    emit(i, base::StringView(flag_views_[i].data(), flag_views_[i].size()));
  }
  if (unmatched != 0) {
    base::StackString<20> hex("0x%" PRIx64, static_cast<uint64_t>(unmatched));
    emit(i, hex.string_view());
  }
}

void AndroidProcessStateTracker::EmitInitialFreezerRow(
    const FreezerStateValues& v) {
  tables::AndroidFreezerStateTable::Row row;
  row.upid = v.upid;
  row.ts = std::nullopt;
  row.unfrozen_dur_ms = std::nullopt;
  row.frozen_dur_ms = std::nullopt;
  row.unfrozen_start_ts = v.unfrozen_start_ts;
  row.frozen_start_ts = v.frozen_start_ts;
  row.is_initial = 1;
  if (v.unfreeze_reason.has_value()) {
    row.unfreeze_reason =
        InternEnum(context_, unfreeze_reason_cache_,
                   ".com.android.internal.UnfreezeReason", *v.unfreeze_reason);
  }
  freezer_state_table_->Insert(row);
}

}  // namespace perfetto::trace_processor::android_process_state
