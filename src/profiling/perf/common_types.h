/*
 * Copyright (C) 2020 The Android Open Source Project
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

#ifndef SRC_PROFILING_PERF_COMMON_TYPES_H_
#define SRC_PROFILING_PERF_COMMON_TYPES_H_

#include <linux/perf_event.h>
#include <stdint.h>
#include <sys/types.h>

#include <memory>
#include <optional>
#include <vector>

#include "src/profiling/unwind/cpu_registers.h"
#include "src/profiling/unwind/unwind_types.h"

namespace perfetto {
namespace profiling {

// Data present in all types of samples.
struct CommonSampleData {
  uint16_t cpu_mode = PERF_RECORD_MISC_CPUMODE_UNKNOWN;
  uint32_t cpu = 0;
  pid_t pid = 0;
  pid_t tid = 0;
  uint64_t timestamp = 0;
  uint64_t addr = 0;
  uint64_t timebase_count = 0;
  std::vector<uint64_t> follower_counts;
};

// Strips Arm64 TBI/MTE pointer tags and filters kernel virtual addresses and
// tagged null pointers. Returns std::nullopt if |addr| is not a valid
// userspace virtual address.
inline std::optional<uint64_t> UntagUserspaceAddress(uint64_t addr,
                                                     CpuArch arch) {
  if (addr == 0) {
    return std::nullopt;
  }
  if (arch == CpuArch::ARM64) {
    // On Arm64, kernel virtual addresses have bit 55 == 1, while userspace
    // addresses have bit 55 == 0 and may carry Top-Byte-Ignore (TBI) / MTE
    // tags in bits [63:56].
    if ((addr & (1ULL << 55)) != 0) {
      return std::nullopt;
    }
    addr &= (1ULL << 56) - 1;
  } else if (arch == CpuArch::ARM || arch == CpuArch::X86) {
    // On a 64-bit kernel profiling a 32-bit compat task, PERF_SAMPLE_ADDR on a
    // kernel access is still a 64-bit kernel VA above the 4 GiB user space.
    if (addr > UINT32_MAX) {
      return std::nullopt;
    }
  } else if ((addr >> 63) != 0) {
    // Reject 64-bit kernel virtual addresses (both 4-level 0xffff8000... and
    // x86_64 5-level LA57 0xff000000... have bit 63 == 1).
    return std::nullopt;
  }
  // Reject tagged null pointers (e.g. MTE/HWASAN (tag << 56) | 0).
  if (addr == 0) {
    return std::nullopt;
  }
  return addr;
}

// A parsed perf sample record (PERF_RECORD_SAMPLE from the kernel buffer).
// Self-contained, used as input to the callstack unwinding.
struct ParsedSample {
  // move-only
  ParsedSample() = default;
  ParsedSample(const ParsedSample&) = delete;
  ParsedSample& operator=(const ParsedSample&) = delete;
  ParsedSample(ParsedSample&&) noexcept = default;
  ParsedSample& operator=(ParsedSample&&) noexcept = default;

  CommonSampleData common;
  std::optional<CpuRegisters> regs;
  std::vector<char> stack;
  bool stack_maxed = false;
  std::vector<uint64_t> kernel_ips;
};

// Entry in an unwinding queue. Either a sample that requires unwinding, or a
// tombstoned entry (valid == false).
struct UnwindEntry {
  static UnwindEntry Invalid() { return UnwindEntry{}; }

  UnwindEntry() = default;  // for initial unwinding queue entries' state

  UnwindEntry(uint64_t _data_source_id, ParsedSample _sample)
      : valid(true),
        data_source_id(_data_source_id),
        sample(std::move(_sample)) {}

  bool valid = false;
  uint64_t data_source_id = 0;
  ParsedSample sample;
};

// Virtual memory mapping metadata and mapping-relative byte offset resolved on
// the unwinder thread for a sampled address (PERF_SAMPLE_ADDR).
struct ResolvedAddress {
  std::shared_ptr<const UnwoundMapping> mapping;
  uint64_t mapping_offset = 0;
};

// Fully processed sample that is ready for output.
struct CompletedSample {
  // move-only
  CompletedSample() = default;
  CompletedSample(const CompletedSample&) = delete;
  CompletedSample& operator=(const CompletedSample&) = delete;
  CompletedSample(CompletedSample&&) noexcept = default;
  CompletedSample& operator=(CompletedSample&&) noexcept = default;

  CommonSampleData common;
  std::vector<FrameData> frames;
  std::vector<std::string> build_ids;
  std::optional<ResolvedAddress> sampled_address;
  UnwindErrorCode unwind_error = UnwindErrorCode::kNone;
};

}  // namespace profiling
}  // namespace perfetto

#endif  // SRC_PROFILING_PERF_COMMON_TYPES_H_
