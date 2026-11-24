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

#ifndef SRC_PROFILING_UNWIND_UNWIND_TYPES_H_
#define SRC_PROFILING_UNWIND_UNWIND_TYPES_H_

#include <cstdint>
#include <memory>
#include <string>

namespace perfetto {
namespace profiling {

enum class SymbolStatus : uint8_t {
  kNotAttempted = 0,
  kResolved = 1,
  kFailure = 2,
};

// Represents the additional ELF information associated with a PC.
// Corresponds to Mapping in
// protos/perfetto/trace/profiling/profile_common.proto
// TODO(b/590844145): Once mappings are cached per process (or exposed via
// backend-owned views), replace these virtual accessors with a plain struct.
class UnwoundMapping {
 public:
  virtual ~UnwoundMapping();

  // `map_name`, `map_start`, `map_end`, `map_offset`: populated directly from
  // the /proc/<pid>/maps entry covering the frame's PC.
  // Example `/proc/<pid>/maps` line:
  //    [map_start]-[map_end]  [perm] [offset] [dev] [inode]  [map_name]
  //   7f7c18042000-7f7c1806a000 r--p 00000000 fd:01 37890545 <binary_file>
  //   7f7c1806a000-7f7c181d3000 r-xp 00028000 fd:01 37890545 <binary_file>
  //
  // Returns by value because libunwindstack's MapInfo::GetFullName()
  // synthesizes a temporary string (e.g. "file.apk!libfoo.so") for ELFs
  // embedded inside an APK.
  virtual std::string map_name() const = 0;
  virtual uint64_t map_start() const { return 0; }
  virtual uint64_t map_end() const { return 0; }
  virtual uint64_t map_offset() const { return 0; }

  // For split ELFs mapped across an initial
  // read-only (r--p) mapping (containing the ELF header) followed by an
  // executable (r-xp) mapping, the file offset of the initial mapping (0 if the
  // mapping starts at the beginning of the ELF).
  virtual uint64_t map_start_offset() const { return 0; }

  // populated by parsing the underlying ELF binary
  // (p_vaddr - p_offset) of the executable PT_LOAD segment.
  // Needed to convert `rel_pc` to the ELF symbol table's virtual address.
  virtual uint64_t map_load_bias() const { return 0; }

  // raw .note.gnu.build-id bytes;
  // 0 / empty if the mapping is not a readable ELF or lacks a build ID).
  virtual std::string build_id() const { return ""; }
};

struct FrameData {
  uint64_t pc = 0;
  uint64_t rel_pc = 0;

  // Symbol resolution
  // TODO(b/590844145): Avoid per-frame std::string copies (e.g. share or view
  // backend-owned symbol strings).
  std::string function_name;
  SymbolStatus symbol_status = SymbolStatus::kNotAttempted;

  std::shared_ptr<const UnwoundMapping> map_info;
};

enum class UnwindErrorCode : uint8_t {
  kNone = 0,
  kMemoryInvalid,
  kInvalidUnwindInfo,
  kUnsupported,
  kInvalidMap,
  kMaxFramesExceeded,
  kRepeatedFrame,
  kInvalidElf,
  kThreadDoesNotExist,
  kThreadTimeout,
  kSystemCall,
  kBadArch,
  kMapParseError,
  kInvalidParam,
  kPtraceCall,
  kUnknownError,
};

const char* StringifyUnwindError(UnwindErrorCode error);

struct UnwindResult {
  UnwindErrorCode error_code = UnwindErrorCode::kNone;
  // Set when maps appear stale (e.g. ERROR_INVALID_MAP or
  // unwindstack::WARNING_DEX_PC_NOT_IN_MAP). Callers can reparse maps and
  // retry unwinding when set.
  bool maps_stale = false;
};

}  // namespace profiling
}  // namespace perfetto
#endif  // SRC_PROFILING_UNWIND_UNWIND_TYPES_H_
