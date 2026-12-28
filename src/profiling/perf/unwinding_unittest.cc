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
#include <linux/perf_event.h>

#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "perfetto/ext/base/file_utils.h"
#include "perfetto/ext/base/scoped_file.h"
#include "src/profiling/perf/common_types.h"
#include "src/profiling/unwind/unwind_state.h"
#include "src/profiling/unwind/unwind_types.h"
#include "test/gtest_and_gmock.h"

namespace perfetto {
namespace profiling {
namespace {

constexpr uint64_t kKernelPc = 0xffffffff81000000;

// Real function in the test binary, so that its address is in a known mapping.
__attribute__((noinline)) int FunctionForTest(int x) {
  asm volatile("" : "+r"(x));
  return x + 3;
}

class PerfUnwindingTest : public ::testing::Test {
 protected:
  void SetUp() override {
    base::ScopedFile maps_fd(base::OpenFile("/proc/self/maps", O_RDONLY));
    base::ScopedFile mem_fd(base::OpenFile("/proc/self/mem", O_RDONLY));
    ASSERT_TRUE(maps_fd);
    ASSERT_TRUE(mem_fd);
    state_ = ProcessUnwindState::Create(std::move(maps_fd), std::move(mem_fd));
  }

  static std::vector<FrameData> UserFrames(std::vector<uint64_t> kernel_ips,
                                           ProcessUnwindState* state) {
    ParsedSample sample;
    sample.kernel_ips = std::move(kernel_ips);
    return Unwinder::SymbolizeKernelSuppliedUserFrames(sample, state);
  }

  const uint64_t function_start_ = reinterpret_cast<uint64_t>(&FunctionForTest);
  std::unique_ptr<ProcessUnwindState> state_;
};

TEST_F(PerfUnwindingTest, KernelSuppliedUserFramesOnlyAdjustReturnAddresses) {
  const uint64_t leaf_pc = function_start_;
  const uint64_t return_address = function_start_ + 4;

  std::vector<FrameData> frames =
      UserFrames({PERF_CONTEXT_KERNEL, kKernelPc, PERF_CONTEXT_USER, leaf_pc,
                  return_address, return_address},
                 state_.get());

  ASSERT_EQ(frames.size(), 3u);
  EXPECT_EQ(frames[0].pc, leaf_pc);
  EXPECT_LT(frames[1].pc, return_address);
  EXPECT_LT(frames[2].pc, return_address);

  // |rel_pc| must be adjusted by the same amount as |pc|.
  ASSERT_NE(frames[0].map_info, nullptr);
  ASSERT_EQ(frames[0].map_info, frames[1].map_info);
  EXPECT_EQ(frames[0].pc - frames[0].rel_pc, frames[1].pc - frames[1].rel_pc);
}

TEST_F(PerfUnwindingTest, KernelSuppliedUserFramesWithoutKernelFrames) {
  std::vector<FrameData> frames =
      UserFrames({PERF_CONTEXT_USER, function_start_}, state_.get());

  ASSERT_EQ(frames.size(), 1u);
  EXPECT_EQ(frames[0].pc, function_start_);
}

TEST_F(PerfUnwindingTest, KernelSuppliedUserFramesEmpty) {
  // No callchain at all.
  EXPECT_TRUE(UserFrames({}, state_.get()).empty());
  // No user section, e.g. a kernel thread.
  EXPECT_TRUE(
      UserFrames({PERF_CONTEXT_KERNEL, kKernelPc}, state_.get()).empty());
  // User section without any frames.
  EXPECT_TRUE(UserFrames({PERF_CONTEXT_KERNEL, kKernelPc, PERF_CONTEXT_USER},
                         state_.get())
                  .empty());
  // No state for the process.
  EXPECT_TRUE(
      UserFrames({PERF_CONTEXT_USER, function_start_}, nullptr).empty());
}

}  // namespace
}  // namespace profiling
}  // namespace perfetto
