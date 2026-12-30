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

#include "src/profiling/unwind/libunwindstack/libunwindstack_unwind_state.h"

#include <fcntl.h>

#include "perfetto/base/build_config.h"
#include "perfetto/ext/base/file_utils.h"
#include "perfetto/ext/base/scoped_file.h"
#include "test/gtest_and_gmock.h"

namespace perfetto {
namespace profiling {
namespace {

TEST(LibunwindstackUnwindStateTest, StackOverlayMemoryOverlay) {
  base::ScopedFile proc_mem(base::OpenFile("/proc/self/mem", O_RDONLY));
  ASSERT_TRUE(proc_mem);
  uint8_t fake_stack[1] = {120};
  std::shared_ptr<FDMemory> mem(
      std::make_shared<FDMemory>(std::move(proc_mem)));
  StackOverlayMemory memory(mem, 0u, fake_stack, 1);
  uint8_t buf[1] = {};
  ASSERT_EQ(memory.Read(0u, buf, 1), 1u);
  ASSERT_EQ(buf[0], 120);
}

TEST(LibunwindstackUnwindStateTest, StackOverlayMemoryNonOverlay) {
  uint8_t value = 52;

  base::ScopedFile proc_mem(base::OpenFile("/proc/self/mem", O_RDONLY));
  ASSERT_TRUE(proc_mem);
  uint8_t fake_stack[1] = {120};
  std::shared_ptr<FDMemory> mem(
      std::make_shared<FDMemory>(std::move(proc_mem)));
  StackOverlayMemory memory(mem, 0u, fake_stack, 1);
  uint8_t buf[1] = {1};
  ASSERT_EQ(memory.Read(reinterpret_cast<uint64_t>(&value), buf, 1), 1u);
  ASSERT_EQ(buf[0], value);
}

TEST(LibunwindstackUnwindStateTest, FDMapsParse) {
#if defined(ADDRESS_SANITIZER)
  PERFETTO_LOG("Skipping /proc/self/maps as ASAN distorts what is where");
  GTEST_SKIP();
#else
  base::ScopedFile proc_maps(base::OpenFile("/proc/self/maps", O_RDONLY));
  ASSERT_TRUE(proc_maps);
  FDMaps maps(std::move(proc_maps));
  ASSERT_TRUE(maps.Parse());
  unwindstack::MapInfo* map_info =
      maps.Find(reinterpret_cast<uint64_t>(&proc_maps)).get();
  ASSERT_NE(map_info, nullptr);
  ASSERT_EQ(map_info->name(), "[stack]");
#endif
}

#if PERFETTO_BUILDFLAG(PERFETTO_ARCH_CPU_X86_64)
// Real target function in the test binary for testing ELF symbol resolution:
// - Forward declaration satisfies -Wmissing-prototypes.
// - extern "C" keeps the ELF symbol name unmangled.
// - noinline + visibility("default") prevent stripping/inlining and export the
//   symbol into .dynsym.
// - nop instructions ensure the body is >2 bytes so |target_pc - pc_adjustment|
//   still lands inside this function.
extern "C" int DummyTargetFunctionForUnwindTest(int x);
extern "C" __attribute__((noinline, visibility("default"))) int
DummyTargetFunctionForUnwindTest(int x) {
  asm volatile("nop\n\tnop\n\tnop\n\tnop" : "+r"(x));
  return x + 1;
}

TEST(LibunwindstackUnwindStateTest, BuildFrameFromPc) {
  base::ScopedFile maps_fd(base::OpenFile("/proc/self/maps", O_RDONLY));
  base::ScopedFile mem_fd(base::OpenFile("/proc/self/mem", O_RDONLY));
  ASSERT_TRUE(maps_fd);
  ASSERT_TRUE(mem_fd);

  auto state =
      ProcessUnwindState::Create(std::move(maps_fd), std::move(mem_fd));
  ASSERT_NE(state, nullptr);

  uint64_t target_pc =
      reinterpret_cast<uint64_t>(&DummyTargetFunctionForUnwindTest) + 2;
  FrameData frame = state->BuildFrameFromPc(target_pc, CurrentCpuArch(),
                                            /*resolve_names=*/true);
  EXPECT_EQ(frame.function_name, "DummyTargetFunctionForUnwindTest");
  EXPECT_EQ(frame.symbol_status, SymbolStatus::kResolved);
  ASSERT_NE(frame.map_info, nullptr);
  EXPECT_FALSE(frame.map_info->map_name.empty());

  // Repeated lookups in the same maps generation reuse the cached mapping.
  FrameData frame2 = state->BuildFrameFromPc(target_pc + 1, CurrentCpuArch(),
                                             /*resolve_names=*/true);
  EXPECT_EQ(frame.map_info.get(), frame2.map_info.get());

  // ReparseMaps invalidates the cache while keeping previously returned
  // UnwoundMapping instances alive and safe to read.
  std::string orig_map_name = frame.map_info->map_name;
  state->ReparseMaps();
  FrameData frame3 = state->BuildFrameFromPc(target_pc, CurrentCpuArch(),
                                             /*resolve_names=*/true);
  ASSERT_NE(frame3.map_info, nullptr);
  EXPECT_NE(frame.map_info.get(), frame3.map_info.get());
  EXPECT_EQ(frame.map_info->map_name, orig_map_name);
  EXPECT_EQ(frame3.map_info->map_name, orig_map_name);

  // ResetMaps clears both maps and cache while prior handles stay valid.
  state->ResetMaps();
  FrameData frame4 = state->BuildFrameFromPc(target_pc, CurrentCpuArch(),
                                             /*resolve_names=*/true);
  EXPECT_EQ(frame4.map_info, nullptr);
  EXPECT_EQ(frame3.map_info->map_name, orig_map_name);
}

TEST(LibunwindstackUnwindStateTest, BuildFrameFromPcWithoutAdjustment) {
  base::ScopedFile maps_fd(base::OpenFile("/proc/self/maps", O_RDONLY));
  base::ScopedFile mem_fd(base::OpenFile("/proc/self/mem", O_RDONLY));
  ASSERT_TRUE(maps_fd);
  ASSERT_TRUE(mem_fd);

  auto state =
      ProcessUnwindState::Create(std::move(maps_fd), std::move(mem_fd));
  ASSERT_NE(state, nullptr);

  // The first byte of a function: adjusting this pc moves it out of the
  // function.
  uint64_t function_start =
      reinterpret_cast<uint64_t>(&DummyTargetFunctionForUnwindTest);
  FrameData frame =
      state->BuildFrameFromPc(function_start, CurrentCpuArch(),
                              /*resolve_names=*/true, /*adjust_pc=*/false);
  EXPECT_EQ(frame.pc, function_start);
  EXPECT_EQ(frame.function_name, "DummyTargetFunctionForUnwindTest");
  EXPECT_EQ(frame.symbol_status, SymbolStatus::kResolved);
  ASSERT_NE(frame.map_info, nullptr);

  FrameData adjusted =
      state->BuildFrameFromPc(function_start, CurrentCpuArch(),
                              /*resolve_names=*/true, /*adjust_pc=*/true);
  EXPECT_EQ(adjusted.pc, function_start - 1);
  EXPECT_EQ(adjusted.rel_pc, frame.rel_pc - 1);
  EXPECT_NE(adjusted.function_name, "DummyTargetFunctionForUnwindTest");

  // An address that is guaranteed not to be mapped (below mmap_min_addr).
  constexpr uint64_t kUnmappedPc = 0x1000;
  FrameData unmapped =
      state->BuildFrameFromPc(kUnmappedPc, CurrentCpuArch(),
                              /*resolve_names=*/true, /*adjust_pc=*/false);
  EXPECT_EQ(unmapped.map_info, nullptr);
  EXPECT_EQ(unmapped.pc, kUnmappedPc);
  EXPECT_EQ(unmapped.rel_pc, kUnmappedPc);
}

TEST(LibunwindstackUnwindStateTest, UnwindReusesOutFrames) {
  base::ScopedFile maps_fd(base::OpenFile("/proc/self/maps", O_RDONLY));
  base::ScopedFile mem_fd(base::OpenFile("/proc/self/mem", O_RDONLY));
  ASSERT_TRUE(maps_fd);
  ASSERT_TRUE(mem_fd);

  auto state =
      ProcessUnwindState::Create(std::move(maps_fd), std::move(mem_fd));
  ASSERT_NE(state, nullptr);

  uint8_t dummy_stack[16] = {};
  CpuRegisters regs{};
  regs.arch = CpuArch::X86_64;
  regs[X86_64_REG_RIP] =
      reinterpret_cast<uint64_t>(&DummyTargetFunctionForUnwindTest) + 2;
  regs[X86_64_REG_RSP] = reinterpret_cast<uint64_t>(dummy_stack);

  UnwindInputSample sample{};
  sample.regs = &regs;
  sample.stack_base = regs[X86_64_REG_RSP];
  sample.stack_data = dummy_stack;
  sample.stack_size = sizeof(dummy_stack);

  // Pre-populate out_frames with stale entries to verify shrinking and slot
  // reset when resolve_names=false.
  std::vector<FrameData> out_frames(3);
  for (FrameData& f : out_frames) {
    f.function_name = "stale";
    f.symbol_status = SymbolStatus::kResolved;
  }

  UnwindOptions options{};
  options.max_frames = 1;
  options.resolve_names = false;
  state->Unwind(sample, options, &out_frames);
  ASSERT_EQ(out_frames.size(), 1u);
  EXPECT_TRUE(out_frames[0].function_name.empty());
  EXPECT_EQ(out_frames[0].symbol_status, SymbolStatus::kNotAttempted);
  ASSERT_NE(out_frames[0].map_info, nullptr);

  options.resolve_names = true;
  state->Unwind(sample, options, &out_frames);
  ASSERT_EQ(out_frames.size(), 1u);
  EXPECT_EQ(out_frames[0].function_name, "DummyTargetFunctionForUnwindTest");
  EXPECT_EQ(out_frames[0].symbol_status, SymbolStatus::kResolved);
}
#endif  // PERFETTO_BUILDFLAG(PERFETTO_ARCH_CPU_X86_64)

}  // namespace
}  // namespace profiling
}  // namespace perfetto
