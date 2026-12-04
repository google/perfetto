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

#ifndef SRC_TRACE_PROCESSOR_IMPORTERS_PROTO_PACKET_SOURCE_FOR_FIELD_H_
#define SRC_TRACE_PROCESSOR_IMPORTERS_PROTO_PACKET_SOURCE_FOR_FIELD_H_

#include <cstdint>

#include "src/trace_processor/importers/common/packet_source.h"

#include "protos/perfetto/trace/trace_packet.pbzero.h"
#include "protos/third_party/android/connectivity/network_trace.pbzero.h"
#include "protos/third_party/android/frameworks/base/proto/tracing/frameworks_base_trace_packet.pbzero.h"
#include "protos/third_party/android/frameworks/native/tracing/frameworks_native_trace_packet.pbzero.h"

namespace perfetto::trace_processor {

// The one TracePacket field -> PacketSource map. Sorter sinks (which set the
// source of the event they parse) and tokenizers (which record the source's
// timestamps) both call it, so the two sides can't drift apart.
//
// For a generic packet, both sides use the first-registered-field rule: the
// source is PacketSourceForField() of the first field of the packet that has a
// registered ProtoImporterModule, or kSystemInfoAndProbes if none has one.
//
// Sources are coarse: unlisted fields share kSystemInfoAndProbes, so a slice
// written from such a packet (e.g. by android_probes or pixel_modem) gets a
// claim window that ends at the trace's last packet of any of those fields.
inline PacketSource PacketSourceForField(uint32_t field_id) {
  using ::android::net::connectivity::tracing::pbzero::ConnectivityTracePacket;
  using ::com::android::internal::pbzero::FrameworksBaseTracePacket;
  using ::com::android::internal::pbzero::FrameworksNativeTracePacket;
  using protos::pbzero::TracePacket;
  switch (field_id) {
    case TracePacket::kProcessStatsFieldNumber:
    case TracePacket::kProcessTreeFieldNumber:
      return PacketSource::kProcessStats;
    case TracePacket::kSysStatsFieldNumber:
      return PacketSource::kSysStats;
    case TracePacket::kBatteryFieldNumber:
      return PacketSource::kBattery;
    case TracePacket::kPowerRailsFieldNumber:
      return PacketSource::kPowerRails;
    case TracePacket::kAndroidEnergyEstimationBreakdownFieldNumber:
      return PacketSource::kEnergyEstimationBreakdown;
    case TracePacket::kEntityStateResidencyFieldNumber:
      return PacketSource::kEntityStateResidency;
    case TracePacket::kCpuPerUidDataFieldNumber:
      return PacketSource::kAndroidCpuPerUid;
    case TracePacket::kKernelWakelockDataFieldNumber:
      return PacketSource::kAndroidKernelWakelocks;
    case FrameworksBaseTracePacket::kAppWakelockBundleFieldNumber:
      return PacketSource::kAppWakelocks;
    case ConnectivityTracePacket::kNetworkPacketFieldNumber:
    case ConnectivityTracePacket::kNetworkPacketBundleFieldNumber:
      return PacketSource::kNetworkTrace;
    case TracePacket::kGpuCounterEventFieldNumber:
    case TracePacket::kGpuRenderStageEventFieldNumber:
    case TracePacket::kGpuLogFieldNumber:
    case TracePacket::kGpuMemTotalEventFieldNumber:
      return PacketSource::kGpuEvent;
    case FrameworksNativeTracePacket::kFrameTimelineEventFieldNumber:
      return PacketSource::kFrameTimeline;
    case TracePacket::kStatsdAtomFieldNumber:
      return PacketSource::kStatsd;
    case TracePacket::kTrackEventFieldNumber:
    case TracePacket::kTrackDescriptorFieldNumber:
    case TracePacket::kThreadDescriptorFieldNumber:
    case TracePacket::kProcessDescriptorFieldNumber:
      return PacketSource::kTrackEvent;
    default:
      return PacketSource::kSystemInfoAndProbes;
  }
}

}  // namespace perfetto::trace_processor

#endif  // SRC_TRACE_PROCESSOR_IMPORTERS_PROTO_PACKET_SOURCE_FOR_FIELD_H_
