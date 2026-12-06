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

#ifndef SRC_TRACE_PROCESSOR_IMPORTERS_COMMON_PACKET_SOURCE_H_
#define SRC_TRACE_PROCESSOR_IMPORTERS_COMMON_PACKET_SOURCE_H_

#include <cstdint>

namespace perfetto::trace_processor {

// The data source an event came from. A trace's claim on a track lasts until
// that trace's last tokenized event from the same source (see TrackTracker).
// Kept free of dependencies so that sorter sinks and tokenizers don't need to
// include track_tracker.h.
enum class PacketSource : uint8_t {
  kUnknown = 0,
  // TracePacket fields unless noted.
  kFtrace,                     // ftrace_events
  kTrackEvent,                 // track_event and track/thread/process
                               // descriptors
  kProcessStats,               // process_stats, process_tree
  kSysStats,                   // sys_stats
  kBattery,                    // battery
  kPowerRails,                 // power_rails
  kEnergyEstimationBreakdown,  // android_energy_estimation_breakdown
  kEntityStateResidency,       // entity_state_residency
  kAndroidCpuPerUid,           // cpu_per_uid_data
  kAndroidKernelWakelocks,     // kernel_wakelock_data
  kAppWakelocks,               // FrameworksBaseTracePacket app_wakelock_bundle
  kNetworkTrace,         // ConnectivityTracePacket network_packet(_bundle)
  kGpuEvent,             // gpu_counter_event, gpu_render_stage_event, gpu_log,
                         // gpu_mem_total_event
  kFrameTimeline,        // FrameworksNativeTracePacket frame_timeline_event
  kStatsd,               // statsd_atom
  kSystemInfoAndProbes,  // every other proto packet
  kNonProtoImporter,     // ETW embedded in proto traces, incl. its
                         // end-of-trace FileIoTracker hook (other non-proto
                         // importers are not wired)
  kCount,
};

// Per claim: 1, 2, 3... each time the claim is taken; 0 = single trace / none
// yet.
using ClaimEpoch = uint32_t;

}  // namespace perfetto::trace_processor

#endif  // SRC_TRACE_PROCESSOR_IMPORTERS_COMMON_PACKET_SOURCE_H_
