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

#include <fcntl.h>
#include <string.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "perfetto/ext/base/file_utils.h"
#include "perfetto/ext/base/scoped_file.h"
#include "src/profiling/unwind/cpu_registers.h"
#include "src/profiling/unwind/get_asm_regs.h"
#include "src/profiling/unwind/unwind_engine.h"
#include "src/profiling/unwind/unwind_types.h"
#include "test/gtest_and_gmock.h"

namespace perfetto {
namespace profiling {
namespace {

__attribute__((noinline)) uint64_t GetCurrentPcForTest() {
  return reinterpret_cast<uint64_t>(__builtin_return_address(0));
}

struct CapturedStackSample {
  CpuRegisters regs;
  std::vector<uint8_t> stack;
};

__attribute__((noinline, no_sanitize("address", "hwaddress", "memory"))) void
CopyStackBytesForTest(uint8_t* dst, const uint8_t* src, size_t n) {
  for (size_t i = 0; i < n; ++i) {
    dst[i] = src[i];
  }
}

__attribute__((noinline)) void CaptureUnwindSampleLeaf(
    CapturedStackSample* out,
    const uint8_t* outer_frame_addr) {
  alignas(8) uintptr_t reg_data[CpuRegisters::kMaxRegs] = {};
  GetAsmRegs(reg_data);
  out->regs = CpuRegisters(CurrentCpuArch());
  for (size_t i = 0; i < CpuRegisters::kMaxRegs; ++i) {
    out->regs[i] = reg_data[i];
  }

  const auto* sp_ptr =
      reinterpret_cast<const uint8_t*>(__builtin_frame_address(0));
  out->regs.set_sp(reinterpret_cast<uint64_t>(sp_ptr));

  const size_t copy_bytes =
      outer_frame_addr > sp_ptr
          ? static_cast<size_t>(outer_frame_addr - sp_ptr) + 256
          : 4096;
  out->stack.resize(copy_bytes);
  CopyStackBytesForTest(out->stack.data(), sp_ptr, copy_bytes);
}

__attribute__((noinline)) void CaptureUnwindSampleCaller(
    CapturedStackSample* out) {
  const auto* outer_frame_addr =
      reinterpret_cast<const uint8_t*>(__builtin_frame_address(0));
  CaptureUnwindSampleLeaf(out, outer_frame_addr);
  asm volatile("" : : "r"(out) : "memory");
}

std::unique_ptr<ProcessUnwindState> CreateSelfState() {
  base::ScopedFile proc_maps(base::OpenFile("/proc/self/maps", O_RDONLY));
  base::ScopedFile proc_mem(base::OpenFile("/proc/self/mem", O_RDONLY));
  if (!proc_maps || !proc_mem)
    return nullptr;
  return ProcessUnwindState::Create(std::move(proc_maps), std::move(proc_mem));
}

TEST(LibunwindEngineTest, BuildFrameFromPc) {
  auto state = CreateSelfState();
  ASSERT_NE(state, nullptr);
  uint64_t pc = GetCurrentPcForTest();

  // With resolve_names = true.
  FrameData frame = state->BuildFrameFromPc(pc, CurrentCpuArch(), true);
  EXPECT_EQ(frame.pc, pc - 1);
  ASSERT_NE(frame.map_info, nullptr);
  EXPECT_FALSE(frame.map_info->map_name.empty());
  EXPECT_EQ(frame.symbol_status, SymbolStatus::kResolved);
  ASSERT_NE(frame.function_name, nullptr);
  EXPECT_FALSE(frame.function_name->empty());

  // With resolve_names = false.
  FrameData frame_no_sym = state->BuildFrameFromPc(pc, CurrentCpuArch(), false);
  EXPECT_EQ(frame_no_sym.pc, pc - 1);
  ASSERT_NE(frame_no_sym.map_info, nullptr);
  EXPECT_EQ(frame_no_sym.symbol_status, SymbolStatus::kNotAttempted);
  EXPECT_EQ(frame_no_sym.function_name, nullptr);

  // Unmapped PC returns a fallback frame with map_info == nullptr.
  FrameData unmapped = state->BuildFrameFromPc(0u, CurrentCpuArch(), true);
  EXPECT_EQ(unmapped.pc, 0u);
  EXPECT_EQ(unmapped.rel_pc, 0u);
  EXPECT_EQ(unmapped.map_info, nullptr);
}

TEST(LibunwindEngineTest, UnwindMultiFrameAndOptions) {
  auto state = CreateSelfState();
  ASSERT_NE(state, nullptr);

  CapturedStackSample captured;
  CaptureUnwindSampleCaller(&captured);

  UnwindInputSample sample;
  sample.regs = &captured.regs;
  sample.stack_base = captured.regs.sp();
  sample.stack_data = captured.stack.data();
  sample.stack_size = captured.stack.size();

  UnwindOptions options;
  options.max_frames = 64;
  options.resolve_names = true;

  std::vector<FrameData> frames;
  UnwindResult res = state->Unwind(sample, options, &frames);
  EXPECT_EQ(res.error_code, UnwindErrorCode::kNone);
  ASSERT_GE(frames.size(), 2u);
  ASSERT_NE(frames[0].map_info, nullptr);
  ASSERT_NE(frames[1].map_info, nullptr);
  EXPECT_GE(frames[0].pc, frames[0].map_info->map_start);
  EXPECT_LT(frames[0].pc, frames[0].map_info->map_end);
  EXPECT_GE(frames[1].pc, frames[1].map_info->map_start);
  EXPECT_LT(frames[1].pc, frames[1].map_info->map_end);
  EXPECT_NE(frames[0].pc, frames[1].pc);
  ASSERT_NE(frames[0].function_name, nullptr);
  ASSERT_NE(frames[1].function_name, nullptr);
  EXPECT_THAT(*frames[0].function_name,
              ::testing::HasSubstr("CaptureUnwindSampleLeaf"));
  EXPECT_THAT(*frames[1].function_name,
              ::testing::HasSubstr("CaptureUnwindSampleCaller"));

  // Verify max_frames limit sets kMaxFramesExceeded.
  options.max_frames = 2;
  std::vector<FrameData> capped_frames;
  UnwindResult capped_res = state->Unwind(sample, options, &capped_frames);
  EXPECT_EQ(capped_frames.size(), 2u);
  EXPECT_EQ(capped_res.error_code, UnwindErrorCode::kMaxFramesExceeded);

  // Verify skip_initial_maps skips initial frames matching the map basename.
  options.max_frames = 64;
  std::vector<std::string> skip_maps = {
      base::Basename(frames[0].map_info->map_name)};
  options.skip_initial_maps = &skip_maps;
  std::vector<FrameData> skipped_frames;
  UnwindResult skipped_res = state->Unwind(sample, options, &skipped_frames);
  EXPECT_EQ(skipped_res.error_code, UnwindErrorCode::kNone);
  EXPECT_LT(skipped_frames.size(), frames.size());
  options.skip_initial_maps = nullptr;

  // Verify ResetMaps() drops the maps (unwinding fails with kInvalidMap) and
  // that frames handed out earlier remain valid, then ReparseMaps() restores
  // unwinding.
  state->ResetMaps();
  EXPECT_FALSE(frames[0].map_info->map_name.empty());
  std::vector<FrameData> reset_frames;
  UnwindResult reset_res = state->Unwind(sample, options, &reset_frames);
  EXPECT_EQ(reset_res.error_code, UnwindErrorCode::kInvalidMap);

  state->ReparseMaps();
  std::vector<FrameData> reparsed_frames;
  UnwindResult reparsed_res = state->Unwind(sample, options, &reparsed_frames);
  EXPECT_EQ(reparsed_res.error_code, UnwindErrorCode::kNone);
  ASSERT_GE(reparsed_frames.size(), 2u);
  EXPECT_EQ(reparsed_frames[0].pc, frames[0].pc);
  EXPECT_EQ(reparsed_frames[1].pc, frames[1].pc);
  ASSERT_NE(reparsed_frames[0].function_name, nullptr);
  EXPECT_THAT(*reparsed_frames[0].function_name,
              ::testing::HasSubstr("CaptureUnwindSampleLeaf"));
}

TEST(LibunwindEngineTest, UnwindInvalidPcReturnsInvalidMap) {
  auto state = CreateSelfState();
  ASSERT_NE(state, nullptr);

  CpuRegisters bad_regs(CurrentCpuArch());
  bad_regs.set_pc(0x100u);  // Unmapped address.
  bad_regs.set_sp(0x100u);

  uint8_t dummy_stack[64] = {};
  UnwindInputSample sample;
  sample.regs = &bad_regs;
  sample.stack_base = 0x100u;
  sample.stack_data = dummy_stack;
  sample.stack_size = sizeof(dummy_stack);

  UnwindOptions options;
  options.max_frames = 16;

  std::vector<FrameData> frames;
  UnwindResult res = state->Unwind(sample, options, &frames);
  EXPECT_EQ(res.error_code, UnwindErrorCode::kInvalidMap);
  ASSERT_EQ(frames.size(), 1u);
  EXPECT_EQ(frames[0].pc, 0x100u);
  EXPECT_EQ(frames[0].map_info, nullptr);
}

TEST(LibunwindEngineTest, UnwindWrongArchReturnsBadArch) {
  auto state = CreateSelfState();
  ASSERT_NE(state, nullptr);

  CpuRegisters regs(CpuArch::ARM64);
  UnwindInputSample sample;
  sample.regs = &regs;

  std::vector<FrameData> frames;
  UnwindResult res = state->Unwind(sample, {}, &frames);
  EXPECT_EQ(res.error_code, UnwindErrorCode::kBadArch);
  EXPECT_TRUE(frames.empty());
}

}  // namespace
}  // namespace profiling
}  // namespace perfetto
