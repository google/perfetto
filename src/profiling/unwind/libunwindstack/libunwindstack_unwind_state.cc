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

#include "src/profiling/unwind/libunwindstack/libunwindstack_unwind_state.h"

#include <sys/mman.h>
#include <unistd.h>

#include <cinttypes>

#include <procinfo/process_map.h>
#include <unwindstack/MachineArm.h>
#include <unwindstack/MachineArm64.h>
#include <unwindstack/MachineRiscv64.h>
#include <unwindstack/MachineX86.h>
#include <unwindstack/MachineX86_64.h>
#include <unwindstack/Maps.h>
#include <unwindstack/Regs.h>
#include <unwindstack/RegsArm.h>
#include <unwindstack/RegsArm64.h>
#include <unwindstack/RegsRiscv64.h>
#include <unwindstack/RegsX86.h>
#include <unwindstack/RegsX86_64.h>
#include <unwindstack/Unwinder.h>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/file_utils.h"

namespace perfetto {
namespace profiling {

static_assert(static_cast<uint8_t>(CpuArch::UNKNOWN) ==
                      static_cast<uint8_t>(unwindstack::ARCH_UNKNOWN) &&
                  static_cast<uint8_t>(CpuArch::ARM) ==
                      static_cast<uint8_t>(unwindstack::ARCH_ARM) &&
                  static_cast<uint8_t>(CpuArch::ARM64) ==
                      static_cast<uint8_t>(unwindstack::ARCH_ARM64) &&
                  static_cast<uint8_t>(CpuArch::X86) ==
                      static_cast<uint8_t>(unwindstack::ARCH_X86) &&
                  static_cast<uint8_t>(CpuArch::X86_64) ==
                      static_cast<uint8_t>(unwindstack::ARCH_X86_64) &&
                  static_cast<uint8_t>(CpuArch::RISCV64) ==
                      static_cast<uint8_t>(unwindstack::ARCH_RISCV64),
              "CpuArch and unwindstack::ArchEnum must match");

// This guarantees that kMaxRegisterDataSize in wire protocol stays the same.
static_assert(static_cast<uint16_t>(ARM_REG_MAX) ==
                      static_cast<uint16_t>(unwindstack::ARM_REG_LAST) &&
                  static_cast<uint16_t>(ARM64_REG_MAX) ==
                      static_cast<uint16_t>(unwindstack::ARM64_REG_LAST) &&
                  static_cast<uint16_t>(X86_REG_MAX) ==
                      static_cast<uint16_t>(unwindstack::X86_REG_LAST) &&
                  static_cast<uint16_t>(X86_64_REG_MAX) ==
                      static_cast<uint16_t>(unwindstack::X86_64_REG_LAST) &&
                  static_cast<uint16_t>(RISCV64_REG_MAX_WITH_PSEUDO) ==
                      static_cast<uint16_t>(unwindstack::RISCV64_REG_COUNT),
              "Register counts must match libunwindstack");

// unwindstack::Regs registers are 32-bit (4 bytes) or 64-bit (8 bytes)
// depending on the target architecture, while CpuRegisters::regs uniformly
// stores 64-bit values. For 64-bit architectures, raw memcpy can be used
// directly; for 32-bit architectures, registers must be downcast to uint32_t
// in a loop.
std::unique_ptr<unwindstack::Regs> ToLibUnwindstackRegs(
    const CpuRegisters& cpu_regs) {
  switch (cpu_regs.arch) {
    case CpuArch::ARM64: {
      auto regs = std::make_unique<unwindstack::RegsArm64>();
      memcpy(regs->RawData(), cpu_regs.regs, sizeof(uint64_t) * ARM64_REG_MAX);
      return regs;
    }
    case CpuArch::ARM: {
      auto regs = std::make_unique<unwindstack::RegsArm>();
      for (size_t i = 0; i < ARM_REG_MAX; ++i) {
        (*regs)[i] = static_cast<uint32_t>(cpu_regs[i]);
      }
      return regs;
    }
    case CpuArch::X86_64: {
      auto regs = std::make_unique<unwindstack::RegsX86_64>();
      memcpy(regs->RawData(), cpu_regs.regs, sizeof(uint64_t) * X86_64_REG_MAX);
      return regs;
    }
    case CpuArch::X86: {
      auto regs = std::make_unique<unwindstack::RegsX86>();
      for (size_t i = 0; i < X86_REG_MAX; ++i) {
        (*regs)[i] = static_cast<uint32_t>(cpu_regs[i]);
      }
      return regs;
    }
    case CpuArch::RISCV64: {
      auto regs = std::make_unique<unwindstack::RegsRiscv64>();
      memcpy(regs->RawData(), cpu_regs.regs,
             sizeof(uint64_t) * RISCV64_REG_MAX_WITH_PSEUDO);
      // vlenb (needed for DWARF CFA of functions using RISC-V vector
      // extensions) is expected to be already filled by the collector.
      return regs;
    }
    case CpuArch::UNKNOWN:
      return nullptr;
  }
  return nullptr;
}

StackOverlayMemory::StackOverlayMemory(std::shared_ptr<unwindstack::Memory> mem,
                                       uint64_t sp,
                                       const uint8_t* stack,
                                       size_t size)
    : mem_(std::move(mem)), sp_(sp), stack_end_(sp + size), stack_(stack) {}

size_t StackOverlayMemory::Read(uint64_t addr, void* dst, size_t size) {
  if (addr >= sp_ && addr + size <= stack_end_ && addr + size > sp_) {
    size_t offset = static_cast<size_t>(addr - sp_);
    memcpy(dst, stack_ + offset, size);
    return size;
  }

  return mem_->Read(addr, dst, size);
}

FDMemory::FDMemory(base::ScopedFile mem_fd) : mem_fd_(std::move(mem_fd)) {}

size_t FDMemory::Read(uint64_t addr, void* dst, size_t size) {
  ssize_t rd = pread64(*mem_fd_, dst, size, static_cast<off64_t>(addr));
  if (PERFETTO_UNLIKELY(rd == -1)) {
    PERFETTO_PLOG("Failed remote pread of %zu bytes at address %" PRIx64, size,
                  addr);
    return 0;
  }
  return static_cast<size_t>(rd);
}

FDMaps::FDMaps(base::ScopedFile fd) : fd_(std::move(fd)) {}

bool FDMaps::Parse() {
  return ParseInto(&maps_);
}

bool FDMaps::Reparse() {
  std::vector<std::shared_ptr<unwindstack::MapInfo>> new_maps;
  if (!ParseInto(&new_maps) || new_maps.empty())
    return false;
  maps_.swap(new_maps);
  return true;
}

bool FDMaps::ParseInto(
    std::vector<std::shared_ptr<unwindstack::MapInfo>>* out) {
  // If the process has already exited, lseek or ReadFileDescriptor will
  // return false.
  if (lseek(*fd_, 0, SEEK_SET) == -1)
    return false;

  std::string content;
  if (!base::ReadFileDescriptor(*fd_, &content))
    return false;

  unwindstack::SharedString name("");
  std::shared_ptr<unwindstack::MapInfo> prev_map;
  return android::procinfo::ReadMapFileContent(
      content.data(), [&](const android::procinfo::MapInfo& mapinfo) {
        // Mark a device map in /dev/ and not in /dev/ashmem/ specially.
        auto flags = mapinfo.flags;
        if (strncmp(mapinfo.name.c_str(), "/dev/", 5) == 0 &&
            strncmp(mapinfo.name.c_str() + 5, "ashmem/", 7) != 0) {
          flags |= unwindstack::MAPS_FLAGS_DEVICE_MAP;
        }
        // Share the string if it matches for consecutive maps.
        if (name != mapinfo.name) {
          name = unwindstack::SharedString(mapinfo.name);
        }
        out->emplace_back(unwindstack::MapInfo::Create(
            prev_map, mapinfo.start, mapinfo.end, mapinfo.pgoff, flags, name));
        prev_map = out->back();
      });
}

void FDMaps::Reset() {
  maps_.clear();
}

UnwindingMetadata::UnwindingMetadata(base::ScopedFile maps_fd,
                                     base::ScopedFile mem_fd)
    : fd_maps(std::move(maps_fd)),
      fd_mem(std::make_shared<FDMemory>(std::move(mem_fd))) {
  if (!fd_maps.Parse())
    PERFETTO_DLOG("Failed initial maps parse");
}

void UnwindingMetadata::ReparseMaps() {
  fd_maps.Reset();
  fd_maps.Parse();
#if PERFETTO_BUILDFLAG(PERFETTO_ANDROID_BUILD)
  jit_debug.reset();
  dex_files.reset();
#endif
}

#if PERFETTO_BUILDFLAG(PERFETTO_ANDROID_BUILD)
unwindstack::JitDebug* UnwindingMetadata::GetJitDebug(
    unwindstack::ArchEnum arch) {
  if (jit_debug.get() == nullptr) {
    std::vector<std::string> search_libs{"libart.so", "libartd.so"};
    jit_debug = unwindstack::CreateJitDebug(arch, fd_mem, search_libs);
  }
  return jit_debug.get();
}

unwindstack::DexFiles* UnwindingMetadata::GetDexFiles(
    unwindstack::ArchEnum arch) {
  if (dex_files.get() == nullptr) {
    std::vector<std::string> search_libs{"libart.so", "libartd.so"};
    dex_files = unwindstack::CreateDexFiles(arch, fd_mem, search_libs);
  }
  return dex_files.get();
}
#endif

// Implemention of the unwinding interface

LibunwindstackProcessState::LibunwindstackProcessState(base::ScopedFile maps_fd,
                                                       base::ScopedFile mem_fd)
    : metadata_(std::move(maps_fd), std::move(mem_fd)) {}

LibunwindstackProcessState::~LibunwindstackProcessState() = default;

void LibunwindstackProcessState::ReparseMaps() {
  mapping_cache_.Clear();
  metadata_.ReparseMaps();
}

bool LibunwindstackProcessState::ReparseMapsOnly() {
  if (!metadata_.fd_maps.Reparse())
    return false;
  mapping_cache_.Clear();
  return true;
}

void LibunwindstackProcessState::ResetMaps() {
  // Reassign instead of Clear() to release backing bucket arrays, since
  // ResetMaps() is used by periodic memory reclamation.
  mapping_cache_ = MappingCache();
  metadata_.fd_maps.Reset();
}

std::unique_ptr<ProcessUnwindState> ProcessUnwindState::Create(
    base::ScopedFile maps_fd,
    base::ScopedFile mem_fd) {
  return std::make_unique<LibunwindstackProcessState>(std::move(maps_fd),
                                                      std::move(mem_fd));
}

namespace {

inline UnwindErrorCode FromLibunwindStackErrorCode(unwindstack::ErrorCode e) {
  switch (e) {
    case unwindstack::ERROR_NONE:
      return UnwindErrorCode::kNone;
    case unwindstack::ERROR_MEMORY_INVALID:
      return UnwindErrorCode::kMemoryInvalid;
    case unwindstack::ERROR_UNWIND_INFO:
      return UnwindErrorCode::kInvalidUnwindInfo;
    case unwindstack::ERROR_UNSUPPORTED:
      return UnwindErrorCode::kUnsupported;
    case unwindstack::ERROR_INVALID_MAP:
      return UnwindErrorCode::kInvalidMap;
    case unwindstack::ERROR_MAX_FRAMES_EXCEEDED:
      return UnwindErrorCode::kMaxFramesExceeded;
    case unwindstack::ERROR_REPEATED_FRAME:
      return UnwindErrorCode::kRepeatedFrame;
    case unwindstack::ERROR_INVALID_ELF:
      return UnwindErrorCode::kInvalidElf;
    case unwindstack::ERROR_SYSTEM_CALL:
      return UnwindErrorCode::kSystemCall;
    case unwindstack::ERROR_THREAD_DOES_NOT_EXIST:
      return UnwindErrorCode::kThreadDoesNotExist;
    case unwindstack::ERROR_THREAD_TIMEOUT:
      return UnwindErrorCode::kThreadTimeout;
    case unwindstack::ERROR_BAD_ARCH:
      return UnwindErrorCode::kBadArch;
    case unwindstack::ERROR_MAPS_PARSE:
      return UnwindErrorCode::kMapParseError;
    case unwindstack::ERROR_INVALID_PARAMETER:
      return UnwindErrorCode::kInvalidParam;
    case unwindstack::ERROR_PTRACE_CALL:
      return UnwindErrorCode::kPtraceCall;
  }
  return UnwindErrorCode::kUnknownError;
}

}  // namespace

const std::shared_ptr<const UnwoundMapping>&
LibunwindstackProcessState::WrapMapping(unwindstack::MapInfo* map_info,
                                        bool resolve_elf) {
  CachedMapping* found = mapping_cache_.Find(map_info);
  if (found != nullptr && (!resolve_elf || found->elf_resolved))
    return found->mapping;
  auto wrapped = std::make_shared<UnwoundMapping>();
  wrapped->map_start = map_info->start();
  wrapped->map_end = map_info->end();
  wrapped->map_offset = map_info->offset();
  if (resolve_elf) {
    wrapped->map_name = map_info->GetFullName();
    wrapped->map_start_offset = map_info->elf_start_offset();
    wrapped->map_load_bias = map_info->GetLoadBias();
    if (!map_info->name().empty() &&
        !(map_info->flags() & unwindstack::MAPS_FLAGS_DEVICE_MAP)) {
      wrapped->build_id =
          std::string(static_cast<std::string_view>(map_info->GetBuildID()));
    }
  } else {
    wrapped->map_name =
        std::string(static_cast<std::string_view>(map_info->name()));
  }
  if (found != nullptr) {
    *found = CachedMapping{std::move(wrapped), resolve_elf};
    return found->mapping;
  }
  return mapping_cache_
      .Insert(map_info, CachedMapping{std::move(wrapped), resolve_elf})
      .first->mapping;
}

std::shared_ptr<const UnwoundMapping> LibunwindstackProcessState::FindMapping(
    uint64_t addr,
    CpuArch arch,
    bool resolve_elf) {
  std::shared_ptr<unwindstack::MapInfo> map_info = metadata_.fd_maps.Find(addr);
  if (map_info == nullptr)
    return nullptr;
  bool load_elf = resolve_elf && (map_info->flags() & PROT_EXEC);
  if (load_elf) {
    map_info->GetElf(metadata_.fd_mem, ToLibUnwindstackArch(arch));
  }
  return WrapMapping(map_info.get(), load_elf);
}

FrameData LibunwindstackProcessState::BuildFrameFromPc(uint64_t pc,
                                                       CpuArch arch,
                                                       bool resolve_names) {
  unwindstack::FrameData raw_frame =
      unwindstack::Unwinder::BuildFrameFromPcOnly(
          pc, ToLibUnwindstackArch(arch), &metadata_.fd_maps,
          /*jit_debug=*/nullptr, metadata_.fd_mem, resolve_names);

  FrameData frame{};
  frame.pc = raw_frame.pc;
  frame.rel_pc = raw_frame.rel_pc;
  if (!raw_frame.function_name.empty()) {
    frame.function_name = std::string(raw_frame.function_name);
    frame.symbol_status = SymbolStatus::kResolved;
  } else if (resolve_names && raw_frame.map_info != nullptr) {
    frame.symbol_status = SymbolStatus::kFailure;
  }
  if (raw_frame.map_info != nullptr) {
    frame.map_info = WrapMapping(raw_frame.map_info.get());
  }
  return frame;
}

UnwindResult LibunwindstackProcessState::Unwind(
    const UnwindInputSample& sample,
    const UnwindOptions& options,
    std::vector<FrameData>* out_frames) {
  PERFETTO_DCHECK(out_frames != nullptr);
  std::unique_ptr<unwindstack::Regs> regs(ToLibUnwindstackRegs(*sample.regs));
  if (regs == nullptr) {
    PERFETTO_DLOG("Unable to construct unwindstack::Regs");
    out_frames->clear();
    return {UnwindErrorCode::kInvalidParam, /*maps_stale=*/false};
  }
  std::shared_ptr<unwindstack::Memory> mems =
      std::make_shared<StackOverlayMemory>(metadata_.fd_mem, sample.stack_base,
                                           sample.stack_data,
                                           sample.stack_size);

  unwindstack::Unwinder unwinder(options.max_frames, &metadata_.fd_maps,
                                 regs.get(), mems);
  unwinder.SetResolveNames(options.resolve_names);
#if PERFETTO_BUILDFLAG(PERFETTO_ANDROID_BUILD)
  unwinder.SetJitDebug(metadata_.GetJitDebug(regs->Arch()));
  unwinder.SetDexFiles(metadata_.GetDexFiles(regs->Arch()));
#endif
  // Reuse the scratch vector so unwindstack retains its allocated capacity
  // across unwinds instead of growing geometrically on each sample.
  raw_frames_scratch_.swap(unwinder.frames());
  unwinder.Unwind(options.skip_initial_maps,
                  /*map_suffixes_to_ignore=*/nullptr);
  raw_frames_scratch_.swap(unwinder.frames());
  UnwindErrorCode error_code =
      FromLibunwindStackErrorCode(unwinder.LastErrorCode());
  bool maps_stale =
      ((error_code == UnwindErrorCode::kInvalidMap) ||
       (unwinder.warnings() & unwindstack::WARNING_DEX_PC_NOT_IN_MAP) != 0);

  const size_t num_frames = raw_frames_scratch_.size();
  out_frames->resize(num_frames);
  for (size_t i = 0; i < num_frames; ++i) {
    const unwindstack::FrameData& raw_frame = raw_frames_scratch_[i];
    FrameData& frame = (*out_frames)[i];
    frame.pc = raw_frame.pc;
    frame.rel_pc = raw_frame.rel_pc;
    if (!raw_frame.function_name.empty()) {
      // TODO(b/590844145): Avoid copying unwindstack::SharedString per frame.
      frame.function_name = std::string(raw_frame.function_name);
      frame.symbol_status = SymbolStatus::kResolved;
    } else {
      frame.function_name.clear();
      frame.symbol_status = options.resolve_names ? SymbolStatus::kFailure
                                                  : SymbolStatus::kNotAttempted;
    }
    if (raw_frame.map_info != nullptr) {
      const auto& mapping = WrapMapping(raw_frame.map_info.get());
      if (frame.map_info != mapping)
        frame.map_info = mapping;
    } else {
      frame.map_info.reset();
    }
  }
  // Drop MapInfo/SharedString refs while keeping buffer capacity.
  raw_frames_scratch_.clear();

  return {error_code, maps_stale};
}

}  // namespace profiling
}  // namespace perfetto
