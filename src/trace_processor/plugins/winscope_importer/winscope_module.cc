/*
 * Copyright (C) 2023 The Android Open Source Project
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

#include "src/trace_processor/plugins/winscope_importer/winscope_module.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/base64.h"
#include "perfetto/ext/base/string_view.h"
#include "perfetto/protozero/field.h"
#include "perfetto/protozero/proto_decoder.h"
#include "perfetto/protozero/proto_utils.h"
#include "perfetto/trace_processor/ref_counted.h"
#include "perfetto/trace_processor/trace_blob_view.h"
#include "protos/perfetto/trace/trace_packet.pbzero.h"
#include "protos/third_party/android/frameworks/base/proto/tracing/frameworks_base_interned_data.pbzero.h"
#include "protos/third_party/android/frameworks/base/proto/tracing/winscope/frameworks_base_winscope.pbzero.h"
#include "protos/third_party/android/frameworks/native/tracing/frameworks_native_interned_data.pbzero.h"
#include "protos/third_party/android/frameworks/native/tracing/winscope/android_input_event.pbzero.h"
#include "protos/third_party/android/frameworks/native/tracing/winscope/frameworks_native_winscope.pbzero.h"
#include "src/trace_processor/importers/common/arg_sink.h"
#include "src/trace_processor/importers/common/args_tracker.h"
#include "src/trace_processor/importers/common/parser_types.h"
#include "src/trace_processor/importers/common/stats_tracker.h"
#include "src/trace_processor/importers/proto/packet_sequence_state_generation.h"
#include "src/trace_processor/importers/proto/proto_importer_module.h"
#include "src/trace_processor/plugins/winscope_importer/shell_transitions_tracker.h"
#include "src/trace_processor/plugins/winscope_importer/winscope_proto_mapping.h"
#include "src/trace_processor/storage/stats.h"
#include "src/trace_processor/tables/winscope_tables_py.h"

namespace perfetto::trace_processor {

using com::android::internal::pbzero::AndroidInputEvent;
using com::android::internal::pbzero::FrameworksBaseInternedData;
using com::android::internal::pbzero::FrameworksBaseWinscopeExtensions;
using com::android::internal::pbzero::FrameworksBaseWinscopeTracePacket;
using com::android::internal::pbzero::FrameworksNativeInternedData;
using com::android::internal::pbzero::FrameworksNativeWinscopeExtensions;
using com::android::internal::pbzero::FrameworksNativeWinscopeTracePacket;
using com::android::internal::pbzero::WinscopeExtensions;
using perfetto::protos::pbzero::TracePacket;

namespace {

// Must match the order of WinscopeModule::BufferTraceType.
constexpr std::array<const char*, 13> kBufferTraceTypeNames = {
    "protolog",
    "protolog_viewer_config",
    "surfaceflinger_layers_snapshot",
    "surfaceflinger_transactions",
    "window_manager_shell_transitions",
    "inputmethod_clients",
    "inputmethod_manager_service",
    "inputmethod_service",
    "viewcapture",
    "window_manager",
    "input_motion_events",
    "input_key_events",
    "input_event_dispatch",
};

constexpr bool IsLengthDelimited(protozero::proto_utils::ProtoWireType type) {
  return type == protozero::proto_utils::ProtoWireType::kLengthDelimited;
}

}  // namespace

WinscopeModule::WinscopeModule(
    ProtoImporterModuleContext* module_context,
    TraceProcessorContext* context,
    tables::WinscopeBufferStatsTable* buffer_stats_table)
    : ProtoImporterModule(module_context),
      context_{context},
      args_parser_{*context->descriptor_pool_,
                   *context->storage->mutable_string_pool()},
      buffer_stats_table_(buffer_stats_table),
      surfaceflinger_layers_parser_(&context_),
      surfaceflinger_transactions_parser_(context),
      shell_transitions_parser_(&context_),
      protolog_parser_(&context_),
      android_input_event_parser_(context),
      viewcapture_parser_(&context_),
      windowmanager_parser_(&context_) {
  static_assert(kBufferTraceTypeNames.size() == kBufferTraceTypeCount);
  constexpr uint32_t kWinscopeFields[] = {
      FrameworksNativeWinscopeTracePacket::
          kSurfaceflingerLayersSnapshotFieldNumber,
      FrameworksNativeWinscopeTracePacket::
          kSurfaceflingerTransactionsFieldNumber,
      FrameworksBaseWinscopeTracePacket::kShellTransitionFieldNumber,
      FrameworksBaseWinscopeTracePacket::kShellHandlerMappingsFieldNumber,
      FrameworksNativeWinscopeTracePacket::kProtologMessageFieldNumber,
      FrameworksNativeWinscopeTracePacket::kProtologViewerConfigFieldNumber,
      FrameworksNativeWinscopeTracePacket::kWinscopeExtensionsFieldNumber,
  };
  for (uint32_t field_id : kWinscopeFields) {
    RegisterForField(field_id);
    RegisterForRawField(field_id);
  }
  RegisterForRawField(TracePacket::kProtovmsFieldNumber);
  RegisterForRawField(TracePacket::kInternedDataFieldNumber);
}

bool WinscopeModule::OnRawPacketField(TracePacketField field,
                                      const TraceBlobView& packet) {
  if (!IsLengthDelimited(field.type())) {
    return false;
  }
  if (field.id() == TracePacket::kProtovmsFieldNumber) {
    RecordProtoVmsStats(field.Cast<TracePacket::kProtovms>());
    return true;
  }

  std::optional<BufferTraceType> type;
  if (field.id() == TracePacket::kInternedDataFieldNumber) {
    protozero::ProtoDecoder decoder(field.Cast<TracePacket::kInternedData>());
    for (protozero::Field sub = decoder.ReadField(); sub.valid();
         sub = decoder.ReadField()) {
      if (!IsLengthDelimited(sub.type())) {
        continue;
      }
      switch (sub.id()) {
        case FrameworksNativeInternedData::kProtologStringArgsFieldNumber:
        case FrameworksNativeInternedData::kProtologStacktraceFieldNumber:
          type = BufferTraceType::kProtoLog;
          break;
        case FrameworksBaseInternedData::kViewcapturePackageNameFieldNumber:
        case FrameworksBaseInternedData::kViewcaptureWindowNameFieldNumber:
        case FrameworksBaseInternedData::kViewcaptureViewIdFieldNumber:
        case FrameworksBaseInternedData::kViewcaptureClassNameFieldNumber:
        case FrameworksBaseInternedData::
            kViewcaptureContentDescriptionFieldNumber:
        case FrameworksBaseInternedData::kViewcaptureTextFieldNumber:
          type = BufferTraceType::kViewCapture;
          break;
        default:
          break;
      }
      if (type) {
        break;
      }
    }
  } else {
    type = ClassifyWinscopeField(field);
  }

  if (!type) {
    return false;
  }
  auto& counters = buffer_counters_[static_cast<size_t>(*type)];
  ++counters.packet_count;
  counters.size_bytes += static_cast<int64_t>(packet.length());
  return true;
}

ModuleResult WinscopeModule::TokenizePacket(const TokenizePacketArgs& args) {
  switch (args.field.id()) {
    case FrameworksNativeWinscopeTracePacket::kProtologViewerConfigFieldNumber:
      protolog_parser_.ParseAndAddViewerConfigToMessageDecoder(
          args.field.Cast<
              FrameworksNativeWinscopeTracePacket::kProtologViewerConfig>(),
          args.packet->offset());
      return ModuleResult::Handled();
  }

  return ModuleResult::Ignored();
}

void WinscopeModule::ParseField(const ParseFieldArgs& args) {
  std::optional<uint32_t> sequence_id;
  if (args.decoder.has_trusted_packet_sequence_id()) {
    sequence_id = args.decoder.trusted_packet_sequence_id();
  }
  switch (args.field.id()) {
    case FrameworksNativeWinscopeTracePacket::
        kSurfaceflingerLayersSnapshotFieldNumber:
      surfaceflinger_layers_parser_.Parse(
          args.ts,
          args.field.Cast<FrameworksNativeWinscopeTracePacket::
                              kSurfaceflingerLayersSnapshot>(),
          sequence_id);
      return;
    case FrameworksNativeWinscopeTracePacket::
        kSurfaceflingerTransactionsFieldNumber:
      surfaceflinger_transactions_parser_.Parse(
          args.ts, args.field.Cast<FrameworksNativeWinscopeTracePacket::
                                       kSurfaceflingerTransactions>());
      return;
    case FrameworksBaseWinscopeTracePacket::kShellTransitionFieldNumber:
      shell_transitions_parser_.ParseTransition(
          args.field
              .Cast<FrameworksBaseWinscopeTracePacket::kShellTransition>());
      return;
    case FrameworksBaseWinscopeTracePacket::kShellHandlerMappingsFieldNumber:
      shell_transitions_parser_.ParseHandlerMappings(
          args.field.Cast<
              FrameworksBaseWinscopeTracePacket::kShellHandlerMappings>());
      return;
    case FrameworksNativeWinscopeTracePacket::kProtologMessageFieldNumber: {
      std::optional<int32_t> trusted_pid;
      if (args.decoder.has_trusted_pid()) {
        trusted_pid = args.decoder.trusted_pid();
      }
      std::optional<int32_t> trusted_uid;
      if (args.decoder.has_trusted_uid()) {
        trusted_uid = args.decoder.trusted_uid();
      }
      protolog_parser_.ParseProtoLogMessage(
          args.data.sequence_state.get(),
          args.field
              .Cast<FrameworksNativeWinscopeTracePacket::kProtologMessage>(),
          args.ts, trusted_pid, trusted_uid);
      return;
    }
    case FrameworksNativeWinscopeTracePacket::kWinscopeExtensionsFieldNumber:
      ParseWinscopeExtensionsData(
          args.field
              .Cast<FrameworksNativeWinscopeTracePacket::kWinscopeExtensions>(),
          args.ts, args.data, sequence_id);
      return;
  }
}

void WinscopeModule::ParseWinscopeExtensionsData(
    protozero::ConstBytes blob,
    int64_t timestamp,
    const TracePacketData& data,
    std::optional<uint32_t> sequence_id) {
  // WinscopeExtensions is purely a carrier of extension fields: walk them
  // all in wire order and dispatch on the field id.
  protozero::ProtoDecoder decoder(blob);
  for (protozero::Field f = decoder.ReadField(); f.valid();
       f = decoder.ReadField()) {
    TypedProtoField field(f);
    switch (field.id()) {
      case FrameworksBaseWinscopeExtensions::kInputmethodClientsFieldNumber:
        ParseInputMethodClientsData(
            timestamp,
            field
                .Cast<FrameworksBaseWinscopeExtensions::kInputmethodClients>());
        return;
      case FrameworksBaseWinscopeExtensions::
          kInputmethodManagerServiceFieldNumber:
        ParseInputMethodManagerServiceData(
            timestamp, field.Cast<FrameworksBaseWinscopeExtensions::
                                      kInputmethodManagerService>());
        return;
      case FrameworksBaseWinscopeExtensions::kInputmethodServiceFieldNumber:
        ParseInputMethodServiceData(
            timestamp,
            field
                .Cast<FrameworksBaseWinscopeExtensions::kInputmethodService>());
        return;
      case FrameworksBaseWinscopeExtensions::kViewcaptureFieldNumber:
        viewcapture_parser_.Parse(
            timestamp,
            field.Cast<FrameworksBaseWinscopeExtensions::kViewcapture>(),
            data.sequence_state.get());
        return;
      case FrameworksNativeWinscopeExtensions::kAndroidInputEventFieldNumber:
        android_input_event_parser_.ParseAndroidInputEvent(
            timestamp,
            field.Cast<
                FrameworksNativeWinscopeExtensions::kAndroidInputEvent>());
        return;
      case FrameworksBaseWinscopeExtensions::kWindowmanagerFieldNumber:
        windowmanager_parser_.Parse(
            timestamp,
            field.Cast<FrameworksBaseWinscopeExtensions::kWindowmanager>(),
            sequence_id);
        return;
    }
  }
}

void WinscopeModule::ParseInputMethodClientsData(int64_t timestamp,
                                                 protozero::ConstBytes blob) {
  auto* trace_processor_context = context_.trace_processor_context_;
  tables::InputMethodClientsTable::Row row;
  row.ts = timestamp;
  row.base64_proto_id = trace_processor_context->storage->mutable_string_pool()
                            ->InternString(base::StringView(
                                base::Base64Encode(blob.data, blob.size)))
                            .raw_id();
  auto rowId =
      trace_processor_context->storage->mutable_inputmethod_clients_table()
          ->Insert(row)
          .id;

  auto inserter = trace_processor_context->args_tracker->AddArgsTo(rowId);
  util::ProtoArgsEnv env(timestamp,
                         trace_processor_context->process_tracker.get());
  ArgsInserterSink writer(inserter);
  base::Status status =
      args_parser_.ParseMessage(blob,
                                *util::winscope_proto_mapping::GetProtoName(
                                    tables::InputMethodClientsTable::Name()),
                                nullptr /* parse all fields */, env, writer);
  if (!status.ok()) {
    trace_processor_context->stats_tracker->IncrementStats(
        stats::winscope_inputmethod_clients_parse_errors);
  }
}

void WinscopeModule::ParseInputMethodManagerServiceData(
    int64_t timestamp,
    protozero::ConstBytes blob) {
  auto* trace_processor_context = context_.trace_processor_context_;
  tables::InputMethodManagerServiceTable::Row row;
  row.ts = timestamp;
  row.base64_proto_id = trace_processor_context->storage->mutable_string_pool()
                            ->InternString(base::StringView(
                                base::Base64Encode(blob.data, blob.size)))
                            .raw_id();
  auto rowId = trace_processor_context->storage
                   ->mutable_inputmethod_manager_service_table()
                   ->Insert(row)
                   .id;

  auto inserter = trace_processor_context->args_tracker->AddArgsTo(rowId);
  util::ProtoArgsEnv env(timestamp,
                         trace_processor_context->process_tracker.get());
  ArgsInserterSink writer(inserter);
  base::Status status = args_parser_.ParseMessage(
      blob,
      *util::winscope_proto_mapping::GetProtoName(
          tables::InputMethodManagerServiceTable::Name()),
      nullptr /* parse all fields */, env, writer);
  if (!status.ok()) {
    trace_processor_context->stats_tracker->IncrementStats(
        stats::winscope_inputmethod_manager_service_parse_errors);
  }
}

void WinscopeModule::ParseInputMethodServiceData(int64_t timestamp,
                                                 protozero::ConstBytes blob) {
  auto* trace_processor_context = context_.trace_processor_context_;
  tables::InputMethodServiceTable::Row row;
  row.ts = timestamp;
  row.base64_proto_id = trace_processor_context->storage->mutable_string_pool()
                            ->InternString(base::StringView(
                                base::Base64Encode(blob.data, blob.size)))
                            .raw_id();
  auto rowId =
      trace_processor_context->storage->mutable_inputmethod_service_table()
          ->Insert(row)
          .id;

  auto inserter = trace_processor_context->args_tracker->AddArgsTo(rowId);
  util::ProtoArgsEnv env(timestamp,
                         trace_processor_context->process_tracker.get());
  ArgsInserterSink writer(inserter);
  base::Status status =
      args_parser_.ParseMessage(blob,
                                *util::winscope_proto_mapping::GetProtoName(
                                    tables::InputMethodServiceTable::Name()),
                                nullptr /* parse all fields */, env, writer);
  if (!status.ok()) {
    trace_processor_context->stats_tracker->IncrementStats(
        stats::winscope_inputmethod_service_parse_errors);
  }
}

// static
std::optional<WinscopeModule::BufferTraceType>
WinscopeModule::ClassifyWinscopeField(TracePacketField field) {
  switch (field.id()) {
    case FrameworksNativeWinscopeTracePacket::
        kSurfaceflingerLayersSnapshotFieldNumber:
      return BufferTraceType::kSurfaceFlingerLayersSnapshot;
    case FrameworksNativeWinscopeTracePacket::
        kSurfaceflingerTransactionsFieldNumber:
      return BufferTraceType::kSurfaceFlingerTransactions;
    case FrameworksBaseWinscopeTracePacket::kShellTransitionFieldNumber:
    case FrameworksBaseWinscopeTracePacket::kShellHandlerMappingsFieldNumber:
      return BufferTraceType::kWindowManagerShellTransitions;
    case FrameworksNativeWinscopeTracePacket::kProtologMessageFieldNumber:
      return BufferTraceType::kProtoLog;
    case FrameworksNativeWinscopeTracePacket::kProtologViewerConfigFieldNumber:
      return BufferTraceType::kProtoLogViewerConfig;
    case FrameworksNativeWinscopeTracePacket::kWinscopeExtensionsFieldNumber: {
      protozero::ProtoDecoder ext_decoder(
          field.Cast<
              FrameworksNativeWinscopeTracePacket::kWinscopeExtensions>());
      for (protozero::Field ext = ext_decoder.ReadField(); ext.valid();
           ext = ext_decoder.ReadField()) {
        if (!IsLengthDelimited(ext.type())) {
          continue;
        }
        switch (ext.id()) {
          case FrameworksBaseWinscopeExtensions::kInputmethodClientsFieldNumber:
            return BufferTraceType::kInputMethodClients;
          case FrameworksBaseWinscopeExtensions::
              kInputmethodManagerServiceFieldNumber:
            return BufferTraceType::kInputMethodManagerService;
          case FrameworksBaseWinscopeExtensions::kInputmethodServiceFieldNumber:
            return BufferTraceType::kInputMethodService;
          case FrameworksBaseWinscopeExtensions::kViewcaptureFieldNumber:
            return BufferTraceType::kViewCapture;
          case FrameworksBaseWinscopeExtensions::kWindowmanagerFieldNumber:
          case FrameworksBaseWinscopeExtensions::kWindowmanagerPatchFieldNumber:
            return BufferTraceType::kWindowManager;
          case FrameworksNativeWinscopeExtensions::
              kSurfaceflingerLayersPatchFieldNumber:
            return BufferTraceType::kSurfaceFlingerLayersSnapshot;
          case FrameworksNativeWinscopeExtensions::
              kAndroidInputEventFieldNumber: {
            protozero::ProtoDecoder input_decoder(ext.as_bytes());
            for (protozero::Field in = input_decoder.ReadField(); in.valid();
                 in = input_decoder.ReadField()) {
              if (!IsLengthDelimited(in.type())) {
                continue;
              }
              switch (in.id()) {
                case AndroidInputEvent::kDispatcherMotionEventFieldNumber:
                case AndroidInputEvent::
                    kDispatcherMotionEventRedactedFieldNumber:
                  return BufferTraceType::kInputMotionEvents;
                case AndroidInputEvent::kDispatcherKeyEventFieldNumber:
                case AndroidInputEvent::kDispatcherKeyEventRedactedFieldNumber:
                  return BufferTraceType::kInputKeyEvents;
                case AndroidInputEvent::
                    kDispatcherWindowDispatchEventFieldNumber:
                case AndroidInputEvent::
                    kDispatcherWindowDispatchEventRedactedFieldNumber:
                  return BufferTraceType::kInputEventDispatch;
                default:
                  break;
              }
            }
            break;
          }
          default:
            break;
        }
      }
      return std::nullopt;
    }
    default:
      return std::nullopt;
  }
}

// static
std::optional<WinscopeModule::BufferTraceType>
WinscopeModule::ClassifyProtoVmState(protozero::ConstBytes state) {
  protozero::ProtoDecoder state_decoder(state);
  for (protozero::Field f = state_decoder.ReadField(); f.valid();
       f = state_decoder.ReadField()) {
    if (!IsLengthDelimited(f.type())) {
      continue;
    }
    if (f.id() == FrameworksNativeWinscopeTracePacket::
                      kSurfaceflingerLayersSnapshotFieldNumber) {
      return BufferTraceType::kSurfaceFlingerLayersSnapshot;
    }
    if (f.id() ==
        FrameworksNativeWinscopeTracePacket::kWinscopeExtensionsFieldNumber) {
      protozero::ProtoDecoder ext_decoder(f.as_bytes());
      for (protozero::Field ext = ext_decoder.ReadField(); ext.valid();
           ext = ext_decoder.ReadField()) {
        if (!IsLengthDelimited(ext.type())) {
          continue;
        }
        switch (ext.id()) {
          case FrameworksBaseWinscopeExtensions::kWindowmanagerFieldNumber:
            return BufferTraceType::kWindowManager;
          case FrameworksBaseWinscopeExtensions::kViewcaptureFieldNumber:
            return BufferTraceType::kViewCapture;
          default:
            break;
        }
      }
    }
  }
  return std::nullopt;
}

void WinscopeModule::RecordProtoVmsStats(protozero::ConstBytes protovms) {
  protozero::ProtoDecoder protovms_decoder(protovms);
  for (protozero::Field inst = protovms_decoder.ReadField(); inst.valid();
       inst = protovms_decoder.ReadField()) {
    if (inst.id() != TracePacket::ProtoVms::kInstanceFieldNumber ||
        !IsLengthDelimited(inst.type())) {
      continue;
    }
    protozero::ProtoDecoder inst_decoder(inst.as_bytes());
    for (protozero::Field f = inst_decoder.ReadField(); f.valid();
         f = inst_decoder.ReadField()) {
      if (f.id() != TracePacket::ProtoVms::Instance::kStateFieldNumber ||
          !IsLengthDelimited(f.type())) {
        continue;
      }
      protozero::ConstBytes state = f.as_bytes();
      if (state.size == 0) {
        break;
      }
      if (auto type = ClassifyProtoVmState(state)) {
        buffer_counters_[static_cast<size_t>(*type)].protovm_state_bytes +=
            static_cast<int64_t>(state.size);
      }
      break;
    }
  }
}

void WinscopeModule::FlushBufferStats() {
  auto* tp_ctx = context_.trace_processor_context_;
  StringPool* pool = tp_ctx->storage->mutable_string_pool();
  MachineId machine_id = tp_ctx->machine_id();
  TraceId trace_id = tp_ctx->trace_id();
  for (size_t i = 0; i < buffer_counters_.size(); ++i) {
    const BufferCounters& c = buffer_counters_[i];
    if (c.packet_count == 0 && c.protovm_state_bytes == 0) {
      continue;
    }
    tables::WinscopeBufferStatsTable::Row row;
    row.trace_id = trace_id;
    row.machine_id = machine_id;
    row.trace_type = pool->InternString(kBufferTraceTypeNames[i]);
    row.packet_count = c.packet_count;
    row.size_bytes = c.size_bytes;
    row.protovm_state_bytes = c.protovm_state_bytes;
    buffer_stats_table_->Insert(row);
  }
  buffer_counters_ = {};
}

void WinscopeModule::OnEventsFullyExtracted() {
  context_.shell_transitions_tracker_.Flush();
  FlushBufferStats();
}

}  // namespace perfetto::trace_processor
