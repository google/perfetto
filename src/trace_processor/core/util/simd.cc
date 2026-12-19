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

#include "src/trace_processor/core/util/simd.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>

#if PERFETTO_TP_SIMD()
#include <cpuid.h>
#endif

namespace perfetto::trace_processor::core::simd {
namespace {

#if PERFETTO_TP_SIMD()
Level DetectCpu() {
  unsigned a = 0, b = 0, c = 0, d = 0;
  if (!__get_cpuid_count(1, 0, &a, &b, &c, &d)) {
    return Level::kScalar;
  }
  bool osxsave = c & (1u << 27);
  bool avx = c & (1u << 28);
  bool popcnt = c & (1u << 23);
  if (!osxsave || !avx || !popcnt) {
    return Level::kScalar;
  }
  // Which registers the OS saves on a context switch.
  uint32_t lo = 0, hi = 0;
  __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
  uint64_t xcr0 = (uint64_t{hi} << 32) | lo;
  constexpr uint64_t kYmm = 0x6;   // SSE and AVX state.
  constexpr uint64_t kZmm = 0xe0;  // Opmask and both halves of ZMM.
  if ((xcr0 & kYmm) != kYmm) {
    return Level::kScalar;
  }
  if (!__get_cpuid_count(7, 0, &a, &b, &c, &d)) {
    return Level::kScalar;
  }
  bool bmi1 = b & (1u << 3);
  bool avx2 = b & (1u << 5);
  bool bmi2 = b & (1u << 8);
  if (!bmi1 || !avx2 || !bmi2) {
    return Level::kScalar;
  }
  bool f = b & (1u << 16);
  bool dq = b & (1u << 17);
  bool bw = b & (1u << 30);
  bool vl = b & (1u << 31);
  bool vbmi2 = c & (1u << 6);
  bool vpopcntdq = c & (1u << 14);
  if ((xcr0 & kZmm) == kZmm && f && dq && bw && vl && vbmi2 && vpopcntdq) {
    return Level::kAvx512;
  }
  return Level::kAvx2;
}
#endif

}  // namespace

Level DetectLevel() {
#if PERFETTO_TP_SIMD()
  Level level = DetectCpu();
  // To compare or test the kernels: PERFETTO_TP_SIMD=scalar, avx2 or avx512
  // uses at most those.
  if (const char* want = getenv("PERFETTO_TP_SIMD")) {
    Level cap = strcmp(want, "scalar") == 0 ? Level::kScalar
                : strcmp(want, "avx2") == 0 ? Level::kAvx2
                                            : Level::kAvx512;
    level = cap < level ? cap : level;
  }
  return level;
#else
  return Level::kScalar;
#endif
}

}  // namespace perfetto::trace_processor::core::simd
