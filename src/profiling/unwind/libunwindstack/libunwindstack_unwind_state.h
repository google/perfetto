/*
 * Copyright (C) 2018 The Android Open Source Project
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

#ifndef SRC_PROFILING_UNWIND_LIBUNWINDSTACK_LIBUNWINDSTACK_UNWIND_STATE_H_
#define SRC_PROFILING_UNWIND_LIBUNWINDSTACK_LIBUNWINDSTACK_UNWIND_STATE_H_

// defines PERFETTO_BUILDFLAG
#include "perfetto/base/build_config.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <unwindstack/Maps.h>
#include <unwindstack/Memory.h>
#include <unwindstack/Unwinder.h>
#if PERFETTO_BUILDFLAG(PERFETTO_ANDROID_BUILD)
#include <unwindstack/DexFiles.h>
#include <unwindstack/JitDebug.h>
#endif

#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/ext/base/scoped_file.h"
#include "src/profiling/unwind/cpu_registers.h"
#include "src/profiling/unwind/unwind_state.h"
#include "src/profiling/unwind/unwind_types.h"

namespace perfetto {
namespace profiling {

inline unwindstack::ArchEnum ToLibUnwindstackArch(CpuArch arch) {
  return static_cast<unwindstack::ArchEnum>(arch);
}

std::unique_ptr<unwindstack::Regs> ToLibUnwindstackRegs(
    const CpuRegisters& cpu_regs);

// Read /proc/[pid]/maps from an open file descriptor.
class FDMaps : public unwindstack::Maps {
 public:
  explicit FDMaps(base::ScopedFile fd);

  FDMaps(const FDMaps&) = delete;
  FDMaps& operator=(const FDMaps&) = delete;

  FDMaps(FDMaps&& m) : Maps(std::move(m)) { fd_ = std::move(m.fd_); }

  FDMaps& operator=(FDMaps&& m) {
    if (&m != this)
      fd_ = std::move(m.fd_);
    Maps::operator=(std::move(m));
    return *this;
  }

  virtual ~FDMaps() override = default;

  bool Parse() override;
  void Reset();

 private:
  base::ScopedFile fd_;
};

class FDMemory : public unwindstack::Memory {
 public:
  explicit FDMemory(base::ScopedFile mem_fd);
  size_t Read(uint64_t addr, void* dst, size_t size) override;

 private:
  base::ScopedFile mem_fd_;
};

// Overlays size bytes pointed to by stack for addresses in [sp, sp + size).
// Addresses outside of that range are read from mem_fd, which should be an fd
// that opened /proc/[pid]/mem.
class StackOverlayMemory : public unwindstack::Memory {
 public:
  StackOverlayMemory(std::shared_ptr<unwindstack::Memory> mem,
                     uint64_t sp,
                     const uint8_t* stack,
                     size_t size);
  size_t Read(uint64_t addr, void* dst, size_t size) override;

 private:
  std::shared_ptr<unwindstack::Memory> mem_;
  const uint64_t sp_;
  const uint64_t stack_end_;
  const uint8_t* const stack_;
};

struct UnwindingMetadata {
  UnwindingMetadata(base::ScopedFile maps_fd, base::ScopedFile mem_fd);

  // move-only
  UnwindingMetadata(const UnwindingMetadata&) = delete;
  UnwindingMetadata& operator=(const UnwindingMetadata&) = delete;

  UnwindingMetadata(UnwindingMetadata&&) = default;
  UnwindingMetadata& operator=(UnwindingMetadata&&) = default;

  void ReparseMaps();

#if PERFETTO_BUILDFLAG(PERFETTO_ANDROID_BUILD)
  unwindstack::JitDebug* GetJitDebug(unwindstack::ArchEnum arch);
  unwindstack::DexFiles* GetDexFiles(unwindstack::ArchEnum arch);
#endif

  FDMaps fd_maps;
  // The API of libunwindstack expects shared_ptr for Memory.
  std::shared_ptr<unwindstack::Memory> fd_mem;
#if PERFETTO_BUILDFLAG(PERFETTO_ANDROID_BUILD)
  std::unique_ptr<unwindstack::JitDebug> jit_debug;
  std::unique_ptr<unwindstack::DexFiles> dex_files;
#endif
};

class LibunwindstackProcessState : public ProcessUnwindState {
 public:
  LibunwindstackProcessState(base::ScopedFile maps_fd, base::ScopedFile mem_fd);
  ~LibunwindstackProcessState() override;

  FrameData BuildFrameFromPc(uint64_t pc,
                             CpuArch arch,
                             bool resolve_names) override;

  UnwindResult Unwind(const UnwindInputSample& sample,
                      const UnwindOptions& options,
                      std::vector<FrameData>* out_frames) override;

  void ReparseMaps() override;
  void ResetMaps() override;

 private:
  // Identifies a resolved function within the current parsed maps.
  // Keying by (MapInfo*, function entry = rel_pc - function_offset)
  // deduplicates different PCs within the same function without relying on
  // unwindstack::SharedString internals. Invalidated on ReparseMaps() /
  // ResetMaps() so raw MapInfo* keys never dangle.
  struct SymbolCacheKey {
    const unwindstack::MapInfo* map_info;
    uint64_t func_entry;

    bool operator==(const SymbolCacheKey& other) const {
      return map_info == other.map_info && func_entry == other.func_entry;
    }

    // Hook used by perfetto::base::MurmurHash<SymbolCacheKey> (default hasher).
    template <typename H>
    friend H PerfettoHashValue(H h, const SymbolCacheKey& k) {
      return H::Combine(std::move(h), reinterpret_cast<uintptr_t>(k.map_info),
                        k.func_entry);
    }
  };

  const std::shared_ptr<const UnwoundMapping>& WrapMapping(
      unwindstack::MapInfo* map_info);
  // Takes std::string_view (using unwindstack::SharedString's public implicit
  // conversion at call sites) to avoid coupling this helper to SharedString.
  std::shared_ptr<const std::string> InternSymbol(
      const unwindstack::MapInfo* map_info,
      uint64_t func_entry,
      std::string_view name);

  using MappingCache = base::FlatHashMap<const unwindstack::MapInfo*,
                                         std::shared_ptr<const UnwoundMapping>>;
  using SymbolCache =
      base::FlatHashMap<SymbolCacheKey, std::shared_ptr<const std::string>>;

  UnwindingMetadata metadata_;
  // Cache of plain UnwoundMapping structs keyed by raw MapInfo* for the
  // current parsed maps generation; cleared on ReparseMaps() and ResetMaps().
  MappingCache mapping_cache_;
  // Bounded cache of symbol names keyed by (MapInfo*, function entry offset);
  // cleared on ReparseMaps(), ResetMaps(), or when full.
  SymbolCache symbol_cache_;
  // Reusable scratch vector swapped into unwindstack::Unwinder to retain
  // buffer capacity across unwinds without holding refs between calls.
  std::vector<unwindstack::FrameData> raw_frames_scratch_;
};

}  // namespace profiling
}  // namespace perfetto

#endif  // SRC_PROFILING_UNWIND_LIBUNWINDSTACK_LIBUNWINDSTACK_UNWIND_STATE_H_
