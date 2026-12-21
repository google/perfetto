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

// The loops of the dataframe engine which vector instructions speed up most:
// comparing a column with a value, turning bitmasks into row numbers, and a
// few aggregates and arithmetic operations.
//
// Each has a scalar version, which runs everywhere, and on x64 AVX2 and
// AVX-512 versions; simd.cc holds all of them. Every call runs the widest
// version the CPU has, which is found once, so callers need no checks of
// their own.

#include <cstdint>
#include <functional>
#include <type_traits>

namespace perfetto::trace_processor::core::simd {

// The widest versions of the kernels the CPU can run, in increasing order.
enum class Level : uint8_t {
  kScalar,
  // AVX2, BMI1, BMI2 and POPCNT: Haswell, Zen 1 and later.
  kAvx2,
  // As kAvx2, with AVX-512 F, BW, DQ, VL, VBMI2 and VPOPCNTDQ: Ice Lake, Zen 4
  // and later.
  kAvx512,
};

// The level the kernels run at. That of the CPU, unless capped by the
// environment variable PERFETTO_TP_SIMD_LEVEL ("scalar", "avx2" or "avx512")
// so that the versions can be compared.
Level CurrentLevel();

// Runs the kernels at `level`, or the CPU's if lower, returning the level
// now used.
Level SetLevelForTesting(Level level);

// Whether the kernels run on vectors. Algorithms which pay off only then,
// like testing every row of a batch rather than only those kept, check this.
inline bool Vectorized() {
  return CurrentLevel() != Level::kScalar;
}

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

// The types the comparison kernels take. Doubles compare as in C++: only !=
// is true of a NaN.
template <typename T>
inline constexpr bool kComparable =
    std::is_same_v<T, uint32_t> || std::is_same_v<T, int32_t> ||
    std::is_same_v<T, int64_t> || std::is_same_v<T, double>;

// The low `n` <= 64 bits set.
inline uint64_t FirstBits(uint32_t n) {
  return n >= 64 ? ~uint64_t{0} : (uint64_t{1} << n) - 1;
}

// Comparing. Indices are below 2^31, and `cmp` is not kNone.

// Keeps the indices in [begin, end) whose value in `data` compares true with
// `value`, and the entries of `output` in step with them, writing those over
// `output`, which may be `begin`. Returns the end of those written.
template <typename T>
uint32_t* Filter(Cmp cmp,
                 const T* data,
                 const uint32_t* begin,
                 const uint32_t* end,
                 uint32_t* output,
                 T value);

// Writes each index in [begin, end) whose value compares true to `out`.
// Returns the end of those written.
template <typename T>
uint32_t* FilterRange(Cmp cmp,
                      const T* data,
                      uint32_t begin,
                      uint32_t end,
                      uint32_t* out,
                      T value);

// ANDs into bit i of `mask` whether value i of `data` compares true, for each
// of `rows` rows.
template <typename T>
void AndCompare(Cmp cmp, const T* data, T value, uint32_t rows, uint64_t* mask);

// As AndCompare, for a column storing only the values of the rows set in
// `valid`, in order from `packed`. Rows not in `valid` compare false.
template <typename T>
void AndCompareSparse(Cmp cmp,
                      const T* packed,
                      const uint64_t* valid,
                      T value,
                      uint32_t rows,
                      uint64_t* mask);

// Bitmasks.

// Keeps the indices in [begin, end) whose bit in `words` is set, or clear if
// `invert`, writing them to `target`. Returns the end of those written.
uint32_t* PackLeft(bool invert,
                   const uint64_t* words,
                   const uint32_t* begin,
                   const uint32_t* end,
                   uint32_t* target);

// Writes i for each bit i set in the first `rows` bits of `words`, in order.
// `out` has room for `rows` rounded up to 32. Returns how many were written.
uint32_t MaskToRows(const uint64_t* words, uint32_t rows, uint32_t* out);
uint32_t MaskToRows(const uint64_t* words, uint32_t rows, uint16_t* out);

// Sets bit r of `mask` to whether `x[r]` is not zero.
void NonZeroMask(const int64_t* x, uint32_t rows, uint64_t* mask);

// Sets `o[r]` to bit r of `words`, as 0 or 1. `o` has room for `rows`
// rounded up to 8.
void BitsToBools(const uint64_t* words, uint32_t rows, int64_t* o);

// Sets `o[r]` to `x[r]` where bit r of `take_x` is set, else to `y[r]`. T is
// uint32_t or int64_t: any 4 or 8 byte value can be passed as one.
template <typename T>
void Blend(const T* x, const T* y, const uint64_t* take_x, T* o, uint32_t rows);

// Arithmetic. Each returns false if some row did not fit in 64 bits.

bool Multiply(const int64_t* x, const int64_t* y, int64_t* o, uint32_t rows);

// The quotients, or the remainders. A zero divisor gives what one does.
bool Divide(const int64_t* x,
            const int64_t* y,
            int64_t* o,
            uint32_t rows,
            bool remainder);

// Aggregates, over at most 2048 rows. Where `valid` is given, rows whose bit
// in it is clear are left out.

// Sets `sum` to the sum of the values, if all those kept are in
// [-2^51, 2^51), which can't overflow. Otherwise returns false.
bool SumMasked(const int64_t* v,
               const uint64_t* valid,
               uint32_t rows,
               int64_t* sum);

// Adds the high 32 bits of each value, signed, to `high`, and the low 32 bits
// to `low`: sums which can't overflow, whatever the values.
void SumSplit(const int64_t* v,
              const uint64_t* valid,
              uint32_t rows,
              int64_t* high,
              uint64_t* low);

// The unsigned maximum of `best` and each value XORed with `mask`, the rows
// left out counting as zero. This is how MIN and MAX keep their states.
uint64_t MaxXor(const int64_t* v,
                const uint64_t* valid,
                uint32_t rows,
                uint64_t mask,
                uint64_t best);

// The templates above exist for these types only: simd.cc defines them.
#define PERFETTO_TP_SIMD_TYPE(T)                                              \
  extern template uint32_t* Filter<T>(Cmp, const T*, const uint32_t*,         \
                                      const uint32_t*, uint32_t*, T);         \
  extern template uint32_t* FilterRange<T>(Cmp, const T*, uint32_t, uint32_t, \
                                           uint32_t*, T);                     \
  extern template void AndCompare<T>(Cmp, const T*, T, uint32_t, uint64_t*);  \
  extern template void AndCompareSparse<T>(Cmp, const T*, const uint64_t*, T, \
                                           uint32_t, uint64_t*)
PERFETTO_TP_SIMD_TYPE(uint32_t);
PERFETTO_TP_SIMD_TYPE(int32_t);
PERFETTO_TP_SIMD_TYPE(int64_t);
PERFETTO_TP_SIMD_TYPE(double);
#undef PERFETTO_TP_SIMD_TYPE
extern template void Blend<uint32_t>(const uint32_t*,
                                     const uint32_t*,
                                     const uint64_t*,
                                     uint32_t*,
                                     uint32_t);
extern template void Blend<int64_t>(const int64_t*,
                                    const int64_t*,
                                    const uint64_t*,
                                    int64_t*,
                                    uint32_t);

}  // namespace perfetto::trace_processor::core::simd

#endif  // SRC_TRACE_PROCESSOR_CORE_UTIL_SIMD_H_
