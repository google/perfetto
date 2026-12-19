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

#ifndef SRC_TRACE_PROCESSOR_CORE_UTIL_SIMD_COMMON_H_
#define SRC_TRACE_PROCESSOR_CORE_UTIL_SIMD_COMMON_H_

// What the vector kernels of avx2.h and avx512.h share, and which of them the
// CPU running us can use (see simd.h).

#include <cstdint>
#include <functional>
#include <type_traits>

// Whether the kernels are compiled in: on x64, with clang or GCC. Each kernel
// is compiled for its own instructions (see PERFETTO_TP_TARGET_*), whatever the
// build targets, and called only once the CPU is known to have them.
#if defined(__x86_64__) && (defined(__clang__) || defined(__GNUC__)) && \
    !defined(_MSC_VER) && !defined(PERFETTO_TP_NO_SIMD_KERNELS)
#define PERFETTO_TP_SIMD() 1
#else
#define PERFETTO_TP_SIMD() 0
#endif

namespace perfetto::trace_processor::core::simd {

// The widest kernels the CPU can run, in increasing order.
enum class Level : uint8_t {
  kScalar,
  // AVX2, BMI1, BMI2 and POPCNT: Haswell, Zen 1 and later.
  kAvx2,
  // As kAvx2, with AVX-512 F, BW, DQ, VL, VBMI2 and VPOPCNTDQ: Ice Lake, Zen 4
  // and later.
  kAvx512,
};

enum class Cmp : uint8_t { kEq, kNe, kLt, kLe, kGt, kGe, kNone };

// Which comparison a standard functor makes, or kNone for any other functor.
template <typename F>
inline constexpr Cmp kCmpOf = Cmp::kNone;
template <typename T>
inline constexpr Cmp kCmpOf<std::equal_to<T>> = Cmp::kEq;
template <typename T>
inline constexpr Cmp kCmpOf<std::not_equal_to<T>> = Cmp::kNe;
template <typename T>
inline constexpr Cmp kCmpOf<std::less<T>> = Cmp::kLt;
template <typename T>
inline constexpr Cmp kCmpOf<std::less_equal<T>> = Cmp::kLe;
template <typename T>
inline constexpr Cmp kCmpOf<std::greater<T>> = Cmp::kGt;
template <typename T>
inline constexpr Cmp kCmpOf<std::greater_equal<T>> = Cmp::kGe;

// The types the comparison kernels take.
template <typename T>
inline constexpr bool kComparable =
    std::is_same_v<T, uint32_t> || std::is_same_v<T, int32_t> ||
    std::is_same_v<T, int64_t> || std::is_same_v<T, double>;

// The low `n` <= 64 bits set, on any CPU.
inline uint64_t FirstBits(uint32_t n) {
  return n >= 64 ? ~uint64_t{0} : (uint64_t{1} << n) - 1;
}

}  // namespace perfetto::trace_processor::core::simd

#endif  // SRC_TRACE_PROCESSOR_CORE_UTIL_SIMD_COMMON_H_
