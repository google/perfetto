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

#include "src/trace_processor/plugins/android_framework_track_event/android_framework_track_event.h"

#include <cstdint>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "perfetto/base/compiler.h"
#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/ext/base/string_view.h"
#include "perfetto/protozero/field.h"
#include "protos/perfetto/common/builtin_clock.pbzero.h"
#include "protos/third_party/android/frameworks/base/proto/tracing/frameworks_base_trace_packet.pbzero.h"
#include "protos/third_party/android/frameworks/base/proto/tracing/frameworks_base_track_event.pbzero.h"
#include "src/trace_processor/core/plugin/plugin.h"
#include "src/trace_processor/core/plugin/registration.h"
#include "src/trace_processor/importers/android/unknown_process_logger.h"
#include "src/trace_processor/importers/common/args_tracker.h"
#include "src/trace_processor/importers/common/clock_tracker.h"
#include "src/trace_processor/importers/common/import_logs_tracker.h"
#include "src/trace_processor/importers/common/process_tracker.h"
#include "src/trace_processor/importers/proto/proto_importer_module.h"
#include "src/trace_processor/importers/proto/track_event_extension_parser.h"
#include "src/trace_processor/plugins/android_framework_track_event/tables_py.h"
#include "src/trace_processor/storage/stats.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/metadata_tables_py.h"
#include "src/trace_processor/types/trace_processor_context.h"
#include "src/trace_processor/types/variadic.h"
#include "src/trace_processor/util/descriptors.h"

namespace perfetto::trace_processor::android_framework_track_event {
namespace {

using FBTE = ::com::android::internal::pbzero::FrameworksBaseTrackEvent;
using FBTP = ::com::android::internal::pbzero::FrameworksBaseTracePacket;
using AndroidProcessStartEvent =
    ::com::android::internal::pbzero::AndroidProcessStartEvent;
using AndroidProcessDiedEvent =
    ::com::android::internal::pbzero::AndroidProcessDiedEvent;
using AndroidBinderDiedEvent =
    ::com::android::internal::pbzero::AndroidBinderDiedEvent;
using AndroidProcessStateSnapshot =
    ::com::android::internal::pbzero::AndroidProcessStateSnapshot;
using AndroidTrackEventProcessTable = tables::AndroidTrackEventProcessTable;

template <typename Decoder>
std::optional<uint32_t> UidOf(const Decoder& decoder) {
  if (!decoder.has_uid()) {
    return std::nullopt;
  }
  return static_cast<uint32_t>(decoder.uid());
}

// __intrinsic_android_track_event_process, with a single row per process.
// Shared by Parser and StartDumpModule.
class AndroidTrackEventProcessTableHolder {
 public:
  explicit AndroidTrackEventProcessTableHolder(StringPool* pool)
      : table_(pool) {}

  AndroidTrackEventProcessTable& table() { return table_; }

  // Returns the row for |upid|, inserting one if needed.
  AndroidTrackEventProcessTable::RowReference GetOrInsertRow(UniquePid upid) {
    auto it_and_ins =
        upid_to_row_.Insert(upid, AndroidTrackEventProcessTable::Id{0});
    if (it_and_ins.second) {
      AndroidTrackEventProcessTable::Row row;
      row.upid = upid;
      *it_and_ins.first = table_.Insert(row).id;
    }
    return table_[*it_and_ins.first];
  }

  // Sets |start_seq_id| on |row| and indexes |row| by it. All writes of
  // start_seq_id must go through here to keep the index in sync.
  void SetStartSeqId(AndroidTrackEventProcessTable::RowReference row,
                     int64_t start_seq_id) {
    if (row.start_seq_id().has_value() && *row.start_seq_id() != start_seq_id) {
      start_seq_id_to_row_.Erase(*row.start_seq_id());
    }
    row.set_start_seq_id(start_seq_id);
    start_seq_id_to_row_[start_seq_id] = row.id();
  }

  // Returns the row currently holding |start_seq_id|, if any.
  std::optional<AndroidTrackEventProcessTable::RowReference>
  FindRowByStartSeqId(std::optional<int64_t> start_seq_id) {
    if (!start_seq_id) {
      return std::nullopt;
    }
    auto* id = start_seq_id_to_row_.Find(*start_seq_id);
    if (!id) {
      return std::nullopt;
    }
    auto row = table_[*id];
    // The row may since have been given a newer start_seq_id (same upid).
    if (row.start_seq_id() != *start_seq_id) {
      return std::nullopt;
    }
    return row;
  }

  // Returns the process matching (|pid|, |uid|, |start_seq_id|, |start_ts|), or
  // std::nullopt if none exists or the live process for |pid| contradicts any
  // known property.
  //
  // |start_seq_id| is checked first because a death event can arrive after the
  // process has already been ended and its pid reused.
  std::optional<UniquePid> FindProcess(
      TraceProcessorContext* context,
      uint32_t pid,
      std::optional<uint32_t> uid,
      std::optional<int64_t> start_seq_id,
      std::optional<int64_t> start_ts = std::nullopt) {
    if (auto row = FindRowByStartSeqId(start_seq_id)) {
      return context->storage->process_table()[row->upid()].pid() == pid
                 ? std::make_optional(row->upid())
                 : std::nullopt;
    }
    std::optional<UniquePid> upid =
        context->process_tracker->GetProcessOrNull(pid);
    if (!upid) {
      return std::nullopt;
    }
    auto process = context->storage->process_table()[*upid];
    if (uid && process.uid() && *uid != *process.uid()) {
      return std::nullopt;
    }
    if (auto* id = upid_to_row_.Find(*upid); id && start_seq_id) {
      if (auto known = table_[*id].start_seq_id();
          known && *known != *start_seq_id) {
        return std::nullopt;
      }
    }
    // With record_process_age, process.start_ts() is the kernel's creation
    // time, which separates same-uid processes across pid reuse. system_server
    // kills processes that don't attach within 10s (PROC_START_TIMEOUT), so
    // legitimate deltas are well within 30s.
    static constexpr int64_t kMaxStartTsDeltaNs = 30ll * 1000 * 1000 * 1000;
    if (start_ts && process.start_ts() &&
        std::abs(*start_ts - *process.start_ts()) > kMaxStartTsDeltaNs) {
      return std::nullopt;
    }
    return upid;
  }

  // Returns the process for a start event, creating a new one if the live
  // process for |pid| doesn't match (pid reuse).
  UniquePid GetOrStartProcess(TraceProcessorContext* context,
                              uint32_t pid,
                              std::optional<uint32_t> uid,
                              std::optional<int64_t> start_seq_id,
                              std::optional<int64_t> start_ts) {
    if (auto upid = FindProcess(context, pid, uid, start_seq_id, start_ts)) {
      return *upid;
    }
    ProcessTracker* tracker = context->process_tracker.get();
    if (!tracker->GetProcessOrNull(pid)) {
      return tracker->GetOrCreateProcess(pid);
    }
    return tracker->StartNewProcess(std::nullopt, std::nullopt, pid,
                                    kNullStringId, ThreadNamePriority::kOther);
  }

 private:
  AndroidTrackEventProcessTable table_;
  base::FlatHashMap<UniquePid, AndroidTrackEventProcessTable::Id> upid_to_row_;
  // start_seq_id is unique per process start, so unlike the pid it still
  // identifies the process after it has died and its pid has been reused.
  base::FlatHashMap<int64_t, AndroidTrackEventProcessTable::Id>
      start_seq_id_to_row_;
};

// Records AndroidProcessStartEvent, AndroidBinderDiedEvent and
// AndroidProcessDiedEvent into __intrinsic_android_track_event_process.
class Parser : public TrackEventExtensionParser {
 public:
  Parser(TrackEventExtensionParserContext* extension_parser_context,
         TraceProcessorContext* context,
         AndroidTrackEventProcessTableHolder* table)
      : TrackEventExtensionParser(extension_parser_context),
        trace_context_(context),
        unknown_process_logger_(context),
        table_(table) {
    RegisterTrackEventExtension(FBTE::kProcessStartEventFieldNumber);
    RegisterTrackEventExtension(FBTE::kBinderDiedEventFieldNumber);
    RegisterTrackEventExtension(FBTE::kProcessDiedEventFieldNumber);
  }
  ~Parser() override = default;

  Result OnTrackEventField(const TrackEventExtensionField& field,
                           const TrackEventFieldContext& event) override {
    if (event.row_kind != TrackEventFieldContext::RowKind::kSlice) {
      return Result::kIgnored;
    }
    int64_t ts = event.ts;
    MaybeReportSystemServerRestart(event);
    switch (field.id()) {
      case FBTE::kProcessStartEventFieldNumber:
        HandleProcessStart(field.Cast<FBTE::kProcessStartEvent>(), ts);
        break;
      case FBTE::kBinderDiedEventFieldNumber:
        HandleBinderDied(field.Cast<FBTE::kBinderDiedEvent>(), ts);
        break;
      case FBTE::kProcessDiedEventFieldNumber:
        HandleProcessDied(field.Cast<FBTE::kProcessDiedEvent>(), ts);
        break;
      default:
        break;
    }
    return Result::kHandled;
  }

 private:
  // These events are only emitted by system_server, on its process track, so
  // a change of the emitting process means that system_server restarted (e.g.
  // it crashed). The processes it started died with it without any death
  // event, so the trace is not reliable around the restart: report it.
  void MaybeReportSystemServerRestart(const TrackEventFieldContext& event) {
    if (!event.has_upid()) {
      return;
    }
    if (system_server_upid_ && *system_server_upid_ != event.upid) {
      const auto& processes = trace_context_->storage->process_table();
      int64_t old_pid = processes[*system_server_upid_].pid();
      int64_t new_pid = processes[event.upid].pid();
      trace_context_->import_logs_tracker->RecordParserLog(
          stats::android_system_server_restart, event.ts,
          [&](ArgsInserter& inserter) {
            inserter.AddArg(old_pid_key_, Variadic::Integer(old_pid));
            inserter.AddArg(new_pid_key_, Variadic::Integer(new_pid));
          });
    }
    system_server_upid_ = event.upid;
  }

  void SetProcessMetadata(UniquePid upid, protozero::ConstBytes process_start) {
    AndroidProcessStartEvent::Decoder evt(process_start);
    if (evt.has_uid()) {
      trace_context_->process_tracker->SetProcessUid(
          upid, static_cast<uint32_t>(evt.uid()));
    }
    if (evt.has_process_name()) {
      trace_context_->process_tracker->UpdateProcessName(
          upid, trace_context_->storage->InternString(evt.process_name()),
          ProcessNamePriority::kOther);
    }
  }

  void HandleProcessStart(protozero::ConstBytes data, int64_t ts) {
    AndroidProcessStartEvent::Decoder evt(data);
    if (!evt.has_pid() || evt.pid() <= 0) {
      return;
    }
    std::optional<int64_t> start_seq_id;
    if (evt.has_start_seq_id()) {
      start_seq_id = evt.start_seq_id();
    }
    // The event is emitted while the process starts, so the process was
    // created just before |ts|.
    UniquePid upid = table_->GetOrStartProcess(trace_context_,
                                               static_cast<uint32_t>(evt.pid()),
                                               UidOf(evt), start_seq_id, ts);
    SetProcessMetadata(upid, data);

    auto row = table_->GetOrInsertRow(upid);
    if (start_seq_id) {
      table_->SetStartSeqId(row, *start_seq_id);
    }
    if (evt.has_package_uid()) {
      row.set_package_uid(evt.package_uid());
    }
    if (evt.has_caller_uid()) {
      row.set_caller_uid(evt.caller_uid());
    }
    if (evt.has_defining_uid()) {
      row.set_defining_uid(evt.defining_uid());
    }
    if (!row.fw_start_ts().has_value()) {
      row.set_fw_start_ts(ts);
    }
    if (evt.has_trigger_type()) {
      row.set_trigger_type(
          InternEnum(trigger_type_cache_, ".com.android.internal.TriggerType",
                     static_cast<int32_t>(evt.trigger_type())));
    }
    if (evt.has_hosting_type()) {
      row.set_hosting_type(
          InternEnum(hosting_type_cache_, ".com.android.internal.HostingTypeId",
                     static_cast<int32_t>(evt.hosting_type())));
    }
    if (evt.has_hosting_name()) {
      row.set_hosting_name(
          trace_context_->storage->InternString(evt.hosting_name()));
    }
    if (evt.has_bind_application_delay_ms()) {
      row.set_bind_application_delay_ms(evt.bind_application_delay_ms());
    }
    if (evt.has_process_start_delay_ms()) {
      row.set_process_start_delay_ms(evt.process_start_delay_ms());
    }
  }

  std::optional<AndroidTrackEventProcessTable::RowReference>
  ResolveDyingProcess(uint32_t pid,
                      std::optional<uint32_t> uid,
                      std::optional<int64_t> start_seq_id,
                      int64_t ts,
                      const char* source,
                      protozero::ConstChars process_name) {
    std::optional<UniquePid> upid =
        table_->FindProcess(trace_context_, pid, uid, start_seq_id);
    if (!upid) {
      unknown_process_logger_.Record(ts, source, pid, process_name,
                                     start_seq_id);
      return std::nullopt;
    }
    auto row = table_->GetOrInsertRow(*upid);
    if (start_seq_id) {
      table_->SetStartSeqId(row, *start_seq_id);
    }
    return row;
  }

  void HandleBinderDied(protozero::ConstBytes data, int64_t ts) {
    AndroidBinderDiedEvent::Decoder evt(data);
    if (!evt.has_pid() || evt.pid() <= 0) {
      return;
    }

    auto pid = static_cast<uint32_t>(evt.pid());
    std::optional<int64_t> start_seq_id;
    if (evt.has_start_seq_id()) {
      start_seq_id = evt.start_seq_id();
    }
    // Ignores deaths for another process (e.g. an older process whose pid was
    // reused before it was ended) instead of ending the current one.
    auto row = ResolveDyingProcess(pid, UidOf(evt), start_seq_id, ts,
                                   "binder_died", evt.process_name());
    if (!row) {
      return;
    }
    // The first death wins: a duplicate or late event must not move it.
    if (row->fw_end_ts().has_value()) {
      return;
    }
    row->set_fw_end_ts(ts);
    // A row matched by start_seq_id may belong to a process that has already
    // ended some other way (e.g. sched_process_free) and whose pid has been
    // reused: only end the pid if it still refers to this process.
    if (trace_context_->process_tracker->GetProcessOrNull(pid) == row->upid()) {
      trace_context_->process_tracker->EndThread(ts, pid);
    }
  }

  // Records why a process died. Ending the process is left to
  // AndroidBinderDiedEvent, which arrives earlier.
  void HandleProcessDied(protozero::ConstBytes data, int64_t ts) {
    AndroidProcessDiedEvent::Decoder evt(data);
    if (!evt.has_pid() || evt.pid() <= 0) {
      return;
    }
    std::optional<int64_t> start_seq_id;
    if (evt.has_start_seq_id()) {
      start_seq_id = evt.start_seq_id();
    }
    auto row = ResolveDyingProcess(static_cast<uint32_t>(evt.pid()), UidOf(evt),
                                   start_seq_id, ts, "process_died",
                                   evt.process_name());
    if (!row) {
      return;
    }
    if (!row->exit_reason().has_value() && evt.has_reason()) {
      row->set_exit_reason(InternEnum(exit_reason_cache_,
                                      ".com.android.internal.AppExitReasonCode",
                                      static_cast<int32_t>(evt.reason())));
    }
    if (!row->exit_sub_reason().has_value() && evt.has_sub_reason()) {
      row->set_exit_sub_reason(InternEnum(
          exit_sub_reason_cache_, ".com.android.internal.AppExitSubReasonCode",
          static_cast<int32_t>(evt.sub_reason())));
    }
  }

  StringId InternEnum(DescriptorPool::CachedDescriptor& cache,
                      const char* enum_name,
                      int32_t value) {
    if (auto name = trace_context_->descriptor_pool_->FindEnumString(
            cache, enum_name, value)) {
      return trace_context_->storage->InternString(base::StringView(*name));
    }
    return trace_context_->storage->InternString(
        base::StringView(std::to_string(value)));
  }

  TraceProcessorContext* trace_context_;
  UnknownProcessLogger unknown_process_logger_;
  DescriptorPool::CachedDescriptor trigger_type_cache_;
  DescriptorPool::CachedDescriptor hosting_type_cache_;
  DescriptorPool::CachedDescriptor exit_reason_cache_;
  DescriptorPool::CachedDescriptor exit_sub_reason_cache_;
  AndroidTrackEventProcessTableHolder* table_;
  const StringId old_pid_key_ =
      trace_context_->storage->InternString("old_system_server_pid");
  const StringId new_pid_key_ =
      trace_context_->storage->InternString("new_system_server_pid");
  // The process emitting these events, i.e. the current system_server.
  std::optional<UniquePid> system_server_upid_;
};

// Handles the AndroidProcessStateSnapshot emitted at trace start
// (DUMP_REASON_START). It lists the processes alive when the trace started, so
// it creates them and records their start_seq_id.
class StartDumpModule : public ProtoImporterModule {
 public:
  StartDumpModule(ProtoImporterModuleContext* module_context,
                  TraceProcessorContext* context,
                  AndroidTrackEventProcessTableHolder* table)
      : ProtoImporterModule(module_context),
        trace_context_(context),
        table_(table) {
    RegisterForField(FBTP::kAndroidProcessStateFieldNumber);
  }
  ~StartDumpModule() override = default;

  void ParseField(const ParseFieldArgs& args) override {
    AndroidProcessStateSnapshot::Decoder dump(
        args.field.Cast<FBTP::kAndroidProcessState>());
    if (dump.dump_reason() != AndroidProcessStateSnapshot::DUMP_REASON_START) {
      return;
    }
    for (auto it = dump.record(); it; ++it) {
      AndroidProcessStateSnapshot::Record::Decoder rec(*it);
      if (!rec.has_pid() || rec.pid() <= 0) {
        continue;
      }
      std::optional<int64_t> start_seq_id;
      if (rec.has_start_seq_id()) {
        start_seq_id = rec.start_seq_id();
      }
      // start_time_ms is CLOCK_BOOTTIME; 0 (unknown) is not serialized.
      std::optional<int64_t> start_ts;
      if (rec.has_start_time_ms()) {
        start_ts = trace_context_->clock_tracker->ToTraceTime(
            ClockTracker::ClockId::Machine(
                protos::pbzero::BUILTIN_CLOCK_BOOTTIME),
            rec.start_time_ms() * 1000 * 1000);
      }
      UniquePid upid = table_->GetOrStartProcess(
          trace_context_, static_cast<uint32_t>(rec.pid()), UidOf(rec),
          start_seq_id, start_ts);
      if (rec.has_process_name()) {
        trace_context_->process_tracker->UpdateProcessName(
            upid, trace_context_->storage->InternString(rec.process_name()),
            ProcessNamePriority::kOther);
      }
      if (rec.has_uid()) {
        trace_context_->process_tracker->SetProcessUid(
            upid, static_cast<uint32_t>(rec.uid()));
      }
      if (start_seq_id) {
        table_->SetStartSeqId(table_->GetOrInsertRow(upid), *start_seq_id);
      }
    }
  }

 private:
  TraceProcessorContext* trace_context_;
  AndroidTrackEventProcessTableHolder* table_;
};

class AndroidFrameworkTrackEventPlugin
    : public Plugin<AndroidFrameworkTrackEventPlugin> {
 public:
  ~AndroidFrameworkTrackEventPlugin() override;

  void RegisterDataframes(std::vector<PluginDataframe>& out) override {
    EnsureTable();
    out.push_back({&table_->table().dataframe(),
                   AndroidTrackEventProcessTable::Name(),
                   {}});
  }

  void RegisterProtoImporterModules(
      ProtoImporterModuleContext* module_context,
      TraceProcessorContext* trace_context) override {
    EnsureTable();
    module_context->modules.emplace_back(std::make_unique<StartDumpModule>(
        module_context, trace_context, table_.get()));
    if (auto* ext_ctx = module_context->track_event_extension_parser_context) {
      ext_ctx->parsers.emplace_back(
          std::make_unique<Parser>(ext_ctx, trace_context, table_.get()));
    }
  }

 private:
  void EnsureTable() {
    if (!table_) {
      table_ = std::make_unique<AndroidTrackEventProcessTableHolder>(
          trace_context_->storage->mutable_string_pool());
    }
  }

  std::unique_ptr<AndroidTrackEventProcessTableHolder> table_;
};

AndroidFrameworkTrackEventPlugin::~AndroidFrameworkTrackEventPlugin() = default;

}  // namespace

void RegisterPlugin() {
  static PluginRegistration reg(
      []() -> std::unique_ptr<PluginBase> {
        return std::make_unique<AndroidFrameworkTrackEventPlugin>();
      },
      AndroidFrameworkTrackEventPlugin::kPluginId,
      AndroidFrameworkTrackEventPlugin::kDepIds.data(),
      AndroidFrameworkTrackEventPlugin::kDepIds.size());
  base::ignore_result(reg);
}

}  // namespace perfetto::trace_processor::android_framework_track_event
