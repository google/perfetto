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

#include "src/profiling/perf/unwinding.h"

#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <memory>
#include <optional>

#include "perfetto/base/time.h"
#include "perfetto/ext/base/file_utils.h"
#include "perfetto/ext/base/temp_file.h"
#include "src/profiling/unwind/cpu_registers.h"
#include "src/profiling/unwind/unwind_state.h"
#include "test/gtest_and_gmock.h"

namespace perfetto {
namespace profiling {

struct UnwinderForTesting {
  static std::optional<ResolvedAddress> ResolveSampledAddress(
      uint64_t addr,
      CpuArch arch,
      ProcessUnwindState* unwind_state,
      base::TimeMillis* last_maps_reparse_time,
      bool already_reparsed,
      bool resolve_elf) {
    return Unwinder::ResolveSampledAddress(addr, arch, unwind_state,
                                           last_maps_reparse_time,
                                           already_reparsed, resolve_elf);
  }
};

namespace {

constexpr char kInitialMaps[] =
    "0011223344550000-0011223344560000 r--p 00000000 fe:05 101 /data/low.bin\n"
    "7000100000-7000110000 r--p 00002000 fe:05 102 /data/app/base.vdex\n";

struct FakeProcFiles {
  base::TempFile maps;
  base::TempFile mem;

  static FakeProcFiles Create(const char* initial_maps) {
    auto maps_or = base::TempFile::Create();
    auto mem_or = base::TempFile::Create();
    PERFETTO_CHECK(maps_or.ok() && mem_or.ok());
    FakeProcFiles files{std::move(*maps_or), std::move(*mem_or)};
    size_t len = strlen(initial_maps);
    PERFETTO_CHECK(base::WriteAll(files.maps.fd(), initial_maps, len) ==
                   static_cast<ssize_t>(len));
    return files;
  }

  std::unique_ptr<ProcessUnwindState> CreateState() const {
    return ProcessUnwindState::Create(base::OpenFile(maps.path(), O_RDONLY),
                                      base::OpenFile(mem.path(), O_RDONLY));
  }

  void AppendMap(const char* line) const {
    size_t len = strlen(line);
    ASSERT_GE(lseek(maps.fd(), 0, SEEK_END), 0);
    ASSERT_EQ(base::WriteAll(maps.fd(), line, len), static_cast<ssize_t>(len));
  }
};

TEST(ResolveSampledAddressTest, TbiAndKernelFiltering) {
  FakeProcFiles files = FakeProcFiles::Create(kInitialMaps);
  std::unique_ptr<ProcessUnwindState> state = files.CreateState();
  ASSERT_NE(state, nullptr);
  base::TimeMillis last_reparse{0};

  auto resolve = [&](uint64_t addr, CpuArch arch,
                     ProcessUnwindState* s = nullptr) {
    return UnwinderForTesting::ResolveSampledAddress(
        addr, arch, s ? s : state.get(), &last_reparse,
        /*already_reparsed=*/false, /*resolve_elf=*/false);
  };

  // Null state, zero addr, and TBI-tagged null exit before reparse cooldown.
  EXPECT_FALSE(UnwinderForTesting::ResolveSampledAddress(
      0x7000101000ULL, CpuArch::ARM64, nullptr, &last_reparse, false, false));
  EXPECT_FALSE(resolve(0, CpuArch::ARM64));
  EXPECT_FALSE(resolve(0xb4ULL << 56, CpuArch::ARM64));
  EXPECT_EQ(last_reparse.count(), 0);

  // Arm64 TBI tag is stripped and the cached UnwoundMapping pointer is reused.
  auto out1 = resolve((0xb4ULL << 56) | 0x7000101000ULL, CpuArch::ARM64);
  ASSERT_TRUE(out1.has_value());
  EXPECT_EQ(out1->mapping->map_name, "/data/app/base.vdex");
  EXPECT_EQ(out1->mapping->map_offset, 0x2000u);
  EXPECT_EQ(out1->mapping_offset, 0x1000u);
  EXPECT_EQ(out1->mapping->build_id, "");
  auto out2 = resolve(0x7000102000ULL, CpuArch::ARM64);
  ASSERT_TRUE(out2.has_value());
  EXPECT_EQ(out1->mapping.get(), out2->mapping.get());

  // Arm64 (bit 55), x86_64 LA57 (bit 63), and 32-bit compat kernel VAs are
  // skipped without arming cooldown.
  EXPECT_FALSE(resolve(0xffffffc012345000ULL, CpuArch::ARM64));
  EXPECT_FALSE(resolve(0xff11223344556677ULL, CpuArch::X86_64));
  EXPECT_FALSE(resolve(0xffffffc012345000ULL, CpuArch::ARM));
  EXPECT_FALSE(resolve(0xffffffc012345000ULL, CpuArch::X86));
  EXPECT_EQ(last_reparse.count(), 0);
}

TEST(ResolveSampledAddressTest, ReparseCooldownAndExitPreservation) {
  FakeProcFiles files = FakeProcFiles::Create(kInitialMaps);
  std::unique_ptr<ProcessUnwindState> state = files.CreateState();
  ASSERT_NE(state, nullptr);
  base::TimeMillis last_reparse{0};

  auto resolve = [&](uint64_t addr, bool already_reparsed = false) {
    return UnwinderForTesting::ResolveSampledAddress(
        addr, CpuArch::ARM64, state.get(), &last_reparse, already_reparsed,
        /*resolve_elf=*/false);
  };

  // already_reparsed arms cooldown on miss so newly mapped VMAs wait.
  EXPECT_FALSE(resolve(0x7000201000ULL, /*already_reparsed=*/true));
  EXPECT_GT(last_reparse.count(), 0);
  files.AppendMap(
      "7000200000-7000210000 r--p 00004000 fe:05 103 /data/app/base.odex\n");
  EXPECT_FALSE(resolve(0x7000202000ULL));

  // Clearing cooldown discovers the new VMA without re-arming cooldown on hit.
  last_reparse = base::TimeMillis{0};
  auto odex = resolve(0x7000202000ULL);
  ASSERT_TRUE(odex.has_value());
  EXPECT_EQ(odex->mapping->map_name, "/data/app/base.odex");
  EXPECT_EQ(odex->mapping_offset, 0x2000u);
  EXPECT_EQ(last_reparse.count(), 0);

  // Truncated /proc/<pid>/maps (exited process) preserves prior cached maps.
  ASSERT_EQ(ftruncate(files.maps.fd(), 0), 0);
  EXPECT_FALSE(resolve(0x7000999000ULL));
  EXPECT_GT(last_reparse.count(), 0);
  auto preserved = resolve(0x7000101000ULL);
  ASSERT_TRUE(preserved.has_value());
  EXPECT_EQ(preserved->mapping->map_name, "/data/app/base.vdex");
}

TEST(ResolveSampledAddressTest, ResolveElfOnExecMapping) {
  FakeProcFiles files = FakeProcFiles::Create(
      "7000300000-7000310000 r-xp 00001000 fe:05 104 /data/app/libapp.so\n");
  std::unique_ptr<ProcessUnwindState> state = files.CreateState();
  ASSERT_NE(state, nullptr);
  base::TimeMillis last_reparse{0};

  auto raw = UnwinderForTesting::ResolveSampledAddress(
      0x7000301000ULL, CpuArch::ARM64, state.get(), &last_reparse,
      /*already_reparsed=*/false, /*resolve_elf=*/false);
  ASSERT_TRUE(raw.has_value());
  EXPECT_EQ(raw->mapping->map_name, "/data/app/libapp.so");
  EXPECT_EQ(raw->mapping->map_start_offset, 0u);
  EXPECT_EQ(raw->mapping->map_load_bias, 0u);
  EXPECT_TRUE(raw->mapping->build_id.empty());
  EXPECT_EQ(raw->mapping_offset, 0x1000u);

  // Subsequent resolve_elf=true upgrades the cached raw entry in place.
  auto elf = UnwinderForTesting::ResolveSampledAddress(
      0x7000301000ULL, CpuArch::ARM64, state.get(), &last_reparse,
      /*already_reparsed=*/false, /*resolve_elf=*/true);
  ASSERT_TRUE(elf.has_value());
  EXPECT_EQ(elf->mapping->map_name, "/data/app/libapp.so");
  EXPECT_EQ(elf->mapping->map_start_offset, 0x1000u);
  EXPECT_EQ(elf->mapping_offset, 0x1000u);
  EXPECT_NE(raw->mapping.get(), elf->mapping.get());
}

}  // namespace
}  // namespace profiling
}  // namespace perfetto
