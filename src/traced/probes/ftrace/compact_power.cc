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

#include "src/traced/probes/ftrace/compact_power.h"

#include <optional>

#include "protos/perfetto/config/ftrace/ftrace_config.gen.h"
#include "protos/perfetto/trace/ftrace/ftrace_event.pbzero.h"
#include "protos/perfetto/trace/ftrace/power.pbzero.h"
#include "src/traced/probes/ftrace/event_info_constants.h"
#include "src/traced/probes/ftrace/ftrace_config_utils.h"

namespace perfetto {

namespace {

std::optional<CompactPowerSimpleEventFormat> ValidatePowerEventFormat(
    const Event& event,
    uint32_t state_field_id,
    uint32_t cpu_id_field_id) {
  CompactPowerSimpleEventFormat format;
  format.event_id = event.ftrace_event_id;
  format.size = event.size;

  bool state_valid = false;
  bool cpu_id_valid = false;
  for (const auto& field : event.fields) {
    if (field.proto_field_id == state_field_id) {
      format.state_offset = field.ftrace_offset;
      state_valid = (field.ftrace_type == kFtraceUint32);
    } else if (field.proto_field_id == cpu_id_field_id) {
      format.cpu_id_offset = field.ftrace_offset;
      cpu_id_valid = (field.ftrace_type == kFtraceUint32);
    }
  }

  if (!state_valid || !cpu_id_valid) {
    return std::nullopt;
  }
  return std::make_optional(format);
}

}  // namespace

CompactPowerEventFormat ValidateFormatForCompactPower(
    const std::vector<Event>& events) {
  using protos::pbzero::CpuFrequencyFtraceEvent;
  using protos::pbzero::CpuIdleFtraceEvent;
  using protos::pbzero::FtraceEvent;

  std::optional<CompactPowerSimpleEventFormat> idle_format;
  std::optional<CompactPowerSimpleEventFormat> freq_format;
  for (const Event& event : events) {
    if (event.proto_field_id == FtraceEvent::kCpuIdleFieldNumber) {
      idle_format =
          ValidatePowerEventFormat(event, CpuIdleFtraceEvent::kStateFieldNumber,
                                   CpuIdleFtraceEvent::kCpuIdFieldNumber);
    }
    if (event.proto_field_id == FtraceEvent::kCpuFrequencyFieldNumber) {
      freq_format = ValidatePowerEventFormat(
          event, CpuFrequencyFtraceEvent::kStateFieldNumber,
          CpuFrequencyFtraceEvent::kCpuIdFieldNumber);
    }
  }

  return CompactPowerEventFormat{
      /*idle_valid=*/idle_format.has_value(),
      /*freq_valid=*/freq_format.has_value(),
      idle_format.value_or(CompactPowerSimpleEventFormat{}),
      freq_format.value_or(CompactPowerSimpleEventFormat{}),
  };
}

CompactPowerEventFormat InvalidCompactPowerEventFormatForTesting() {
  return CompactPowerEventFormat{
      /*idle_valid=*/false,
      /*freq_valid=*/false,
      CompactPowerSimpleEventFormat{},
      CompactPowerSimpleEventFormat{},
  };
}

CompactPowerConfig CreateCompactPowerConfig(
    const FtraceConfig& request,
    bool idle_requested,
    bool freq_requested,
    const CompactPowerEventFormat& compact_format) {
  // Opt-in: disabled unless explicitly requested via compact_power.enabled.
  if (!request.has_compact_power() || !request.compact_power().enabled()) {
    return CompactPowerConfig{/*compact_idle=*/false, /*compact_freq=*/false};
  }
  return CompactPowerConfig{
      /*compact_idle=*/idle_requested && compact_format.idle_valid,
      /*compact_freq=*/freq_requested && compact_format.freq_valid};
}

CompactPowerConfig EnabledCompactPowerConfigForTesting() {
  return CompactPowerConfig{/*compact_idle=*/true, /*compact_freq=*/true};
}

CompactPowerConfig DisabledCompactPowerConfigForTesting() {
  return CompactPowerConfig{/*compact_idle=*/false, /*compact_freq=*/false};
}

void CompactPowerIdleBuffer::Write(
    protos::pbzero::FtraceEventBundle::CompactPower* compact_out) const {
  compact_out->set_idle_timestamp(timestamp_);
  compact_out->set_idle_state(state_);
}

void CompactPowerIdleBuffer::Reset() {
  last_timestamp_ = 0;
  timestamp_.Reset();
  state_.Reset();
}

void CompactPowerFreqBuffer::Write(
    protos::pbzero::FtraceEventBundle::CompactPower* compact_out) const {
  compact_out->set_freq_timestamp(timestamp_);
  compact_out->set_freq_state(state_);
  compact_out->set_freq_cpu_id(cpu_id_);
}

void CompactPowerFreqBuffer::Reset() {
  last_timestamp_ = 0;
  timestamp_.Reset();
  state_.Reset();
  cpu_id_.Reset();
}

void CompactPowerBuffer::WriteAndReset(
    protos::pbzero::FtraceEventBundle* bundle) {
  if (cpu_idle_.size() > 0 || cpu_frequency_.size() > 0) {
    auto* compact_out = bundle->set_compact_power();
    if (cpu_idle_.size() > 0) {
      cpu_idle_.Write(compact_out);
    }
    if (cpu_frequency_.size() > 0) {
      cpu_frequency_.Write(compact_out);
    }
  }
  Reset();
}

void CompactPowerBuffer::Reset() {
  cpu_idle_.Reset();
  cpu_frequency_.Reset();
}

}  // namespace perfetto
