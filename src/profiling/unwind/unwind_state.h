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

#ifndef SRC_PROFILING_UNWIND_UNWIND_STATE_H_
#define SRC_PROFILING_UNWIND_UNWIND_STATE_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "perfetto/ext/base/scoped_file.h"
#include "src/profiling/unwind/cpu_registers.h"
#include "src/profiling/unwind/unwind_types.h"

namespace perfetto {
namespace profiling {

constexpr size_t kDefaultMaxFrames = 1000;

struct UnwindInputSample {
  const CpuRegisters* regs = nullptr;
  // Lowest virtual address of the captured |stack_data|. Usually
  // regs->sp(), or FP in heapprofd on ARM64 to skip its own local frame.
  uint64_t stack_base = 0;
  const uint8_t* stack_data = nullptr;
  size_t stack_size = 0;
};

struct UnwindOptions {
  size_t max_frames = kDefaultMaxFrames;
  // If true, will resolve function names online.
  // Can be set to false to do offline symbolization, which reduces
  // unwinding time.
  bool resolve_names = true;
  const std::vector<std::string>* skip_initial_maps = nullptr;
};

// Per-process unwinding state (parsed /proc/<pid>/maps, /proc/<pid>/mem fd,
// backend-specific caches). Owned by the client; opaque to callers and
// created by the active unwinder backend.
class ProcessUnwindState {
 public:
  static std::unique_ptr<ProcessUnwindState> Create(base::ScopedFile maps_fd,
                                                    base::ScopedFile mem_fd);

  // Constructs a single FrameData for a raw program counter |pc| without
  // performing stack unwinding.
  // - Looks up the containing memory mapping for |pc|.
  // - Computes the ELF-relative PC and return-address adjustment for |arch|.
  // - Optionally resolves the symbol name.
  // If |pc| does not fall within any known mapping, returns a FrameData with
  // an empty |map_info|.
  virtual FrameData BuildFrameFromPc(uint64_t pc,
                                     CpuArch arch,
                                     bool resolve_names) = 0;

  // Looks up the mapping containing |addr| without unwinding. Reads ELF
  // metadata (build ID, load bias) only when |resolve_elf| is true and the
  // mapping is executable.
  virtual std::shared_ptr<const UnwoundMapping>
  FindMapping(uint64_t addr, CpuArch arch, bool resolve_elf) = 0;

  // Backend-specific DWARF unwinding for the process. Populates |out_frames|
  // ordered leaf to root, clearing existing entries while retaining vector
  // capacity so callers can reuse buffers across samples.
  virtual UnwindResult Unwind(const UnwindInputSample& sample,
                              const UnwindOptions& options,
                              std::vector<FrameData>* out_frames) = 0;

  virtual ~ProcessUnwindState();

  virtual void ReparseMaps() = 0;
  // Reparses /proc/<pid>/maps without clearing JIT/DEX debug caches, keeping
  // existing maps if reparsing fails or returns empty.
  virtual bool ReparseMapsOnly() = 0;
  virtual void ResetMaps() = 0;
};

}  // namespace profiling
}  // namespace perfetto

#endif  // SRC_PROFILING_UNWIND_UNWIND_STATE_H_
