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
#include "src/trace_processor/plugins/android_process_state/android_service_state_tracker.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/slice_tables_py.h"
#include "src/trace_processor/types/trace_processor_context.h"

#include "protos/third_party/android/frameworks/base/proto/tracing/frameworks_base_trace_packet.pbzero.h"
#include "protos/third_party/android/frameworks/base/proto/tracing/frameworks_base_track_event.pbzero.h"

namespace perfetto::trace_processor::android_process_state {
namespace {
namespace fb = com::android::internal::pbzero;
}  // namespace

AndroidProcessStateModule::AndroidProcessStateModule(
    ProtoImporterModuleContext* module_context,
    std::unique_ptr<AndroidProcessStateTracker> tracker,
    std::unique_ptr<AndroidServiceStateTracker> service_tracker)
    : ProtoImporterModule(module_context),
      tracker_(std::move(tracker)),
      service_tracker_(std::move(service_tracker)) {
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
      service_tracker_->ParseServiceStateDump(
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
  service_tracker_->Finalize();
}

AndroidProcessStateExtensionParser::AndroidProcessStateExtensionParser(
    TrackEventExtensionParserContext* context,
    TraceProcessorContext* trace_context,
    AndroidProcessStateTracker* tracker,
    AndroidServiceStateTracker* service_tracker)
    : TrackEventExtensionParser(context),
      trace_context_(trace_context),
      tracker_(tracker),
      service_tracker_(service_tracker) {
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
      return Result::kHandled;
    case fb::FrameworksBaseTrackEvent::kProcessStateDiedEventFieldNumber:
      tracker_->ParseProcessStateDied(
          ts,
          field.Cast<fb::FrameworksBaseTrackEvent::kProcessStateDiedEvent>());
      return Result::kHandled;
    case fb::FrameworksBaseTrackEvent::kFreezerEventFieldNumber:
      tracker_->ParseFreezerEvent(
          ts, field.Cast<fb::FrameworksBaseTrackEvent::kFreezerEvent>());
      return Result::kHandled;
    case fb::FrameworksBaseTrackEvent::kProcessGroupChangedEventFieldNumber:
      tracker_->ParseProcessGroupChange(
          ts,
          field
              .Cast<fb::FrameworksBaseTrackEvent::kProcessGroupChangedEvent>());
      return Result::kHandled;
    case fb::FrameworksBaseTrackEvent::kServiceStateChangedEventFieldNumber:
    case fb::FrameworksBaseTrackEvent::kFgServiceStateChangedEventFieldNumber: {
      std::optional<StringId> event_name =
          trace_context_->storage->slice_table()[event.slice_id()].name();
      protozero::ConstBytes bytes =
          field.id() == fb::FrameworksBaseTrackEvent::
                            kServiceStateChangedEventFieldNumber
              ? field.Cast<
                    fb::FrameworksBaseTrackEvent::kServiceStateChangedEvent>()
              : field.Cast<fb::FrameworksBaseTrackEvent::
                               kFgServiceStateChangedEvent>();
      service_tracker_->ParseServiceStateEvent(ts, event_name, bytes);
      // Return kIgnored so the TrackEvent importer still reflects this
      // extension into slice args: existing queries/tests inspect the raw
      // slice args, and not all service events/fields (e.g. service_start,
      // intent_action) are ingested into intrinsic tables.
      return Result::kIgnored;
    }
    default:
      return Result::kHandled;
  }
}

}  // namespace perfetto::trace_processor::android_process_state
