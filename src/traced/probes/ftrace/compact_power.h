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

#ifndef SRC_TRACED_PROBES_FTRACE_COMPACT_POWER_H_
#define SRC_TRACED_PROBES_FTRACE_COMPACT_POWER_H_

#include <stdint.h>

#include <vector>

#include "perfetto/protozero/packed_repeated_fields.h"
#include "protos/perfetto/trace/ftrace/ftrace_event_bundle.pbzero.h"
#include "src/traced/probes/ftrace/event_info_constants.h"
#include "src/traced/probes/ftrace/ftrace_config_utils.h"

namespace perfetto {

// The subset of a power/cpu_idle or power/cpu_frequency event format used when
// encoding into the compact format. Both fields are validated to be uint32.
struct CompactPowerSimpleEventFormat {
  uint32_t event_id = 0;
  uint16_t size = 0;

  uint16_t state_offset = 0;
  uint16_t cpu_id_offset = 0;
};

// Pre-parsed format of power/cpu_idle and power/cpu_frequency events. Each
// event is validated independently so compact encoding can still apply to one
// event even if the other is absent on the current kernel (e.g. VMs without
// cpufreq).
struct CompactPowerEventFormat {
  const bool idle_valid = false;
  const bool freq_valid = false;

  const CompactPowerSimpleEventFormat cpu_idle{};
  const CompactPowerSimpleEventFormat cpu_frequency{};
};

CompactPowerEventFormat ValidateFormatForCompactPower(
    const std::vector<Event>& events);

CompactPowerEventFormat InvalidCompactPowerEventFormatForTesting();

// Compact encoding configuration used at ftrace reading & parsing time.
struct CompactPowerConfig {
  CompactPowerConfig(bool _compact_idle, bool _compact_freq)
      : compact_idle(_compact_idle), compact_freq(_compact_freq) {}

  bool enabled() const { return compact_idle || compact_freq; }

  const bool compact_idle = false;
  const bool compact_freq = false;
};

CompactPowerConfig CreateCompactPowerConfig(
    const FtraceConfig& request,
    bool idle_requested,
    bool freq_requested,
    const CompactPowerEventFormat& compact_format);

CompactPowerConfig EnabledCompactPowerConfigForTesting();
CompactPowerConfig DisabledCompactPowerConfigForTesting();

// Collects fields of power/cpu_idle events for compact bundle encoding.
class CompactPowerIdleBuffer {
 public:
  size_t size() const { return timestamp_.size(); }

  void Append(uint64_t timestamp, uint32_t state) {
    timestamp_.Append(timestamp - last_timestamp_);
    last_timestamp_ = timestamp;
    // Wrapping +1 maps 0xffffffff (idle exit / active) to 0 (1-byte varint),
    // C0 to 1, C1 to 2, etc.
    state_.Append(static_cast<uint32_t>(state + 1u));
  }

  void Write(
      protos::pbzero::FtraceEventBundle::CompactPower* compact_out) const;
  void Reset();

 private:
  uint64_t last_timestamp_ = 0;

  protozero::PackedVarInt timestamp_;
  protozero::PackedVarInt state_;
};

// Collects fields of power/cpu_frequency events for compact bundle encoding.
class CompactPowerFreqBuffer {
 public:
  size_t size() const { return timestamp_.size(); }

  void Append(uint64_t timestamp, uint32_t state, uint32_t cpu_id) {
    timestamp_.Append(timestamp - last_timestamp_);
    last_timestamp_ = timestamp;
    state_.Append(state);
    cpu_id_.Append(cpu_id);
  }

  void Write(
      protos::pbzero::FtraceEventBundle::CompactPower* compact_out) const;
  void Reset();

 private:
  uint64_t last_timestamp_ = 0;

  protozero::PackedVarInt timestamp_;
  protozero::PackedVarInt state_;
  protozero::PackedVarInt cpu_id_;
};

// Per-bundle buffer for compactly encoded CPU power ftrace events.
class CompactPowerBuffer {
 public:
  CompactPowerIdleBuffer& cpu_idle() { return cpu_idle_; }
  CompactPowerFreqBuffer& cpu_frequency() { return cpu_frequency_; }

  void WriteAndReset(protos::pbzero::FtraceEventBundle* bundle);
  void Reset();

 private:
  CompactPowerIdleBuffer cpu_idle_;
  CompactPowerFreqBuffer cpu_frequency_;
};

}  // namespace perfetto

#endif  // SRC_TRACED_PROBES_FTRACE_COMPACT_POWER_H_
