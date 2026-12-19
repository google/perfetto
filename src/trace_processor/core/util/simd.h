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

#ifndef SRC_TRACE_PROCESSOR_CORE_UTIL_SIMD_H_
#define SRC_TRACE_PROCESSOR_CORE_UTIL_SIMD_H_

// The vector kernels, at the widest level the CPU running us has: AVX-512 where
// there is, else AVX2. Both are compiled into every x64 build (see
// PERFETTO_TP_SIMD()); which is used is decided once, when first asked.
//
// Callers check Enabled() before calling a kernel here, and otherwise use their
// own scalar loops. The checks are per batch or per column, not per row.

#include <cstdint>

#include "perfetto/base/compiler.h"
#include "src/trace_processor/core/util/avx2.h"
#include "src/trace_processor/core/util/avx512.h"
#include "src/trace_processor/core/util/simd_common.h"

namespace perfetto::trace_processor::core::simd {

// The CPU's level, capped by the environment variable PERFETTO_TP_SIMD
// ("scalar", "avx2" or "avx512"), so that each can be compared or tested.
Level DetectLevel();

// The level the kernels below run at.
inline Level CurrentLevel() {
  static const Level level = DetectLevel();
  return level;
}

// Whether the kernels below can be called.
PERFETTO_ALWAYS_INLINE inline bool Enabled() {
#if PERFETTO_TP_SIMD()
  return CurrentLevel() != Level::kScalar;
#else
  return false;
#endif
}

PERFETTO_ALWAYS_INLINE inline bool HasAvx512() {
#if PERFETTO_TP_SIMD()
  return CurrentLevel() == Level::kAvx512;
#else
  return false;
#endif
}

#if PERFETTO_TP_SIMD()

// The indices in [begin, end) of `data` whose value compares true with
// `value`, in place of those in `output` (see filter::Filter).
template <typename T, Cmp C>
uint32_t* Filter(const T* data,
                 const uint32_t* begin,
                 const uint32_t* end,
                 uint32_t* output,
                 T value) {
  return HasAvx512() ? avx512::Filter<T, C>(data, begin, end, output, value)
                     : avx2::Filter<T, C>(data, begin, end, output, value);
}

// The rows in [begin, end) whose value compares true.
template <typename T, Cmp C>
uint32_t* FilterRange(const T* data,
                      uint32_t begin,
                      uint32_t end,
                      uint32_t* out,
                      T value) {
  return HasAvx512() ? avx512::FilterRange<T, C>(data, begin, end, out, value)
                     : avx2::FilterRange<T, C>(data, begin, end, out, value);
}

// Keeps the indices in [begin, end) whose bit in `words` is set, or clear if
// `invert`.
template <bool invert>
uint32_t* PackLeft(const uint64_t* words,
                   const uint32_t* begin,
                   const uint32_t* end,
                   uint32_t* target) {
  return HasAvx512() ? avx512::PackLeft<invert>(words, begin, end, target)
                     : avx2::PackLeft<invert>(words, begin, end, target);
}

// Writes i for each bit i set in the first `rows` bits of `words`. `out` has
// room for `rows` rounded up to 32. Returns how many were written.
inline uint32_t MaskToRows(const uint64_t* words,
                           uint32_t rows,
                           uint32_t* out) {
  return HasAvx512() ? avx512::MaskToRows(words, rows, out)
                     : avx2::MaskToRows(words, rows, out);
}
inline uint32_t MaskToRows(const uint64_t* words,
                           uint32_t rows,
                           uint16_t* out) {
  return HasAvx512() ? avx512::MaskToRows(words, rows, out)
                     : avx2::MaskToRows(words, rows, out);
}

// ANDs into `mask` whether each of `rows` values from `data` compares true.
template <typename T, Cmp C>
void AndCompare(const T* data, T value, uint32_t rows, uint64_t* mask) {
  HasAvx512() ? avx512::AndCompare<T, C>(data, value, rows, mask)
              : avx2::AndCompare<T, C>(data, value, rows, mask);
}

// As AndCompare, for a column storing only the values of the rows in `valid`,
// the first of them at `packed`. Rows not in `valid` compare false.
template <typename T, Cmp C>
void AndCompareSparse(const T* packed,
                      const uint64_t* valid,
                      T value,
                      uint32_t rows,
                      uint64_t* mask) {
  HasAvx512() ? avx512::AndCompareSparse<T, C>(packed, valid, value, rows, mask)
              : avx2::AndCompareSparse<T, C>(packed, valid, value, rows, mask);
}

// Sums the values of `v` whose bit in `valid` is set, into `sum`. False if
// it can't, as some kept value is 2^51 or more in magnitude.
inline bool SumMasked(const int64_t* v,
                      const uint64_t* valid,
                      uint32_t rows,
                      int64_t* sum) {
  return HasAvx512() ? avx512::SumMasked(v, valid, rows, sum)
                     : Enabled() && avx2::SumMasked(v, valid, rows, sum);
}

// Adds the high 32 bits of each value of `v`, signed, to `high` and the low
// 32 to `low`. False, doing nothing, if there is no kernel for the CPU: for
// AVX2 the compiler vectorizes the loop as well, but AVX-512 alone has a
// 64-bit arithmetic shift.
inline bool SumSplit(const int64_t* v,
                     uint32_t rows,
                     int64_t* high,
                     uint64_t* low) {
  if (!HasAvx512()) {
    return false;
  }
  avx512::SumSplit(v, rows, high, low);
  return true;
}

// Sets `best` to the unsigned maximum of it and each value of `v` XORed with
// `mask`, rows whose bit in `valid` (if not null) is clear counting as zero.
// False, doing nothing, if there is no kernel for the CPU: AVX2 has no 64-bit
// maximum.
inline bool MaxXor(const int64_t* v,
                   const uint64_t* valid,
                   uint32_t rows,
                   uint64_t mask,
                   uint64_t* best) {
  if (!HasAvx512()) {
    return false;
  }
  *best = avx512::MaxXor(v, valid, rows, mask, *best);
  return true;
}

#endif  // PERFETTO_TP_SIMD()

}  // namespace perfetto::trace_processor::core::simd

#endif  // SRC_TRACE_PROCESSOR_CORE_UTIL_SIMD_H_
