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

#include "src/trace_processor/plugins/android_process_state/android_process_state_module.h"

#include <cstdint>
#include <memory>
#include <utility>

#include "src/trace_processor/plugins/android_process_state/android_process_state_tracker.h"
#include "src/trace_processor/plugins/android_process_state/android_service_state_parser.h"

#include "protos/third_party/android/frameworks/base/proto/tracing/frameworks_base_trace_packet.pbzero.h"
#include "protos/third_party/android/frameworks/base/proto/tracing/frameworks_base_track_event.pbzero.h"

namespace perfetto::trace_processor::android_process_state {
namespace {
namespace fb = com::android::internal::pbzero;
}  // namespace

AndroidProcessStateModule::AndroidProcessStateModule(
    ProtoImporterModuleContext* module_context,
    std::unique_ptr<AndroidProcessStateTracker> tracker,
    std::unique_ptr<AndroidServiceStateParser> service_parser)
    : ProtoImporterModule(module_context),
      tracker_(std::move(tracker)),
      service_parser_(std::move(service_parser)) {
  RegisterForField(
      fb::FrameworksBaseTracePacket::kAndroidProcessStateFieldNumber);
  RegisterForField(
      fb::FrameworksBaseTracePacket::kAndroidFreezerStateFieldNumber);
  RegisterForField(
      fb::FrameworksBaseTracePacket::kAndroidServiceStateFieldNumber);
}

AndroidProcessStateModule::~AndroidProcessStateModule() = default;

void AndroidProcessStateModule::ParseField(const ParseFieldArgs& args) {
  switch (args.field.id()) {
    case fb::FrameworksBaseTracePacket::kAndroidProcessStateFieldNumber:
      tracker_->ParseProcessStateDump(
          args.ts,
          args.field
              .Cast<fb::FrameworksBaseTracePacket::kAndroidProcessState>());
      break;
    case fb::FrameworksBaseTracePacket::kAndroidFreezerStateFieldNumber:
      tracker_->ParseFreezerDump(
          args.ts,
          args.field
              .Cast<fb::FrameworksBaseTracePacket::kAndroidFreezerState>());
      break;
    case fb::FrameworksBaseTracePacket::kAndroidServiceStateFieldNumber:
      service_parser_->ParseServiceStateDump(
          args.ts,
          args.field
              .Cast<fb::FrameworksBaseTracePacket::kAndroidServiceState>());
      break;
    default:
      break;
  }
}

void AndroidProcessStateModule::OnEventsFullyExtracted() {
  tracker_->Finalize();
}

AndroidProcessStateExtensionParser::AndroidProcessStateExtensionParser(
    TrackEventExtensionParserContext* context,
    AndroidProcessStateTracker* tracker,
    AndroidServiceStateParser* service_parser)
    : TrackEventExtensionParser(context),
      tracker_(tracker),
      service_parser_(service_parser) {
  RegisterTrackEventExtension(
      fb::FrameworksBaseTrackEvent::kProcessStateChangedEventFieldNumber);
  RegisterTrackEventExtension(
      fb::FrameworksBaseTrackEvent::kProcessStateDiedEventFieldNumber);
  RegisterTrackEventExtension(
      fb::FrameworksBaseTrackEvent::kFreezerEventFieldNumber);
  RegisterTrackEventExtension(
      fb::FrameworksBaseTrackEvent::kProcessGroupChangedEventFieldNumber);
  RegisterTrackEventExtension(
      fb::FrameworksBaseTrackEvent::kServiceStateChangedEventFieldNumber);
  RegisterTrackEventExtension(
      fb::FrameworksBaseTrackEvent::kFgServiceStateChangedEventFieldNumber);
}

AndroidProcessStateExtensionParser::~AndroidProcessStateExtensionParser() =
    default;

TrackEventExtensionParser::Result
AndroidProcessStateExtensionParser::OnTrackEventField(
    const TrackEventExtensionField& field,
    const TrackEventFieldContext& event) {
  if (event.row_kind != TrackEventFieldContext::RowKind::kSlice) {
    return Result::kIgnored;
  }
  int64_t ts = event.ts;
  switch (field.id()) {
    case fb::FrameworksBaseTrackEvent::kProcessStateChangedEventFieldNumber:
      tracker_->ParseProcessStateChange(
          ts,
          field
              .Cast<fb::FrameworksBaseTrackEvent::kProcessStateChangedEvent>());
      break;
    case fb::FrameworksBaseTrackEvent::kProcessStateDiedEventFieldNumber:
      tracker_->ParseProcessStateDied(
          ts,
          field.Cast<fb::FrameworksBaseTrackEvent::kProcessStateDiedEvent>());
      break;
    case fb::FrameworksBaseTrackEvent::kFreezerEventFieldNumber:
      tracker_->ParseFreezerEvent(
          ts, field.Cast<fb::FrameworksBaseTrackEvent::kFreezerEvent>());
      break;
    case fb::FrameworksBaseTrackEvent::kProcessGroupChangedEventFieldNumber:
      tracker_->ParseProcessGroupChange(
          ts,
          field
              .Cast<fb::FrameworksBaseTrackEvent::kProcessGroupChangedEvent>());
      break;
    case fb::FrameworksBaseTrackEvent::kServiceStateChangedEventFieldNumber:
    case fb::FrameworksBaseTrackEvent::kFgServiceStateChangedEventFieldNumber: {
      protozero::ConstBytes bytes =
          field.id() == fb::FrameworksBaseTrackEvent::
                            kServiceStateChangedEventFieldNumber
              ? field.Cast<
                    fb::FrameworksBaseTrackEvent::kServiceStateChangedEvent>()
              : field.Cast<fb::FrameworksBaseTrackEvent::
                               kFgServiceStateChangedEvent>();
      service_parser_->ParseServiceStateEvent(ts, event.slice_id(), bytes);
      // Return kIgnored so the TrackEvent importer still reflects this
      // extension into slice args (slice.name and slice.arg_set_id).
      return Result::kIgnored;
    }
    default:
      break;
  }
  return Result::kHandled;
}

}  // namespace perfetto::trace_processor::android_process_state
