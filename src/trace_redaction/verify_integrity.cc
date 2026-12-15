/*
 * Copyright (C) 2024 The Android Open Source Projectf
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

#include "src/trace_redaction/verify_integrity.h"

#include <initializer_list>
#include <string_view>
#include <utility>

#include "perfetto/base/compiler.h"
#include "perfetto/ext/base/status_macros.h"

#include "protos/perfetto/common/trace_stats.pbzero.h"
#include "protos/perfetto/config/data_source_config.pbzero.h"
#include "protos/perfetto/config/ftrace/ftrace_config.pbzero.h"
#include "protos/perfetto/config/trace_config.pbzero.h"
#include "protos/perfetto/trace/ftrace/ftrace_event.pbzero.h"
#include "protos/perfetto/trace/ftrace/ftrace_event_bundle.pbzero.h"
#include "protos/perfetto/trace/trace_packet.pbzero.h"

namespace perfetto::trace_redaction {

namespace {

Context::IntegrityState* State(Context* context) {
  if (!context->integrity.has_value()) {
    context->integrity.emplace();
  }
  return &context->integrity.value();
}

// Splits an ftrace_events entry into ("group", "name"); group is empty for
// group-less entries.
std::pair<std::string_view, std::string_view> SplitFtraceEvent(
    std::string_view entry) {
  if (size_t slash = entry.find('/'); slash != std::string_view::npos) {
    return {entry.substr(0, slash), entry.substr(slash + 1)};
  }
  return {std::string_view(), entry};
}

// True if the glob entry ("group/name" with '*') may match an event of one of
// `groups`.
bool GlobMayMatchGroup(std::string_view entry_group,
                       std::string_view entry_name,
                       std::initializer_list<std::string_view> groups) {
  if (entry_name.find('*') == std::string_view::npos) {
    return false;
  }
  if (entry_group.empty() || entry_group.find('*') != std::string_view::npos) {
    return true;
  }
  for (auto group : groups) {
    if (entry_group == group) {
      return true;
    }
  }
  return false;
}

bool HasAtraceCategory(const protos::pbzero::FtraceConfig::Decoder& c,
                       std::string_view category) {
  for (auto it = c.atrace_categories(); it; ++it) {
    if ((*it).ToStdStringView() == category) {
      return true;
    }
  }
  for (auto it = c.atrace_categories_prefer_sdk(); it; ++it) {
    if ((*it).ToStdStringView() == category) {
      return true;
    }
  }
  return false;
}

// True if a linux.ftrace config may enable task_newtask, task_rename or
// sched_process_free: explicit or group-less names, globs that may match the
// task or sched groups (e.g. "sched/*", "task/*", "*/*") or the "sched" atrace
// category (which maps to task_newtask / task_rename).
bool FtraceConfigMayEnableLifecycleEvents(protozero::ConstBytes bytes) {
  protos::pbzero::FtraceConfig::Decoder config(bytes);
  for (auto it = config.ftrace_events(); it; ++it) {
    auto [group, name] = SplitFtraceEvent((*it).ToStdStringView());
    if ((name == "task_newtask" || name == "task_rename") &&
        (group.empty() || group == "task")) {
      return true;
    }
    if (name == "sched_process_free" && (group.empty() || group == "sched")) {
      return true;
    }
    if (GlobMayMatchGroup(group, name, {"task", "sched"})) {
      return true;
    }
  }
  return HasAtraceCategory(config, "sched");
}

// True if `ds_config` may produce process/thread timeline identity data
// (process_stats, packages_list, unnamed source, or ftrace with lifecycle
// events). Buffers targeted by these sources are never lenient on data loss.
bool IsTimelineDataSource(
    const protos::pbzero::DataSourceConfig::Decoder& ds_config) {
  auto name = ds_config.name().ToStdStringView();
  if (name == "linux.process_stats" || name == "android.packages_list" ||
      name.empty()) {
    return true;
  }
  if (name == "linux.ftrace") {
    // Without an ftrace_config the content is unknown: assume it may.
    return !ds_config.has_ftrace_config() ||
           FtraceConfigMayEnableLifecycleEvents(ds_config.ftrace_config());
  }
  return false;
}

}  // namespace

base::Status VerifyIntegrity::Begin(Context* context) const {
  context->integrity.emplace();
  return base::OkStatus();
}

base::Status VerifyIntegrity::Collect(
    const protos::pbzero::TracePacket::Decoder& packet,
    Context* context) const {
  if (PERFETTO_UNLIKELY(packet.has_compressed_packets() ||
                        packet.has_zstd_compressed_packets())) {
    return base::ErrStatus(
        "VerifyIntegrity: compressed packets found; decompress the trace "
        "first.");
  }

  // App-uid and uid-less packets are filtered or dropped during Transform
  // (FilterUntrustedAppPackets, PruneMissingUidPackets, app_packet_mask); skip
  // system payload checks here so an app cannot fail the whole trace.
  if (GetWriterType(packet) != WriterType::kSystem) {
    return base::OkStatus();
  }

  // The buffer layout (per-buffer leniency, see IsLenientBuffer()) is only
  // read from system-written trace_configs (traced).
  if (packet.has_trace_config()) {
    OnTraceConfig(packet.trace_config(), context);
  }

  if (packet.has_ftrace_events()) {
    RETURN_IF_ERROR(OnFtraceEvents(packet.ftrace_events()));
  }

  // If there is a process tree, there should be a timestamp on the packet. This
  // is the only way to know when the process tree was collected.
  if (PERFETTO_UNLIKELY(packet.has_process_tree() && !packet.has_timestamp())) {
    return base::ErrStatus(
        "VerifyIntegrity: missing fields (TracePacket::kProcessTree + "
        "TracePacket::kTimestamp).");
  }

  // If there are a process stats, there should be a timestamp on the packet.
  // This is the only way to know when the stats were collected.
  if (PERFETTO_UNLIKELY(packet.has_process_stats() &&
                        !packet.has_timestamp())) {
    return base::ErrStatus(
        "VerifyIntegrity: missing fields (TracePacket::kProcessStats + "
        "TracePacket::kTimestamp).");
  }

  if (packet.has_trace_stats()) {
    RETURN_IF_ERROR(OnTraceStats(packet.trace_stats(), context));
  }

  return base::OkStatus();
}

base::Status VerifyIntegrity::OnFtraceEvents(
    const protozero::ConstBytes bytes) const {
  protos::pbzero::FtraceEventBundle::Decoder events(bytes);

  // Any ftrace lost events should cause the trace to be dropped:
  // protos/perfetto/trace/ftrace/ftrace_event_bundle.proto
  if (PERFETTO_UNLIKELY(events.has_lost_events())) {
    return base::ErrStatus(
        "VerifyIntegrity: detected FtraceEventBundle error.");
  }

  // The other clocks in ftrace are only used on very old kernel versions. No
  // device with V should have such an old version. As a failsafe though,
  // check that the ftrace_clock field is unset to ensure no invalid
  // timestamps get by.
  if (PERFETTO_UNLIKELY(events.has_ftrace_clock())) {
    return base::ErrStatus(
        "VerifyIntegrity: unexpected field (FtraceEventBundle::kFtraceClock).");
  }

  // Every ftrace event bundle should have a CPU field. This is necessary for
  // switch/waking redaction to work.
  const auto& cpu =
      events.at<protos::pbzero::FtraceEventBundle::kCpuFieldNumber>();
  if (PERFETTO_UNLIKELY(!cpu.valid() ||
                        cpu.type() !=
                            protozero::proto_utils::ProtoWireType::kVarInt ||
                        cpu.as_uint32() >= SystemInfo::kMaxCpus)) {
    return base::ErrStatus(
        "VerifyIntegrity: missing or out-of-range field "
        "(FtraceEventBundle::kCpu).");
  }

  // Any ftrace errors should cause the trace to be dropped:
  // protos/perfetto/trace/ftrace/ftrace_event_bundle.proto
  if (PERFETTO_UNLIKELY(events.has_error())) {
    return base::ErrStatus("VerifyIntegrity: detected FtraceEvent errors.");
  }

  for (auto it = events.event(); it; ++it) {
    RETURN_IF_ERROR(OnFtraceEvent(*it));
  }

  return base::OkStatus();
}

base::Status VerifyIntegrity::OnFtraceEvent(
    const protozero::ConstBytes bytes) const {
  protos::pbzero::FtraceEvent::Decoder event(bytes);

  if (PERFETTO_UNLIKELY(!event.has_timestamp())) {
    return base::ErrStatus(
        "VerifyIntegrity: missing field (FtraceEvent::kTimestamp).");
  }

  if (PERFETTO_UNLIKELY(!event.has_pid())) {
    return base::ErrStatus(
        "VerifyIntegrity: missing field (FtraceEvent::kPid).");
  }

  return base::OkStatus();
}

base::Status VerifyIntegrity::OnTraceStats(const protozero::ConstBytes bytes,
                                           Context* context) const {
  protos::pbzero::TraceStats::Decoder trace_stats(bytes);

  if (PERFETTO_UNLIKELY(trace_stats.has_flushes_failed() &&
                        trace_stats.flushes_failed())) {
    return base::ErrStatus("VerifyIntegrity: detected TraceStats flush fails.");
  }

  if (PERFETTO_UNLIKELY(trace_stats.has_final_flush_outcome() &&
                        trace_stats.final_flush_outcome() ==
                            protos::pbzero::TraceStats::FINAL_FLUSH_FAILED)) {
    return base::ErrStatus(
        "VerifyIntegrity: TraceStats final_flush_outcome is "
        "FINAL_FLUSH_FAILED.");
  }

  // BufferStats position == buffer index in the trace config.
  uint32_t buffer = 0;
  for (auto it = trace_stats.buffer_stats(); it; ++it, ++buffer) {
    RETURN_IF_ERROR(OnBufferStats(*it, buffer, context));
  }

  return base::OkStatus();
}

base::Status VerifyIntegrity::OnBufferStats(const protozero::ConstBytes bytes,
                                            uint32_t buffer,
                                            Context* context) const {
  protos::pbzero::TraceStats::BufferStats::Decoder stats(bytes);

  if (PERFETTO_UNLIKELY(stats.has_abi_violations() && stats.abi_violations())) {
    return base::ErrStatus(
        "VerifyIntegrity: detected BufferStats abi violations.");
  }

  // Perfetto-level loss is evaluated in End(), once the trace_config (and
  // with it the buffer layout) is known.
  auto* state = State(context);
  if (PERFETTO_UNLIKELY(stats.has_patches_failed() && stats.patches_failed())) {
    state->buffers_with_patch_failures.insert(buffer);
  }
  if (PERFETTO_UNLIKELY(stats.has_trace_writer_packet_loss() &&
                        stats.trace_writer_packet_loss())) {
    state->buffers_with_packet_loss.insert(buffer);
  }

  return base::OkStatus();
}

void VerifyIntegrity::OnTraceConfig(const protozero::ConstBytes bytes,
                                    Context* context) const {
  auto& state = *State(context);
  state.trace_config_count++;

  protos::pbzero::TraceConfig::Decoder config(bytes);
  for (auto it = config.data_sources(); it; ++it) {
    protos::pbzero::TraceConfig::DataSource::Decoder data_source(*it);
    if (!data_source.has_config()) {
      // Unknown target buffer: the buffers cannot be classified.
      state.unknown_data_source = true;
      continue;
    }
    protos::pbzero::DataSourceConfig::Decoder ds_config(data_source.config());
    if (IsTimelineDataSource(ds_config)) {
      state.timeline_buffers.insert(ds_config.target_buffer());
    }
  }
}

bool VerifyIntegrity::IsLenientBuffer(const Context::IntegrityState& state,
                                      uint32_t buffer) {
  // Fail closed: buffers can only be classified from exactly one trace_config
  // whose data source entries all have a config.
  if (state.trace_config_count != 1 || state.unknown_data_source) {
    return false;
  }
  return state.timeline_buffers.count(buffer) == 0;
}

base::Status VerifyIntegrity::End(Context* context) const {
  const auto& state = *State(context);

  for (uint32_t buffer : state.buffers_with_patch_failures) {
    if (PERFETTO_UNLIKELY(!IsLenientBuffer(state, buffer))) {
      return base::ErrStatus(
          "VerifyIntegrity: detected BufferStats patch fails.");
    }
  }

  for (uint32_t buffer : state.buffers_with_packet_loss) {
    if (PERFETTO_UNLIKELY(!IsLenientBuffer(state, buffer))) {
      return base::ErrStatus(
          "VerifyIntegrity: detected BufferStats writer packet loss.");
    }
  }

  return base::OkStatus();
}

}  // namespace perfetto::trace_redaction
