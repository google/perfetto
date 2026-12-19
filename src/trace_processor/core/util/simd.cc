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

// Every kernel of simd.h, at each level: scalar, then AVX2, then AVX-512, then
// the CPU check and the functions of simd.h, which call the widest version
// the CPU has.
//
// The AVX2 and AVX-512 versions are compiled for their instructions whatever
// the build targets, as the code between each "#pragma ... push" and "pop" is.
// All of it has internal linkage, so no copy of anything compiled for wider
// instructions can be picked by the linker for code run on any CPU.

#include "src/trace_processor/core/util/simd.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <type_traits>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/ext/base/utils.h"
#include "perfetto/public/compiler.h"

// The vector versions are x64 only, and need GCC or clang to compile them for
// instructions the build doesn't target. Elsewhere only the scalar ones exist.
#if defined(__x86_64__) && (defined(__clang__) || defined(__GNUC__)) && \
    !defined(_MSC_VER)
#define PERFETTO_TP_X64_KERNELS() 1
#include <cpuid.h>
#include <immintrin.h>
#else
#define PERFETTO_TP_X64_KERNELS() 0
#endif

namespace perfetto::trace_processor::core::simd {
namespace {

// On x64 the scalar versions of the kernels which have vector ones only run on
// CPUs without AVX2, so are kept out of the dispatching functions, which would
// otherwise hold a copy of each. Those which then only run in tests are built
// for size: the scalar level never uses the mask phase of a filter.
#if PERFETTO_TP_X64_KERNELS()
#define PERFETTO_TP_NOINLINE __attribute__((noinline))
#define PERFETTO_TP_FALLBACK PERFETTO_TP_NOINLINE
#if defined(__clang__)
#define PERFETTO_TP_UNUSED_FALLBACK __attribute__((noinline, cold, minsize))
#else
#define PERFETTO_TP_UNUSED_FALLBACK __attribute__((noinline, cold))
#endif
#else
#define PERFETTO_TP_FALLBACK
#define PERFETTO_TP_UNUSED_FALLBACK
#endif

// The unsigned type of T's size, as which values are moved without being
// looked at.
template <typename T>
using Raw = std::conditional_t<sizeof(T) == 4, uint32_t, uint64_t>;

// ---------------------------------------------------------------------------
// Scalar: for any CPU. Also the reference the others are tested against.
// ---------------------------------------------------------------------------
namespace scalar {

template <typename T, Cmp C>
PERFETTO_ALWAYS_INLINE inline bool Compare(T a, T b) {
  if constexpr (C == Cmp::kEq) {
    return std::equal_to<T>()(a, b);
  } else if constexpr (C == Cmp::kNe) {
    return std::not_equal_to<T>()(a, b);
  } else if constexpr (C == Cmp::kLt) {
    return a < b;
  } else if constexpr (C == Cmp::kLe) {
    return a <= b;
  } else if constexpr (C == Cmp::kGt) {
    return a > b;
  } else {
    return a >= b;
  }
}

template <typename T, Cmp C>
PERFETTO_TP_FALLBACK uint32_t* Filter(const T* data,
                                      const uint32_t* begin,
                                      const uint32_t* end,
                                      uint32_t* output,
                                      T value,
                                      bool invert) {
  const uint32_t* o_read = output;
  uint32_t* o_write = output;
  for (const uint32_t* it = begin; it != end; ++it, ++o_read) {
    // Branchy on purpose: this seems faster than a branchless loop, likely as
    // the branch predictor helps.
    if (Compare<T, C>(data[*it], value) != invert) {
      *o_write++ = *o_read;
    }
  }
  return o_write;
}

template <typename T, Cmp C>
PERFETTO_TP_FALLBACK uint32_t* FilterRange(const T* data,
                                           uint32_t begin,
                                           uint32_t end,
                                           uint32_t* out,
                                           T value,
                                           bool invert) {
  for (uint32_t i = begin; i < end; ++i) {
    if (Compare<T, C>(data[i], value) != invert) {
      *out++ = i;
    }
  }
  return out;
}

template <typename T, Cmp C>
PERFETTO_TP_UNUSED_FALLBACK void AndCompare(const T* data,
                                            T value,
                                            bool invert,
                                            uint32_t rows,
                                            uint64_t* mask) {
  uint64_t flip = invert ? ~uint64_t{0} : 0;
  for (uint32_t i = 0; i < rows; i += 64) {
    uint32_t n = rows - i < 64 ? rows - i : 64;
    uint64_t word = 0;
    for (uint32_t j = 0; j < n; ++j) {
      word |= uint64_t{Compare<T, C>(data[i + j], value)} << j;
    }
    mask[i / 64] &= word ^ (flip & FirstBits(n));
  }
}

template <typename T, Cmp C>
PERFETTO_TP_UNUSED_FALLBACK void AndCompareSparse(const T* packed,
                                                  const uint64_t* valid,
                                                  T value,
                                                  bool invert,
                                                  uint32_t rows,
                                                  uint64_t* mask) {
  uint64_t flip = invert ? ~uint64_t{0} : 0;
  for (uint32_t i = 0; i < rows; i += 64) {
    uint64_t present = valid[i / 64] & FirstBits(rows - i);
    uint64_t word = 0;
    for (uint64_t left = present; left; left &= left - 1) {
      word |= uint64_t{Compare<T, C>(*packed++, value)}
              << __builtin_ctzll(left);
    }
    mask[i / 64] &= word ^ (flip & present);
  }
}

template <bool invert>
PERFETTO_TP_FALLBACK uint32_t* PackLeft(const uint64_t* words,
                                        const uint32_t* begin,
                                        const uint32_t* end,
                                        uint32_t* target) {
  uint32_t* out = target;
  for (const uint32_t* s = begin; s != end; ++s) {
    bool keep = ((words[*s / 64] >> (*s % 64)) & 1) != invert;
    *out = *s;
    out += keep;
  }
  return out;
}

template <typename Row>
PERFETTO_TP_FALLBACK uint32_t MaskToRows(const uint64_t* words,
                                         uint32_t rows,
                                         Row* o) {
  Row* out = o;
  for (uint32_t i = 0; i < rows; i += 64) {
    for (uint64_t w = words[i / 64] & FirstBits(rows - i); w; w &= w - 1) {
      *out++ = static_cast<Row>(i + static_cast<uint32_t>(__builtin_ctzll(w)));
    }
  }
  return static_cast<uint32_t>(out - o);
}

inline void BitsToBools(const uint64_t* words, uint32_t rows, int64_t* o) {
  for (uint32_t r = 0; r < rows; ++r) {
    o[r] = static_cast<int64_t>((words[r / 64] >> (r % 64)) & 1);
  }
}

template <typename T>
void Blend(const T* x,
           const T* y,
           const uint64_t* take_x,
           T* o,
           uint32_t rows) {
  for (uint32_t r = 0; r < rows; ++r) {
    o[r] = (take_x[r / 64] >> (r % 64)) & 1 ? x[r] : y[r];
  }
}

// Divides by a divisor which is not zero. False if the result does not fit,
// which only INT64_MIN / -1 does not.
PERFETTO_ALWAYS_INLINE inline bool Div(int64_t x,
                                       int64_t y,
                                       bool remainder,
                                       int64_t* o) {
  if (y == -1) {
    *o = 0;
    return remainder || base::CheckedSub(0, x, o);
  }
  *o = remainder ? x % y : x / y;
  return true;
}

inline bool Multiply(const int64_t* x,
                     const int64_t* y,
                     int64_t* o,
                     uint32_t rows) {
  bool fits = true;
  // A checked multiplication does not vectorize well.
  PERFETTO_NO_VECTORIZE_LOOP
  for (uint32_t r = 0; r < rows; ++r) {
    fits &= base::CheckedMul(x[r], y[r], &o[r]);
  }
  return fits;
}

inline bool Divide(const int64_t* x,
                   const int64_t* y,
                   int64_t* o,
                   uint32_t rows,
                   bool remainder) {
  bool fits = true;
  PERFETTO_NO_VECTORIZE_LOOP
  for (uint32_t r = 0; r < rows; ++r) {
    fits &= Div(x[r], y[r] == 0 ? 1 : y[r], remainder, &o[r]);
  }
  return fits;
}

// Whether row r is kept.
PERFETTO_ALWAYS_INLINE inline bool Kept(const uint64_t* valid, uint32_t r) {
  return !valid || ((valid[r / 64] >> (r % 64)) & 1);
}

inline bool SumMasked(const int64_t* v,
                      const uint64_t* valid,
                      uint32_t rows,
                      int64_t* sum) {
  uint64_t total = 0;
  uint64_t range = 0;
  for (uint32_t r = 0; r < rows; ++r) {
    uint64_t x = static_cast<uint64_t>(v[r]) & -uint64_t{Kept(valid, r)};
    // Below 2^52 if and only if x is in [-2^51, 2^51).
    range |= x + (uint64_t{1} << 51);
    total += x;
  }
  if (range >> 52) {
    return false;
  }
  *sum = static_cast<int64_t>(total);
  return true;
}

inline void SumSplit(const int64_t* v,
                     const uint64_t* valid,
                     uint32_t rows,
                     int64_t* high,
                     uint64_t* low) {
  int64_t h = 0;
  uint64_t l = 0;
  if (!valid) {
    for (uint32_t r = 0; r < rows; ++r) {
      h += v[r] >> 32;
      l += static_cast<uint32_t>(v[r]);
    }
  } else {
    for (uint32_t r = 0; r < rows; ++r) {
      int64_t x = v[r] & -static_cast<int64_t>(Kept(valid, r));
      h += x >> 32;
      l += static_cast<uint32_t>(x);
    }
  }
  *high += h;
  *low += l;
}

inline uint64_t MaxXor(const int64_t* v,
                       const uint64_t* valid,
                       uint32_t rows,
                       uint64_t mask,
                       uint64_t best) {
  if (!valid) {
    for (uint32_t r = 0; r < rows; ++r) {
      uint64_t x = static_cast<uint64_t>(v[r]) ^ mask;
      best = x > best ? x : best;
    }
    return best;
  }
  // A word of validity at a time, so that the compiler vectorizes the loop.
  for (uint32_t row = 0; row < rows; row += 64) {
    uint32_t n = rows - row < 64 ? rows - row : 64;
    uint64_t bits = valid[row / 64];
    for (uint32_t i = 0; i < n; ++i) {
      uint64_t x =
          (static_cast<uint64_t>(v[row + i]) ^ mask) & -((bits >> i) & 1);
      best = x > best ? x : best;
    }
  }
  return best;
}

}  // namespace scalar

#if PERFETTO_TP_X64_KERNELS()

// ---------------------------------------------------------------------------
// AVX2. There are no mask registers nor compressing stores: comparisons are
// turned into bitmasks with movemask, and the lanes kept are moved together by
// a shuffle looked up from the mask.
// ---------------------------------------------------------------------------
#if defined(__clang__)
#pragma clang attribute push(__attribute__((target("avx2,bmi,bmi2,popcnt"))), \
                             apply_to = function)
#else
#pragma GCC push_options
#pragma GCC target("avx2,bmi,bmi2,popcnt")
#endif
namespace avx2 {

// Entry m holds, a byte each, the lanes whose bit is set in m, in order.
constexpr std::array<uint64_t, 256> MakeCompressTable() {
  std::array<uint64_t, 256> t{};
  for (uint32_t m = 0; m < 256; ++m) {
    uint64_t v = 0;
    uint32_t k = 0;
    for (uint32_t j = 0; j < 8; ++j) {
      if ((m >> j) & 1) {
        v |= uint64_t{j} << (8 * k++);
      }
    }
    t[m] = v;
  }
  return t;
}
alignas(64) inline constexpr std::array<uint64_t, 256> kCompress =
    MakeCompressTable();

// Entry m holds, a byte each, which packed value each lane whose bit is set in
// m takes: the k-th set lane takes value k.
constexpr std::array<uint64_t, 256> MakeExpandTable() {
  std::array<uint64_t, 256> t{};
  for (uint32_t m = 0; m < 256; ++m) {
    uint64_t v = 0;
    uint32_t k = 0;
    for (uint32_t j = 0; j < 8; ++j) {
      if ((m >> j) & 1) {
        v |= uint64_t{k++} << (8 * j);
      }
    }
    t[m] = v;
  }
  return t;
}
alignas(64) inline constexpr std::array<uint64_t, 256> kExpand =
    MakeExpandTable();

// As kExpand for four 64-bit lanes, as the pairs of 32-bit lanes to take.
constexpr std::array<uint64_t, 16> MakeExpand64Table() {
  std::array<uint64_t, 16> t{};
  for (uint32_t m = 0; m < 16; ++m) {
    uint64_t v = 0;
    uint32_t k = 0;
    for (uint32_t j = 0; j < 4; ++j) {
      if ((m >> j) & 1) {
        v |= uint64_t{2 * k} << (16 * j);
        v |= uint64_t{2 * k + 1} << (16 * j + 8);
        ++k;
      }
    }
    t[m] = v;
  }
  return t;
}
alignas(64) inline constexpr std::array<uint64_t, 16> kExpand64 =
    MakeExpand64Table();

template <typename T>
PERFETTO_ALWAYS_INLINE inline __m256i Splat(T value) {
  if constexpr (std::is_same_v<T, double>) {
    return _mm256_castpd_si256(_mm256_set1_pd(value));
  } else if constexpr (sizeof(T) == 8) {
    return _mm256_set1_epi64x(value);
  } else {
    return _mm256_set1_epi32(static_cast<int32_t>(value));
  }
}

template <Cmp C>
constexpr int DoublePredicate() {
  return C == Cmp::kEq   ? _CMP_EQ_OQ
         : C == Cmp::kNe ? _CMP_NEQ_UQ
         : C == Cmp::kLt ? _CMP_LT_OQ
         : C == Cmp::kLe ? _CMP_LE_OQ
         : C == Cmp::kGt ? _CMP_GT_OQ
                         : _CMP_GE_OQ;
}

// Compares 8 values of 4 bytes, as a vector with each lane all ones if it
// compares true, before the inversion Compare32 applies for !=, <= and >=.
template <typename T, Cmp C>
PERFETTO_ALWAYS_INLINE inline __m256i CompareLanes32(__m256i a, __m256i b) {
  if constexpr (std::is_same_v<T, uint32_t>) {
    const __m256i bias = _mm256_set1_epi32(INT32_MIN);
    a = _mm256_xor_si256(a, bias);
    b = _mm256_xor_si256(b, bias);
  }
  if constexpr (C == Cmp::kEq || C == Cmp::kNe) {
    return _mm256_cmpeq_epi32(a, b);
  } else if constexpr (C == Cmp::kGt || C == Cmp::kLe) {
    return _mm256_cmpgt_epi32(a, b);
  } else {
    return _mm256_cmpgt_epi32(b, a);
  }
}

// Compares 32 4 byte integers from `data`, packing the 4 results into one
// vector to take a single movemask.
template <typename T, Cmp C>
PERFETTO_ALWAYS_INLINE inline uint32_t Compare32(const T* data, __m256i value) {
  auto load = [](const T* p) {
    return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
  };
  __m256i c0 = CompareLanes32<T, C>(load(data), value);
  __m256i c1 = CompareLanes32<T, C>(load(data + 8), value);
  __m256i c2 = CompareLanes32<T, C>(load(data + 16), value);
  __m256i c3 = CompareLanes32<T, C>(load(data + 24), value);
  // Each 128 bit half packs 4 values of each vector: put them back in order.
  __m256i b = _mm256_packs_epi16(_mm256_packs_epi32(c0, c1),
                                 _mm256_packs_epi32(c2, c3));
  b = _mm256_permutevar8x32_epi32(b, _mm256_setr_epi32(0, 4, 1, 5, 2, 6, 3, 7));
  auto m = static_cast<uint32_t>(_mm256_movemask_epi8(b));
  constexpr bool kInvert = C == Cmp::kNe || C == Cmp::kLe || C == Cmp::kGe;
  return kInvert ? ~m : m;
}

// As CompareLanes32 for 8 byte values: each 64 bit lane all ones if it
// compares true, before any inversion.
template <typename T, Cmp C>
PERFETTO_ALWAYS_INLINE inline __m256i CompareLanes64(__m256i a, __m256i b) {
  if constexpr (std::is_same_v<T, double>) {
    return _mm256_castpd_si256(_mm256_cmp_pd(
        _mm256_castsi256_pd(a), _mm256_castsi256_pd(b), DoublePredicate<C>()));
  } else if constexpr (C == Cmp::kEq || C == Cmp::kNe) {
    return _mm256_cmpeq_epi64(a, b);
  } else if constexpr (C == Cmp::kGt || C == Cmp::kLe) {
    return _mm256_cmpgt_epi64(a, b);
  } else {
    return _mm256_cmpgt_epi64(b, a);
  }
}

// Compares 32 8 byte values from `data`, as Compare32.
template <typename T, Cmp C>
PERFETTO_ALWAYS_INLINE inline uint32_t Compare32Wide(const T* data,
                                                     __m256i value) {
  auto load = [](const T* p) {
    return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
  };
  // Rows 0, 1, 4, 5 then 2, 3, 6, 7 of each 8, one 32 bit lane each.
  auto eight = [&](const T* p) {
    __m256i lo = CompareLanes64<T, C>(load(p), value);
    __m256i hi = CompareLanes64<T, C>(load(p + 4), value);
    return _mm256_castps_si256(_mm256_shuffle_ps(
        _mm256_castsi256_ps(lo), _mm256_castsi256_ps(hi), 0x88));
  };
  __m256i b = _mm256_packs_epi16(
      _mm256_packs_epi32(eight(data), eight(data + 8)),
      _mm256_packs_epi32(eight(data + 16), eight(data + 24)));
  b = _mm256_permutevar8x32_epi32(b, _mm256_setr_epi32(0, 4, 1, 5, 2, 6, 3, 7));
  // Each 8 bytes are now rows 0, 1, 4, 5, 2, 3, 6, 7.
  b = _mm256_shuffle_epi8(
      b,
      _mm256_setr_epi8(0, 1, 4, 5, 2, 3, 6, 7, 8, 9, 12, 13, 10, 11, 14, 15, 0,
                       1, 4, 5, 2, 3, 6, 7, 8, 9, 12, 13, 10, 11, 14, 15));
  auto m = static_cast<uint32_t>(_mm256_movemask_epi8(b));
  constexpr bool kInvert = !std::is_same_v<T, double> &&
                           (C == Cmp::kNe || C == Cmp::kLe || C == Cmp::kGe);
  return kInvert ? ~m : m;
}

PERFETTO_ALWAYS_INLINE inline __m256i Iota32(uint32_t first) {
  return _mm256_add_epi32(_mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7),
                          _mm256_set1_epi32(static_cast<int32_t>(first)));
}

// Writes the lanes of `v` in `keep` to `out`, returning the end of them. All 8
// lanes of `out` may be written.
PERFETTO_ALWAYS_INLINE inline uint32_t* Append(uint32_t* out,
                                               uint32_t keep,
                                               __m256i v) {
  __m256i perm = _mm256_cvtepu8_epi32(
      _mm_cvtsi64_si128(static_cast<int64_t>(kCompress[keep])));
  _mm256_storeu_si256(reinterpret_cast<__m256i*>(out),
                      _mm256_permutevar8x32_epi32(v, perm));
  return out + _mm_popcnt_u32(keep);
}

// As Append, for the rows `base` + lane: the lanes kept, as bytes, only need
// widening and adding to `base`.
PERFETTO_ALWAYS_INLINE inline uint32_t* AppendRows(uint32_t* out,
                                                   uint32_t keep,
                                                   __m256i base) {
  __m256i lanes = _mm256_cvtepu8_epi32(
      _mm_loadl_epi64(reinterpret_cast<const __m128i*>(&kCompress[keep])));
  _mm256_storeu_si256(reinterpret_cast<__m256i*>(out),
                      _mm256_add_epi32(base, lanes));
  return out + _mm_popcnt_u32(keep);
}

inline constexpr uint32_t kPrefetchAhead = 4096;

// Compares the 64 values from `data`.
template <typename T, Cmp C>
PERFETTO_ALWAYS_INLINE inline uint64_t CompareWord(const T* data,
                                                   __m256i value) {
  // Large columns are read once, faster than the prefetchers fetch them
  // between batches: ask for the lines a few KB ahead. Prefetches don't
  // fault, so may run past the column.
  for (uint32_t k = 0; k < 64 * sizeof(T); k += 64) {
    _mm_prefetch(reinterpret_cast<const char*>(data) + kPrefetchAhead + k,
                 _MM_HINT_T0);
  }
  if constexpr (sizeof(T) == 4 && !std::is_same_v<T, double>) {
    return uint64_t{Compare32<T, C>(data, value)} |
           uint64_t{Compare32<T, C>(data + 32, value)} << 32;
  } else {
    return uint64_t{Compare32Wide<T, C>(data, value)} |
           uint64_t{Compare32Wide<T, C>(data + 32, value)} << 32;
  }
}

// The steps of the kernels in `words` which don't depend on the comparison,
// compiled once. Each works on up to a block of rows.
struct Ops {
  // Appends `first` + i for each of the `n` rows i whose bit is set in `keep`.
  // Writes no further than `n` entries past `out`.
  static uint32_t* Rows(uint32_t* out,
                        const uint64_t* keep,
                        uint32_t first,
                        uint32_t n);
  // Appends each of the `n` entries at `read` whose bit is set in `keep`.
  // Writes no further than `n` entries past `out`, which may be `read`.
  static uint32_t* Kept(uint32_t* out,
                        const uint64_t* keep,
                        const uint32_t* read,
                        uint32_t n);
  // Sets `out[i]` to `data[idx[i]]` for the `n` indices at `idx`.
  static void Gather(const uint32_t* data,
                     const uint32_t* idx,
                     uint32_t n,
                     uint32_t* out);
  static void Gather(const uint64_t* data,
                     const uint32_t* idx,
                     uint32_t n,
                     uint64_t* out);
  // Sets the rows of the `words` * 64 at `out` whose bit is set in `present`
  // to the values at `packed`, in order. Returns how many there were.
  static uint32_t Expand(const uint32_t* packed,
                         const uint64_t* present,
                         uint32_t words,
                         uint32_t* out);
  static uint32_t Expand(const uint64_t* packed,
                         const uint64_t* present,
                         uint32_t words,
                         uint64_t* out);
  // Whether the `n` indices at `idx` are consecutive.
  static bool Consecutive(const uint32_t* idx, uint32_t n);
};

PERFETTO_TP_NOINLINE uint32_t* Ops::Rows(uint32_t* out,
                                         const uint64_t* keep,
                                         uint32_t first,
                                         uint32_t n) {
  __m256i base = _mm256_set1_epi32(static_cast<int32_t>(first));
  uint32_t j = 0;
  for (; j + 8 <= n; j += 8) {
    out = AppendRows(
        out, static_cast<uint32_t>((keep[j / 64] >> (j % 64)) & 0xff), base);
    base = _mm256_add_epi32(base, _mm256_set1_epi32(8));
  }
  for (; j < n; ++j) {
    *out = first + j;
    out += (keep[j / 64] >> (j % 64)) & 1;
  }
  return out;
}

PERFETTO_TP_NOINLINE uint32_t* Ops::Kept(uint32_t* out,
                                         const uint64_t* keep,
                                         const uint32_t* read,
                                         uint32_t n) {
  uint32_t j = 0;
  for (; j + 8 <= n; j += 8) {
    __m256i kept =
        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(read + j));
    out = Append(out, static_cast<uint32_t>((keep[j / 64] >> (j % 64)) & 0xff),
                 kept);
  }
  for (; j < n; ++j) {
    *out = read[j];
    out += (keep[j / 64] >> (j % 64)) & 1;
  }
  return out;
}

// Whether the 8 indices are consecutive. They often are, as a filter usually
// follows an iota or one which kept most rows, and loading a run of values is
// several times faster than gathering them.
PERFETTO_ALWAYS_INLINE inline bool ConsecutiveLanes(__m256i idx,
                                                    uint32_t* first) {
  *first = static_cast<uint32_t>(_mm256_cvtsi256_si32(idx));
  return _mm256_movemask_epi8(_mm256_cmpeq_epi32(idx, Iota32(*first))) == -1;
}

PERFETTO_TP_NOINLINE bool Ops::Consecutive(const uint32_t* idx, uint32_t n) {
  __m256i expected = Iota32(idx[0]);
  uint32_t j = 0;
  for (; j + 8 <= n; j += 8) {
    __m256i i = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(idx + j));
    if (_mm256_movemask_epi8(_mm256_cmpeq_epi32(i, expected)) != -1) {
      return false;
    }
    expected = _mm256_add_epi32(expected, _mm256_set1_epi32(8));
  }
  for (; j < n; ++j) {
    if (idx[j] != idx[0] + j) {
      return false;
    }
  }
  return true;
}

// The indices are gathered as signed, so must be below 2^31.
PERFETTO_TP_NOINLINE void Ops::Gather(const uint32_t* data,
                                      const uint32_t* idx,
                                      uint32_t n,
                                      uint32_t* out) {
  uint32_t j = 0;
  for (; j + 8 <= n; j += 8) {
    __m256i i = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(idx + j));
    uint32_t first;
    __m256i x =
        ConsecutiveLanes(i, &first)
            ? _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + first))
            : _mm256_i32gather_epi32(reinterpret_cast<const int*>(data), i, 4);
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + j), x);
  }
  for (; j < n; ++j) {
    out[j] = data[idx[j]];
  }
}

PERFETTO_TP_NOINLINE void Ops::Gather(const uint64_t* data,
                                      const uint32_t* idx,
                                      uint32_t n,
                                      uint64_t* out) {
  auto* base = reinterpret_cast<const long long*>(data);
  uint32_t j = 0;
  for (; j + 8 <= n; j += 8) {
    __m256i i = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(idx + j));
    uint32_t first;
    __m256i lo;
    __m256i hi;
    if (ConsecutiveLanes(i, &first)) {
      lo = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + first));
      hi = _mm256_loadu_si256(
          reinterpret_cast<const __m256i*>(data + first + 4));
    } else {
      lo = _mm256_i32gather_epi64(base, _mm256_castsi256_si128(i), 8);
      hi = _mm256_i32gather_epi64(base, _mm256_extracti128_si256(i, 1), 8);
    }
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + j), lo);
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + j + 4), hi);
  }
  for (; j < n; ++j) {
    out[j] = data[idx[j]];
  }
}

PERFETTO_TP_NOINLINE uint32_t Ops::Expand(const uint32_t* packed,
                                          const uint64_t* present,
                                          uint32_t words,
                                          uint32_t* out) {
  const uint32_t* start = packed;
  const __m256i iota = _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7);
  for (uint32_t w = 0; w < words; ++w) {
    if (present[w] == ~uint64_t{0}) {
      // All 64 rows have values: they are copied as they are.
      memcpy(out + 64 * w, packed, 64 * sizeof(*packed));
      packed += 64;
      continue;
    }
    for (uint32_t j = 0; j < 64; j += 8) {
      auto lanes = static_cast<uint32_t>((present[w] >> j) & 0xff);
      auto n = static_cast<int32_t>(_mm_popcnt_u32(lanes));
      // Reads only the first n values: masked loads don't fault past them.
      __m256i x =
          _mm256_maskload_epi32(reinterpret_cast<const int*>(packed),
                                _mm256_cmpgt_epi32(_mm256_set1_epi32(n), iota));
      x = _mm256_permutevar8x32_epi32(
          x, _mm256_cvtepu8_epi32(
                 _mm_cvtsi64_si128(static_cast<int64_t>(kExpand[lanes]))));
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + 64 * w + j), x);
      packed += n;
    }
  }
  return static_cast<uint32_t>(packed - start);
}

PERFETTO_TP_NOINLINE uint32_t Ops::Expand(const uint64_t* packed,
                                          const uint64_t* present,
                                          uint32_t words,
                                          uint64_t* out) {
  const uint64_t* start = packed;
  const __m256i iota = _mm256_setr_epi64x(0, 1, 2, 3);
  for (uint32_t w = 0; w < words; ++w) {
    if (present[w] == ~uint64_t{0}) {
      // All 64 rows have values: they are copied as they are.
      memcpy(out + 64 * w, packed, 64 * sizeof(*packed));
      packed += 64;
      continue;
    }
    for (uint32_t j = 0; j < 64; j += 4) {
      auto lanes = static_cast<uint32_t>((present[w] >> j) & 0xf);
      auto n = static_cast<int64_t>(_mm_popcnt_u32(lanes));
      __m256i x = _mm256_maskload_epi64(
          reinterpret_cast<const long long*>(packed),
          _mm256_cmpgt_epi64(_mm256_set1_epi64x(n), iota));
      x = _mm256_permutevar8x32_epi32(
          x, _mm256_cvtepu8_epi32(
                 _mm_cvtsi64_si128(static_cast<int64_t>(kExpand64[lanes]))));
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + 64 * w + j), x);
      packed += n;
    }
  }
  return static_cast<uint32_t>(packed - start);
}

// ANDs into each of the `words` of `mask` whether each of the 64 values from
// `data` for it compares true, inverted where `flip` is set. The only code
// compiled for each comparison.
template <typename T, Cmp C>
PERFETTO_TP_NOINLINE void AndWords(const T* data,
                                   T value,
                                   uint64_t flip,
                                   uint32_t words,
                                   uint64_t* mask) {
  __m256i v = Splat(value);
  for (uint32_t w = 0; w < words; ++w) {
    mask[w] &= CompareWord<T, C>(data + 64 * w, v) ^ flip;
  }
}

// Which lanes have the bit their index names set in `words`.
PERFETTO_ALWAYS_INLINE inline uint32_t TestBits(const uint64_t* words,
                                                __m256i idx) {
  uint32_t first;
  if (ConsecutiveLanes(idx, &first)) {
    uint64_t bits = words[first / 64] >> (first % 64);
    if (first % 64 > 56) {
      bits |= words[first / 64 + 1] << (64 - first % 64);
    }
    return static_cast<uint32_t>(bits & 0xff);
  }
  __m256i word = _mm256_i32gather_epi32(reinterpret_cast<const int*>(words),
                                        _mm256_srli_epi32(idx, 5), 4);
  __m256i bit = _mm256_sllv_epi32(_mm256_set1_epi32(1),
                                  _mm256_and_si256(idx, _mm256_set1_epi32(31)));
  __m256i set = _mm256_cmpeq_epi32(_mm256_and_si256(word, bit), bit);
  return static_cast<uint32_t>(_mm256_movemask_ps(_mm256_castsi256_ps(set)));
}

// Keeps the indices whose bit in `words` is set, or clear if `invert`.
template <bool invert>
inline uint32_t* PackLeft(const uint64_t* words,
                          const uint32_t* begin,
                          const uint32_t* end,
                          uint32_t* target) {
  uint32_t* out = target;
  for (; end - begin >= 8; begin += 8) {
    __m256i idx = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(begin));
    uint32_t set = TestBits(words, idx);
    out = Append(out, invert ? set ^ 0xff : set, idx);
  }
  for (; begin != end; ++begin) {
    uint32_t i = *begin;
    *out = i;
    out += ((words[i / 64] >> (i % 64)) & 1) != invert;
  }
  return out;
}

// Writes `i` for each bit i set in the `rows` bits of `words`, as uint32_t or
// uint16_t. `out` has room for `rows` rounded up to 32 entries. Returns how
// many were written.
inline uint32_t MaskToRows(const uint64_t* words, uint32_t rows, uint32_t* o) {
  uint32_t* out = o;
  const __m256i iota = Iota32(0);
  // Each word is read once: the stores may alias it, so reading it per group
  // would make each read wait on the store before.
  for (uint32_t i = 0; i < rows; i += 64) {
    uint64_t word = words[i / 64];
    uint32_t n = rows - i < 64 ? rows - i : 64;
    __m256i base = _mm256_set1_epi32(static_cast<int32_t>(i));
    if (word == ~uint64_t{0}) {
      // n is 64, as the bits past the rows are clear.
      for (uint32_t j = 0; j < 64; j += 8) {
        _mm256_storeu_si256(
            reinterpret_cast<__m256i*>(out + j),
            _mm256_add_epi32(_mm256_add_epi32(base, iota),
                             _mm256_set1_epi32(static_cast<int32_t>(j))));
      }
      out += 64;
      continue;
    }
    for (uint32_t j = 0; j < n; j += 8) {
      out = AppendRows(out, static_cast<uint32_t>((word >> j) & 0xff), base);
      base = _mm256_add_epi32(base, _mm256_set1_epi32(8));
    }
  }
  return static_cast<uint32_t>(out - o);
}

inline uint32_t MaskToRows(const uint64_t* words, uint32_t rows, uint16_t* o) {
  uint16_t* out = o;
  for (uint32_t i = 0; i < rows; i += 64) {
    uint64_t word = words[i / 64];
    uint32_t n = rows - i < 64 ? rows - i : 64;
    __m128i base = _mm_set1_epi16(static_cast<int16_t>(i));
    if (word == ~uint64_t{0}) {
      __m256i b =
          _mm256_add_epi16(_mm256_set1_epi16(static_cast<int16_t>(i)),
                           _mm256_setr_epi16(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10,
                                             11, 12, 13, 14, 15));
      for (uint32_t j = 0; j < 64; j += 16) {
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + j), b);
        b = _mm256_add_epi16(b, _mm256_set1_epi16(16));
      }
      out += 64;
      continue;
    }
    for (uint32_t j = 0; j < n; j += 8) {
      auto keep = static_cast<uint32_t>((word >> j) & 0xff);
      // The lanes kept, as bytes, widened and added to the first row.
      __m128i lanes = _mm_cvtepu8_epi16(
          _mm_loadl_epi64(reinterpret_cast<const __m128i*>(&kCompress[keep])));
      _mm_storeu_si128(reinterpret_cast<__m128i*>(out),
                       _mm_add_epi16(base, lanes));
      out += _mm_popcnt_u32(keep);
      base = _mm_add_epi16(base, _mm_set1_epi16(8));
    }
  }
  return static_cast<uint32_t>(out - o);
}

// Sums the rows of the `n` <= 2^11 whose bit is set in `valid`, if each is in
// [-2^51, 2^51), so that the sum can't overflow. Returns false, setting
// nothing, if any is not.
inline bool SumMasked(const int64_t* v,
                      const uint64_t* valid,
                      uint32_t n,
                      int64_t* sum) {
  const __m256i bias = _mm256_set1_epi64x(int64_t{1} << 51);
  const __m256i zero = _mm256_setzero_si256();
  __m256i acc = zero;
  __m256i range = zero;
  uint64_t r = 0;
  uint64_t total = 0;
  for (uint32_t row = 0; row < n; row += 64) {
    uint64_t bits = valid[row / 64];
    if (bits == 0) {
      continue;
    }
    if (n - row < 64) {
      for (uint32_t i = 0; row + i < n; ++i) {
        uint64_t x = static_cast<uint64_t>(v[row + i]) &
                     -static_cast<uint64_t>((bits >> i) & 1);
        r |= x + (uint64_t{1} << 51);
        total += x;
      }
      break;
    }
    // Shifting row i's bit to the top makes the lane negative if it is set.
    __m256i word = _mm256_set1_epi64x(static_cast<int64_t>(bits));
    __m256i shift = _mm256_setr_epi64x(63, 62, 61, 60);
    const __m256i four = _mm256_set1_epi64x(4);
    for (uint32_t j = 0; j < 64; j += 4) {
      __m256i keep = _mm256_cmpgt_epi64(zero, _mm256_sllv_epi64(word, shift));
      __m256i x = _mm256_and_si256(
          keep,
          _mm256_loadu_si256(reinterpret_cast<const __m256i*>(v + row + j)));
      acc = _mm256_add_epi64(acc, x);
      range = _mm256_or_si256(range, _mm256_add_epi64(x, bias));
      shift = _mm256_sub_epi64(shift, four);
    }
  }
  alignas(32) uint64_t lanes[4];
  _mm256_store_si256(reinterpret_cast<__m256i*>(lanes), range);
  r |= lanes[0] | lanes[1] | lanes[2] | lanes[3];
  if (r >> 52) {
    return false;
  }
  _mm256_store_si256(reinterpret_cast<__m256i*>(lanes), acc);
  total += lanes[0] + lanes[1] + lanes[2] + lanes[3];
  *sum = static_cast<int64_t>(total);
  return true;
}

// As scalar::MaxXor. With no nulls the compiler vectorizes the scalar loop as
// well; with them, each row's bit is moved to the top of its lane, as in
// SumMasked. AVX2 only compares signed values, so lanes hold the values with
// their top bit flipped, which orders them as unsigned.
inline uint64_t MaxXor(const int64_t* v,
                       const uint64_t* valid,
                       uint32_t rows,
                       uint64_t mask,
                       uint64_t best) {
  if (!valid) {
    return scalar::MaxXor(v, valid, rows, mask, best);
  }
  constexpr auto kTop = static_cast<int64_t>(uint64_t{1} << 63);
  const __m256i top = _mm256_set1_epi64x(kTop);
  const __m256i flip = _mm256_set1_epi64x(static_cast<int64_t>(mask) ^ kTop);
  const __m256i zero = _mm256_setzero_si256();
  const __m256i four = _mm256_set1_epi64x(4);
  // Four maxima, so that each compare doesn't wait on the one before.
  __m256i acc[4];
  for (__m256i& a : acc) {
    a = _mm256_set1_epi64x(static_cast<int64_t>(best) ^ kTop);
  }
  uint32_t row = 0;
  for (; row + 64 <= rows; row += 64) {
    __m256i word = _mm256_set1_epi64x(static_cast<int64_t>(valid[row / 64]));
    __m256i shift = _mm256_setr_epi64x(63, 62, 61, 60);
    for (uint32_t j = 0; j < 64; j += 4) {
      __m256i keep = _mm256_cmpgt_epi64(zero, _mm256_sllv_epi64(word, shift));
      __m256i x = _mm256_xor_si256(
          _mm256_loadu_si256(reinterpret_cast<const __m256i*>(v + row + j)),
          flip);
      // A null counts as zero, which is `top` with its top bit flipped.
      x = _mm256_blendv_epi8(top, x, keep);
      __m256i& a = acc[(j / 4) % 4];
      a = _mm256_blendv_epi8(a, x, _mm256_cmpgt_epi64(x, a));
      shift = _mm256_sub_epi64(shift, four);
    }
  }
  alignas(32) uint64_t lanes[16];
  for (uint32_t k = 0; k < 4; ++k) {
    _mm256_store_si256(reinterpret_cast<__m256i*>(lanes + 4 * k), acc[k]);
  }
  for (uint64_t lane : lanes) {
    lane ^= uint64_t{1} << 63;
    best = lane > best ? lane : best;
  }
  return scalar::MaxXor(v + row, valid + row / 64, rows - row, mask, best);
}

// No AVX2 versions: the compiler vectorizes the scalar loops as well, or AVX2
// lacks what would help, like 64-bit multiplications and conversions.
using scalar::BitsToBools;
using scalar::Blend;
using scalar::Divide;
using scalar::Multiply;
using scalar::SumSplit;

}  // namespace avx2
#if defined(__clang__)
#pragma clang attribute pop
#else
#pragma GCC pop_options
#endif

// ---------------------------------------------------------------------------
// AVX-512: comparisons give mask registers, which compressing stores and masked
// loads and stores take directly.
// ---------------------------------------------------------------------------
#if defined(__clang__)
#pragma clang attribute push(                                               \
    __attribute__((target("avx2,bmi,bmi2,popcnt,avx512f,avx512bw,avx512dq," \
                          "avx512vl,avx512vbmi2,avx512vpopcntdq"))),        \
    apply_to = function)
#else
#pragma GCC push_options
#pragma GCC target(                                   \
    "avx2,bmi,bmi2,popcnt,avx512f,avx512bw,avx512dq," \
    "avx512vl,avx512vbmi2,avx512vpopcntdq")
#endif
namespace avx512 {

template <Cmp C>
constexpr int IntPredicate() {
  return C == Cmp::kEq   ? _MM_CMPINT_EQ
         : C == Cmp::kNe ? _MM_CMPINT_NE
         : C == Cmp::kLt ? _MM_CMPINT_LT
         : C == Cmp::kLe ? _MM_CMPINT_LE
         : C == Cmp::kGt ? _MM_CMPINT_NLE
                         : _MM_CMPINT_NLT;
}

// As C++ compares: only != is true of a NaN.
template <Cmp C>
constexpr int DoublePredicate() {
  return C == Cmp::kEq   ? _CMP_EQ_OQ
         : C == Cmp::kNe ? _CMP_NEQ_UQ
         : C == Cmp::kLt ? _CMP_LT_OQ
         : C == Cmp::kLe ? _CMP_LE_OQ
         : C == Cmp::kGt ? _CMP_GT_OQ
                         : _CMP_GE_OQ;
}

template <typename T>
PERFETTO_ALWAYS_INLINE inline __m512i Splat(T value) {
  if constexpr (std::is_same_v<T, double>) {
    return _mm512_castpd_si512(_mm512_set1_pd(value));
  } else if constexpr (sizeof(T) == 8) {
    return _mm512_set1_epi64(value);
  } else {
    return _mm512_set1_epi32(static_cast<int32_t>(value));
  }
}

// Bit i of the result is whether value i of `a` compares true with `b`'s.
template <typename T, Cmp C>
PERFETTO_ALWAYS_INLINE inline uint32_t CompareVector(__m512i a, __m512i b) {
  if constexpr (std::is_same_v<T, uint32_t>) {
    return _mm512_cmp_epu32_mask(a, b, IntPredicate<C>());
  } else if constexpr (std::is_same_v<T, int32_t>) {
    return _mm512_cmp_epi32_mask(a, b, IntPredicate<C>());
  } else if constexpr (std::is_same_v<T, int64_t>) {
    return _mm512_cmp_epi64_mask(a, b, IntPredicate<C>());
  } else {
    return _mm512_cmp_pd_mask(_mm512_castsi512_pd(a), _mm512_castsi512_pd(b),
                              DoublePredicate<C>());
  }
}

PERFETTO_ALWAYS_INLINE inline __mmask16 FirstLanes(uint32_t n) {
  return static_cast<__mmask16>(_bzhi_u32(0xffff, n));
}

// The low `n` <= 64 bits set.
PERFETTO_ALWAYS_INLINE inline uint64_t FirstBits(uint32_t n) {
  return _bzhi_u64(~uint64_t{0}, n);
}

PERFETTO_ALWAYS_INLINE inline __m512i Iota32(uint32_t first) {
  return _mm512_add_epi32(
      _mm512_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15),
      _mm512_set1_epi32(static_cast<int32_t>(first)));
}

// Writes the lanes of `v` in `keep` to `out`, returning the end of them. All 16
// lanes of `out` may be written. Not a compressing store, which is microcoded
// on Zen 4.
PERFETTO_ALWAYS_INLINE inline uint32_t* Append(uint32_t* out,
                                               __mmask16 keep,
                                               __m512i v) {
  _mm512_storeu_si512(out, _mm512_maskz_compress_epi32(keep, v));
  return out + _mm_popcnt_u32(keep);
}

// As Append, writing only the lanes kept.
PERFETTO_ALWAYS_INLINE inline uint32_t* AppendExact(uint32_t* out,
                                                    __mmask16 keep,
                                                    __m512i v) {
  auto n = static_cast<uint32_t>(_mm_popcnt_u32(keep));
  _mm512_mask_storeu_epi32(out, FirstLanes(n),
                           _mm512_maskz_compress_epi32(keep, v));
  return out + n;
}

// Compares the 64 values from `data`.
template <typename T, Cmp C>
PERFETTO_ALWAYS_INLINE inline uint64_t CompareWord(const T* data,
                                                   __m512i value) {
  constexpr uint32_t kLanes = 64 / sizeof(T);
  // As avx2::CompareWord does: ask for the lines 4 KB ahead.
  for (uint32_t k = 0; k < 64 * sizeof(T); k += 64) {
    _mm_prefetch(reinterpret_cast<const char*>(data) + avx2::kPrefetchAhead + k,
                 _MM_HINT_T0);
  }
  uint64_t word = 0;
  for (uint32_t i = 0; i < 64; i += kLanes) {
    word |= uint64_t{CompareVector<T, C>(_mm512_loadu_si512(data + i), value)}
            << i;
  }
  return word;
}

// As avx2::Ops.
struct Ops {
  static uint32_t* Rows(uint32_t* out,
                        const uint64_t* keep,
                        uint32_t first,
                        uint32_t n);
  static uint32_t* Kept(uint32_t* out,
                        const uint64_t* keep,
                        const uint32_t* read,
                        uint32_t n);
  static void Gather(const uint32_t* data,
                     const uint32_t* idx,
                     uint32_t n,
                     uint32_t* out);
  static void Gather(const uint64_t* data,
                     const uint32_t* idx,
                     uint32_t n,
                     uint64_t* out);
  static uint32_t Expand(const uint32_t* packed,
                         const uint64_t* present,
                         uint32_t words,
                         uint32_t* out);
  static uint32_t Expand(const uint64_t* packed,
                         const uint64_t* present,
                         uint32_t words,
                         uint64_t* out);
  static bool Consecutive(const uint32_t* idx, uint32_t n);
};

PERFETTO_ALWAYS_INLINE inline __mmask16 Bits16(const uint64_t* keep,
                                               uint32_t j) {
  return static_cast<__mmask16>(keep[j / 64] >> (j % 64));
}

PERFETTO_TP_NOINLINE uint32_t* Ops::Rows(uint32_t* out,
                                         const uint64_t* keep,
                                         uint32_t first,
                                         uint32_t n) {
  __m512i rows = Iota32(first);
  uint32_t j = 0;
  for (; j + 16 <= n; j += 16) {
    out = Append(out, Bits16(keep, j), rows);
    rows = _mm512_add_epi32(rows, _mm512_set1_epi32(16));
  }
  if (j < n) {
    out = AppendExact(out, Bits16(keep, j) & FirstLanes(n - j), rows);
  }
  return out;
}

PERFETTO_TP_NOINLINE uint32_t* Ops::Kept(uint32_t* out,
                                         const uint64_t* keep,
                                         const uint32_t* read,
                                         uint32_t n) {
  uint32_t j = 0;
  for (; j + 16 <= n; j += 16) {
    out = Append(out, Bits16(keep, j), _mm512_loadu_si512(read + j));
  }
  if (j < n) {
    __mmask16 lanes = FirstLanes(n - j);
    out = AppendExact(out, Bits16(keep, j) & lanes,
                      _mm512_maskz_loadu_epi32(lanes, read + j));
  }
  return out;
}

// As avx2::ConsecutiveLanes, for 16 indices.
PERFETTO_ALWAYS_INLINE inline bool ConsecutiveLanes(__m512i idx,
                                                    uint32_t* first) {
  *first =
      static_cast<uint32_t>(_mm_cvtsi128_si32(_mm512_castsi512_si128(idx)));
  return _mm512_cmpneq_epi32_mask(idx, Iota32(*first)) == 0;
}

PERFETTO_TP_NOINLINE bool Ops::Consecutive(const uint32_t* idx, uint32_t n) {
  __m512i expected = Iota32(idx[0]);
  uint32_t j = 0;
  for (; j + 16 <= n; j += 16) {
    if (_mm512_cmpneq_epi32_mask(_mm512_loadu_si512(idx + j), expected)) {
      return false;
    }
    expected = _mm512_add_epi32(expected, _mm512_set1_epi32(16));
  }
  __mmask16 lanes = FirstLanes(n - j);
  return !_mm512_mask_cmpneq_epi32_mask(
      lanes, _mm512_maskz_loadu_epi32(lanes, idx + j), expected);
}

PERFETTO_TP_NOINLINE void Ops::Gather(const uint32_t* data,
                                      const uint32_t* idx,
                                      uint32_t n,
                                      uint32_t* out) {
  uint32_t j = 0;
  for (; j + 16 <= n; j += 16) {
    __m512i i = _mm512_loadu_si512(idx + j);
    uint32_t first;
    __m512i x = ConsecutiveLanes(i, &first)
                    ? _mm512_loadu_si512(data + first)
                    : _mm512_i32gather_epi32(i, data, 4);
    _mm512_storeu_si512(out + j, x);
  }
  if (j < n) {
    __mmask16 lanes = FirstLanes(n - j);
    __m512i i = _mm512_maskz_loadu_epi32(lanes, idx + j);
    _mm512_mask_storeu_epi32(
        out + j, lanes,
        _mm512_mask_i32gather_epi32(_mm512_setzero_si512(), lanes, i, data, 4));
  }
}

PERFETTO_TP_NOINLINE void Ops::Gather(const uint64_t* data,
                                      const uint32_t* idx,
                                      uint32_t n,
                                      uint64_t* out) {
  uint32_t j = 0;
  for (; j + 16 <= n; j += 16) {
    __m512i i = _mm512_loadu_si512(idx + j);
    uint32_t first;
    __m512i lo;
    __m512i hi;
    if (ConsecutiveLanes(i, &first)) {
      lo = _mm512_loadu_si512(data + first);
      hi = _mm512_loadu_si512(data + first + 8);
    } else {
      lo = _mm512_i32gather_epi64(_mm512_castsi512_si256(i), data, 8);
      hi = _mm512_i32gather_epi64(_mm512_extracti64x4_epi64(i, 1), data, 8);
    }
    _mm512_storeu_si512(out + j, lo);
    _mm512_storeu_si512(out + j + 8, hi);
  }
  if (j < n) {
    __mmask16 lanes = FirstLanes(n - j);
    __m512i i = _mm512_maskz_loadu_epi32(lanes, idx + j);
    auto lo_lanes = static_cast<__mmask8>(lanes);
    auto hi_lanes = static_cast<__mmask8>(lanes >> 8);
    const __m512i zero = _mm512_setzero_si512();
    _mm512_mask_storeu_epi64(
        out + j, lo_lanes,
        _mm512_mask_i32gather_epi64(zero, lo_lanes, _mm512_castsi512_si256(i),
                                    data, 8));
    _mm512_mask_storeu_epi64(
        out + j + 8, hi_lanes,
        _mm512_mask_i32gather_epi64(zero, hi_lanes,
                                    _mm512_extracti64x4_epi64(i, 1), data, 8));
  }
}

PERFETTO_TP_NOINLINE uint32_t Ops::Expand(const uint32_t* packed,
                                          const uint64_t* present,
                                          uint32_t words,
                                          uint32_t* out) {
  const uint32_t* start = packed;
  for (uint32_t w = 0; w < words; ++w) {
    if (present[w] == ~uint64_t{0}) {
      // All 64 rows have values: they are copied as they are.
      memcpy(out + 64 * w, packed, 64 * sizeof(*packed));
      packed += 64;
      continue;
    }
    for (uint32_t j = 0; j < 64; j += 16) {
      auto lanes = static_cast<__mmask16>(present[w] >> j);
      auto n = static_cast<uint32_t>(_mm_popcnt_u32(lanes));
      _mm512_storeu_si512(
          out + 64 * w + j,
          _mm512_maskz_expand_epi32(
              lanes, _mm512_maskz_loadu_epi32(FirstLanes(n), packed)));
      packed += n;
    }
  }
  return static_cast<uint32_t>(packed - start);
}

PERFETTO_TP_NOINLINE uint32_t Ops::Expand(const uint64_t* packed,
                                          const uint64_t* present,
                                          uint32_t words,
                                          uint64_t* out) {
  const uint64_t* start = packed;
  for (uint32_t w = 0; w < words; ++w) {
    if (present[w] == ~uint64_t{0}) {
      // All 64 rows have values: they are copied as they are.
      memcpy(out + 64 * w, packed, 64 * sizeof(*packed));
      packed += 64;
      continue;
    }
    for (uint32_t j = 0; j < 64; j += 8) {
      auto lanes = static_cast<__mmask8>(present[w] >> j);
      auto n = static_cast<uint32_t>(_mm_popcnt_u32(lanes));
      _mm512_storeu_si512(
          out + 64 * w + j,
          _mm512_maskz_expand_epi64(
              lanes, _mm512_maskz_loadu_epi64(
                         static_cast<__mmask8>(FirstLanes(n)), packed)));
      packed += n;
    }
  }
  return static_cast<uint32_t>(packed - start);
}

// As avx2::AndWords.
template <typename T, Cmp C>
PERFETTO_TP_NOINLINE void AndWords(const T* data,
                                   T value,
                                   uint64_t flip,
                                   uint32_t words,
                                   uint64_t* mask) {
  __m512i v = Splat(value);
  for (uint32_t w = 0; w < words; ++w) {
    mask[w] &= CompareWord<T, C>(data + 64 * w, v) ^ flip;
  }
}

// Which of `lanes` have the bit their index names set in `words`.
PERFETTO_ALWAYS_INLINE inline __mmask16 TestBits(const uint64_t* words,
                                                 __m512i idx,
                                                 __mmask16 lanes) {
  uint32_t first;
  if (ConsecutiveLanes(idx, &first)) {
    uint64_t bits = words[first / 64] >> (first % 64);
    if (first % 64 > 48) {
      bits |= words[first / 64 + 1] << (64 - first % 64);
    }
    return static_cast<__mmask16>(bits & lanes);
  }
  __m512i word = _mm512_mask_i32gather_epi32(
      _mm512_setzero_si512(), lanes, _mm512_srli_epi32(idx, 5), words, 4);
  // A rotate takes its count modulo 32.
  __m512i bit = _mm512_rolv_epi32(_mm512_set1_epi32(1), idx);
  return _mm512_mask_test_epi32_mask(lanes, word, bit);
}

// Keeps the indices whose bit in `words` is set, or clear if `invert`.
template <bool invert>
inline uint32_t* PackLeft(const uint64_t* words,
                          const uint32_t* begin,
                          const uint32_t* end,
                          uint32_t* target) {
  uint32_t* out = target;
  auto keep = [words](__m512i idx, __mmask16 lanes) PERFETTO_ALWAYS_INLINE {
    __mmask16 set = TestBits(words, idx, lanes);
    return invert ? static_cast<__mmask16>(set ^ lanes) : set;
  };
  for (; end - begin >= 16; begin += 16) {
    __m512i idx = _mm512_loadu_si512(begin);
    out = Append(out, keep(idx, 0xffff), idx);
  }
  if (begin != end) {
    __mmask16 lanes = FirstLanes(static_cast<uint32_t>(end - begin));
    __m512i idx = _mm512_maskz_loadu_epi32(lanes, begin);
    out = AppendExact(out, keep(idx, lanes), idx);
  }
  return out;
}

// Writes `base + i` for each bit i set in the `rows` bits of `words`, as
// uint32_t or uint16_t. `out` has room for `rows` rounded up to 32 entries.
// Returns how many were written.
inline uint32_t MaskToRows(const uint64_t* words, uint32_t rows, uint32_t* o) {
  uint32_t* out = o;
  __m512i v = Iota32(0);
  // Each word is read once: the stores may alias it.
  for (uint32_t i = 0; i < rows; i += 64) {
    uint64_t word = words[i / 64];
    uint32_t n = rows - i < 64 ? rows - i : 64;
    for (uint32_t j = 0; j < n; j += 16) {
      out = Append(out, static_cast<__mmask16>(word >> j), v);
      v = _mm512_add_epi32(v, _mm512_set1_epi32(16));
    }
  }
  return static_cast<uint32_t>(out - o);
}

PERFETTO_ALWAYS_INLINE inline __m512i Iota16() {
  return _mm512_set_epi16(31, 30, 29, 28, 27, 26, 25, 24, 23, 22, 21, 20, 19,
                          18, 17, 16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4,
                          3, 2, 1, 0);
}

inline uint32_t MaskToRows(const uint64_t* words, uint32_t rows, uint16_t* o) {
  uint16_t* out = o;
  __m512i v = Iota16();
  for (uint32_t i = 0; i < rows; i += 64) {
    uint64_t word = words[i / 64];
    uint32_t n = rows - i < 64 ? rows - i : 64;
    for (uint32_t j = 0; j < n; j += 32) {
      auto keep = static_cast<__mmask32>(word >> j);
      _mm512_storeu_si512(out, _mm512_maskz_compress_epi16(keep, v));
      out += _mm_popcnt_u32(keep);
      v = _mm512_add_epi16(v, _mm512_set1_epi16(32));
    }
  }
  return static_cast<uint32_t>(out - o);
}

// Sets each row of `o` from `x` where `take_x` has its bit set, else from `y`.
// T is 4 or 8 bytes.
template <typename T>
void Blend(const T* x,
           const T* y,
           const uint64_t* take_x,
           T* o,
           uint32_t rows) {
  constexpr uint32_t kLanes = 64 / sizeof(T);
  for (uint32_t r = 0; r < rows; r += kLanes) {
    uint32_t n = rows - r < kLanes ? rows - r : kLanes;
    auto take = static_cast<__mmask16>((take_x[r / 64] >> (r % 64)) &
                                       FirstBits(kLanes));
    __mmask16 lanes = FirstLanes(n);
    if constexpr (sizeof(T) == 4) {
      __m512i v = _mm512_maskz_loadu_epi32(lanes, y + r);
      v = _mm512_mask_loadu_epi32(v, lanes & take, x + r);
      _mm512_mask_storeu_epi32(o + r, lanes, v);
    } else {
      auto lanes8 = static_cast<__mmask8>(lanes);
      __m512i v = _mm512_maskz_loadu_epi64(lanes8, y + r);
      v = _mm512_mask_loadu_epi64(v, static_cast<__mmask8>(lanes & take),
                                  x + r);
      _mm512_mask_storeu_epi64(o + r, lanes8, v);
    }
  }
}

// Multiplies the first rows, stopping before any eight which might overflow.
// Returns how many rows were done, a multiple of eight.
inline uint32_t MultiplyPrefix(const int64_t* x,
                               const int64_t* y,
                               int64_t* o,
                               uint32_t first,
                               uint32_t rows) {
  // Rounding can't take a product which overflows below this.
  const __m512d limit = _mm512_set1_pd(0x1p62);
  uint32_t r = first;
  for (; r + 8 <= rows; r += 8) {
    __m512i a = _mm512_loadu_si512(x + r);
    __m512i b = _mm512_loadu_si512(y + r);
    __m512d product =
        _mm512_mul_pd(_mm512_cvtepi64_pd(a), _mm512_cvtepi64_pd(b));
    if (_mm512_cmp_pd_mask(_mm512_abs_pd(product), limit, _CMP_NLT_UQ)) {
      break;
    }
    _mm512_storeu_si512(o + r, _mm512_mullo_epi64(a, b));
  }
  return r;
}

// Divides the first rows, or takes their remainders, stopping before any eight
// with a value of 2^53 or more in magnitude. Dividing by zero gives what
// dividing by one does. Returns how many rows were done.
//
// Below 2^53 both values are exact as doubles, and the quotient can't round up
// to an integer it is below: that is at least 1/|y| away, and half the gap
// between doubles there is less, as |x| + |y| < 2^54.
inline uint32_t DividePrefix(const int64_t* x,
                             const int64_t* y,
                             int64_t* o,
                             uint32_t first,
                             uint32_t rows,
                             bool remainder) {
  const __m512i zero = _mm512_setzero_si512();
  const __m512i one = _mm512_set1_epi64(1);
  const __m512i limit = _mm512_set1_epi64(int64_t{1} << 53);
  uint32_t r = first;
  for (; r + 8 <= rows; r += 8) {
    __m512i a = _mm512_loadu_si512(x + r);
    __m512i b = _mm512_loadu_si512(y + r);
    b = _mm512_mask_mov_epi64(b, _mm512_cmpeq_epi64_mask(b, zero), one);
    __m512i largest =
        _mm512_max_epu64(_mm512_abs_epi64(a), _mm512_abs_epi64(b));
    if (_mm512_cmpge_epu64_mask(largest, limit)) {
      break;
    }
    __m512i q = _mm512_cvttpd_epi64(
        _mm512_div_pd(_mm512_cvtepi64_pd(a), _mm512_cvtepi64_pd(b)));
    if (remainder) {
      q = _mm512_sub_epi64(a, _mm512_mullo_epi64(q, b));
    }
    _mm512_storeu_si512(o + r, q);
  }
  return r;
}

// Sets row r of `o` to bit r of `words`, as 0 or 1. `o` has room for `rows`
// rounded up to 8.
inline void BitsToBools(const uint64_t* words, uint32_t rows, int64_t* o) {
  for (uint32_t r = 0; r < rows; r += 8) {
    auto bits = static_cast<__mmask8>(words[r / 64] >> (r % 64));
    _mm512_storeu_si512(o + r, _mm512_maskz_set1_epi64(bits, 1));
  }
}

// As scalar::SumSplit.
inline void SumSplit(const int64_t* v,
                     const uint64_t* valid,
                     uint32_t n,
                     int64_t* high,
                     uint64_t* low) {
  const __m512i low_bits = _mm512_set1_epi64(0xffffffff);
  // Four vectors at a time, each summed apart, so no addition waits on the
  // one before.
  __m512i h[4], l[4];
  for (uint32_t k = 0; k < 4; ++k) {
    h[k] = l[k] = _mm512_setzero_si512();
  }
  uint32_t i = 0;
  for (; i + 32 <= n; i += 32) {
    auto keep = valid ? static_cast<uint32_t>(valid[i / 64] >> (i % 64)) : ~0u;
    for (uint32_t k = 0; k < 4; ++k) {
      __m512i x = _mm512_maskz_loadu_epi64(
          static_cast<__mmask8>(keep >> (8 * k)), v + i + 8 * k);
      h[k] = _mm512_add_epi64(h[k], _mm512_srai_epi64(x, 32));
      l[k] = _mm512_add_epi64(l[k], _mm512_and_si512(x, low_bits));
    }
  }
  for (; i < n; i += 8) {
    auto lanes = static_cast<__mmask8>(FirstLanes(n - i < 8 ? n - i : 8));
    if (valid) {
      lanes &= static_cast<__mmask8>(valid[i / 64] >> (i % 64));
    }
    __m512i x = _mm512_maskz_loadu_epi64(lanes, v + i);
    h[0] = _mm512_add_epi64(h[0], _mm512_srai_epi64(x, 32));
    l[0] = _mm512_add_epi64(l[0], _mm512_and_si512(x, low_bits));
  }
  __m512i hs = _mm512_add_epi64(_mm512_add_epi64(h[0], h[1]),
                                _mm512_add_epi64(h[2], h[3]));
  __m512i ls = _mm512_add_epi64(_mm512_add_epi64(l[0], l[1]),
                                _mm512_add_epi64(l[2], l[3]));
  *high += _mm512_reduce_add_epi64(hs);
  *low += static_cast<uint64_t>(_mm512_reduce_add_epi64(ls));
}

// As scalar::SumMasked.
inline bool SumMasked(const int64_t* v,
                      const uint64_t* valid,
                      uint32_t n,
                      int64_t* sum) {
  const __m512i bias = _mm512_set1_epi64(int64_t{1} << 51);
  __m512i acc = _mm512_setzero_si512();
  __m512i range = _mm512_setzero_si512();
  for (uint32_t row = 0; row < n; row += 64) {
    uint64_t bits = valid[row / 64];
    if (n - row < 64) {
      bits &= FirstBits(n - row);
    }
    for (uint32_t j = 0; j < 64 && bits >> j; j += 8) {
      auto keep = static_cast<__mmask8>(bits >> j);
      __m512i x = _mm512_maskz_loadu_epi64(keep, v + row + j);
      acc = _mm512_add_epi64(acc, x);
      range = _mm512_or_si512(range, _mm512_add_epi64(x, bias));
    }
  }
  if (static_cast<uint64_t>(_mm512_reduce_or_epi64(range)) >> 52) {
    return false;
  }
  *sum = _mm512_reduce_add_epi64(acc);
  return true;
}

// The unsigned maximum of `best` and each of the `n` values of `v` XORed with
// `mask`, as MIN and MAX keep their states. Rows whose bit in `valid`, if not
// null, is clear count as zero.
inline uint64_t MaxXor(const int64_t* v,
                       const uint64_t* valid,
                       uint32_t n,
                       uint64_t mask,
                       uint64_t best) {
  const __m512i m = _mm512_set1_epi64(static_cast<int64_t>(mask));
  __m512i acc[4];
  for (uint32_t k = 0; k < 4; ++k) {
    acc[k] = _mm512_setzero_si512();
  }
  uint32_t i = 0;
  for (; i + 32 <= n; i += 32) {
    auto keep = valid ? static_cast<uint32_t>(valid[i / 64] >> (i % 64)) : ~0u;
    for (uint32_t k = 0; k < 4; ++k) {
      __m512i x = _mm512_maskz_xor_epi64(static_cast<__mmask8>(keep >> (8 * k)),
                                         _mm512_loadu_si512(v + i + 8 * k), m);
      acc[k] = _mm512_max_epu64(acc[k], x);
    }
  }
  for (; i < n; i += 8) {
    auto lanes = static_cast<__mmask8>(FirstLanes(n - i < 8 ? n - i : 8));
    auto keep = valid ? static_cast<__mmask8>(valid[i / 64] >> (i % 64))
                      : static_cast<__mmask8>(0xff);
    __m512i x = _mm512_maskz_xor_epi64(
        lanes & keep, _mm512_maskz_loadu_epi64(lanes, v + i), m);
    acc[0] = _mm512_max_epu64(acc[0], x);
  }
  __m512i all = _mm512_max_epu64(_mm512_max_epu64(acc[0], acc[1]),
                                 _mm512_max_epu64(acc[2], acc[3]));
  uint64_t top = _mm512_reduce_max_epu64(all);
  return top > best ? top : best;
}

// Runs `vector(r)`, which does rows from `r` and returns where it stopped, and
// `scalar(r)` for the eight rows there, or those left. False if one of those
// did not fit.
template <typename Vector, typename Scalar>
bool VectorOrScalar(uint32_t rows, Vector vector, Scalar scalar) {
  bool fits = true;
  for (uint32_t r = 0; r < rows;) {
    r = vector(r);
    for (uint32_t end = r + 8 < rows ? r + 8 : rows; r < end; ++r) {
      fits &= scalar(r);
    }
  }
  return fits;
}

inline bool Multiply(const int64_t* x,
                     const int64_t* y,
                     int64_t* o,
                     uint32_t rows) {
  return VectorOrScalar(
      rows, [&](uint32_t r) { return MultiplyPrefix(x, y, o, r, rows); },
      [&](uint32_t r) { return base::CheckedMul(x[r], y[r], &o[r]); });
}

inline bool Divide(const int64_t* x,
                   const int64_t* y,
                   int64_t* o,
                   uint32_t rows,
                   bool remainder) {
  return VectorOrScalar(
      rows,
      [&](uint32_t r) { return DividePrefix(x, y, o, r, rows, remainder); },
      [&](uint32_t r) {
        return scalar::Div(x[r], y[r] == 0 ? 1 : y[r], remainder, &o[r]);
      });
}

}  // namespace avx512
#if defined(__clang__)
#pragma clang attribute pop
#else
#pragma GCC pop_options
#endif

// The vector versions of the comparison kernels, written once for both levels:
// `Ops` are the level's steps which don't depend on the comparison, and
// `and_words` its AndWords for the comparison, the only code compiled for each.
// It is called for up to a block of rows at a time, so the call costs little.
namespace words {

template <typename T>
using AndWordsFn = void (*)(const T*, T, uint64_t, uint32_t, uint64_t*);

inline constexpr uint32_t kBlock = 1024;

// `data`, or if fewer than 64 values remain, a copy of them in `buffer`, so
// that whole words can always be read.
template <typename T>
const T* Whole(const T* data, uint32_t n, Raw<T>* buffer) {
  if (PERFETTO_LIKELY(n == 64)) {
    return data;
  }
  memset(buffer, 0, 64 * sizeof(T));
  memcpy(buffer, data, n * sizeof(T));
  return reinterpret_cast<const T*>(buffer);
}

inline uint64_t Flip(bool invert) {
  return invert ? ~uint64_t{0} : 0;
}

// ANDs into `keep` whether each of the `n` values from `data` compares true.
template <typename T>
void AndRun(AndWordsFn<T> and_words,
            const T* data,
            uint32_t n,
            T value,
            bool invert,
            uint64_t* keep) {
  uint32_t full = n / 64;
  and_words(data, value, Flip(invert), full, keep);
  if (n % 64) {
    Raw<T> last[64];
    and_words(Whole(data + 64 * full, n % 64, last), value, Flip(invert), 1,
              keep + full);
    keep[full] &= FirstBits(n % 64);
  }
}

// Rows [begin, end) whose value compares true.
template <typename Ops, typename T>
PERFETTO_TP_NOINLINE uint32_t* FilterRange(AndWordsFn<T> and_words,
                                           const T* data,
                                           uint32_t begin,
                                           uint32_t end,
                                           uint32_t* out,
                                           T value,
                                           bool invert) {
  uint64_t keep[kBlock / 64];
  for (uint32_t i = begin; i < end; i += kBlock) {
    uint32_t n = std::min(end - i, kBlock);
    std::fill_n(keep, (n + 63) / 64, ~uint64_t{0});
    AndRun(and_words, data + i, n, value, invert, keep);
    out = Ops::Rows(out, keep, i, n);
  }
  return out;
}

// Keeps the indices at [begin, end) whose value compares true, and the entries
// of `output` in step with them.
template <typename Ops, typename T>
PERFETTO_TP_NOINLINE uint32_t* Filter(AndWordsFn<T> and_words,
                                      const T* data,
                                      const uint32_t* begin,
                                      const uint32_t* end,
                                      uint32_t* output,
                                      T value,
                                      bool invert) {
  uint64_t keep[kBlock / 64];
  Raw<T> values[kBlock];
  const uint32_t* read = output;
  uint32_t* out = output;
  while (begin != end) {
    auto n = static_cast<uint32_t>(
        std::min<ptrdiff_t>(end - begin, static_cast<ptrdiff_t>(kBlock)));
    std::fill_n(keep, (n + 63) / 64, ~uint64_t{0});
    if (Ops::Consecutive(begin, n)) {
      // As often, as after a filter which kept most rows: compare in place.
      AndRun(and_words, data + *begin, n, value, invert, keep);
    } else {
      // Gathered into a buffer with room for whole words: the rest of the
      // last is cleared, and its bits past `n` with it.
      uint32_t words = (n + 63) / 64;
      Ops::Gather(reinterpret_cast<const Raw<T>*>(data), begin, n, values);
      memset(values + n, 0, (64 * words - n) * sizeof(T));
      and_words(reinterpret_cast<const T*>(values), value, Flip(invert), words,
                keep);
      keep[words - 1] &= FirstBits(n - 64 * (words - 1));
    }
    out = Ops::Kept(out, keep, read, n);
    begin += n;
    read += n;
  }
  return out;
}

// ANDs into `mask` whether each of `rows` values from `data` compares true.
template <typename Ops, typename T>
PERFETTO_TP_NOINLINE void AndCompare(AndWordsFn<T> and_words,
                                     const T* data,
                                     T value,
                                     bool invert,
                                     uint32_t rows,
                                     uint64_t* mask) {
  AndRun(and_words, data, rows, value, invert, mask);
}

// As AndCompare, for a column storing only the values of the rows in `valid`,
// the first of them at `packed`. Rows not in `valid` compare false.
template <typename Ops, typename T>
PERFETTO_TP_NOINLINE void AndCompareSparse(AndWordsFn<T> and_words,
                                           const T* packed,
                                           const uint64_t* valid,
                                           T value,
                                           bool invert,
                                           uint32_t rows,
                                           uint64_t* mask) {
  // Expand writes every row of the words it is given; those without values
  // are never kept.
  Raw<T> expanded[kBlock];
  uint64_t present[kBlock / 64];
  for (uint32_t i = 0; i < rows; i += kBlock) {
    uint32_t n = std::min(rows - i, kBlock);
    uint32_t words = (n + 63) / 64;
    uint64_t* m = mask + i / 64;
    bool any = false;
    bool full = n % 64 == 0;
    uint32_t count = 0;
    for (uint32_t w = 0; w < words; ++w) {
      present[w] = valid[i / 64 + w] & FirstBits(std::min(n - 64 * w, 64u));
      any |= m[w] != 0;
      full &= present[w] == ~uint64_t{0};
      count += static_cast<uint32_t>(__builtin_popcountll(present[w]));
    }
    if (!any) {
      packed += count;
    } else if (full) {
      // Every row has a value, stored in order: compare them as dense ones.
      and_words(packed, value, Flip(invert), words, m);
      packed += count;
    } else {
      packed += Ops::Expand(reinterpret_cast<const Raw<T>*>(packed), present,
                            words, expanded);
      and_words(reinterpret_cast<const T*>(expanded), value, Flip(invert),
                words, m);
      for (uint32_t w = 0; w < words; ++w) {
        m[w] &= present[w];
      }
    }
  }
}

}  // namespace words

#endif  // PERFETTO_TP_X64_KERNELS()

// ---------------------------------------------------------------------------
// Which level the CPU has.
// ---------------------------------------------------------------------------

Level DetectCpu() {
#if PERFETTO_TP_X64_KERNELS()
  unsigned a = 0, b = 0, c = 0, d = 0;
  if (!__get_cpuid_count(1, 0, &a, &b, &c, &d)) {
    return Level::kScalar;
  }
  bool popcnt = c & (1u << 23);
  bool osxsave = c & (1u << 27);
  bool avx = c & (1u << 28);
  if (!popcnt || !osxsave || !avx) {
    return Level::kScalar;
  }
  // Which registers the OS saves on a context switch: those of SSE and AVX,
  // then the AVX-512 masks and both halves of the ZMM registers.
  uint32_t lo = 0, hi = 0;
  __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
  uint64_t xcr0 = (uint64_t{hi} << 32) | lo;
  constexpr uint64_t kYmm = 0x6;
  constexpr uint64_t kZmm = 0xe0;
  if ((xcr0 & kYmm) != kYmm || !__get_cpuid_count(7, 0, &a, &b, &c, &d)) {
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
#else
  return Level::kScalar;
#endif
}

// The CPU's level, capped by PERFETTO_TP_SIMD_LEVEL.
Level Detect() {
  Level level = DetectCpu();
  if (const char* want = getenv("PERFETTO_TP_SIMD_LEVEL")) {
    Level cap = strcmp(want, "scalar") == 0 ? Level::kScalar
                : strcmp(want, "avx2") == 0 ? Level::kAvx2
                                            : Level::kAvx512;
    level = cap < level ? cap : level;
  }
  return level;
}

// The level used, or -1 until it is first asked for.
std::atomic<int> g_level{-1};

// Calls the widest version of a kernel the CPU has:
// PERFETTO_TP_DISPATCH(F<T>(x, y)) calls avx512::F<T>(x, y), avx2::F<T>(x, y)
// or scalar::F<T>(x, y).
#if PERFETTO_TP_X64_KERNELS()
#define PERFETTO_TP_DISPATCH(...) \
  switch (CurrentLevel()) {       \
    case Level::kAvx512:          \
      return avx512::__VA_ARGS__; \
    case Level::kAvx2:            \
      return avx2::__VA_ARGS__;   \
    case Level::kScalar:          \
      break;                      \
  }                               \
  return scalar::__VA_ARGS__

// As PERFETTO_TP_DISPATCH for the comparison kernels, which are written once
// for both vector levels: PERFETTO_TP_DISPATCH_CMP(F, x, y) calls
// words::F<avx512::Ops>(avx512::AndWords<T, C>, x, y), its avx2 version or
// scalar::F<T, C>(x, y).
#define PERFETTO_TP_DISPATCH_CMP(F, ...)                                  \
  switch (CurrentLevel()) {                                               \
    case Level::kAvx512:                                                  \
      return words::F<avx512::Ops>(&avx512::AndWords<T, C>, __VA_ARGS__); \
    case Level::kAvx2:                                                    \
      return words::F<avx2::Ops>(&avx2::AndWords<T, C>, __VA_ARGS__);     \
    case Level::kScalar:                                                  \
      break;                                                              \
  }                                                                       \
  return scalar::F<T, C>(__VA_ARGS__)
#else
#define PERFETTO_TP_DISPATCH(...) return scalar::__VA_ARGS__
#define PERFETTO_TP_DISPATCH_CMP(F, ...) return scalar::F<T, C>(__VA_ARGS__)
#endif

// The comparisons the kernels are compiled for: each other is one of these
// with its result inverted. Doubles need <= and >= too: neither is the inverse
// of > or < for a NaN, for which only != is true.
template <typename T>
inline constexpr bool kHasOwnLeGe = std::is_same_v<T, double>;

// Equality is the same for signed and unsigned values: unsigned ones are
// compared as signed.
template <typename T>
inline constexpr bool kHasOwnEq = !std::is_same_v<T, uint32_t>;

bool IsEquality(Cmp cmp) {
  return cmp == Cmp::kEq || cmp == Cmp::kNe;
}

// Calls `f(C, invert)`, with C one of the comparisons compiled for T as a
// compile time constant, so that `cmp` is C, inverted if `invert`.
template <typename T, typename F>
auto WithCmp(Cmp cmp, F f) {
  using C = Cmp;
  switch (cmp) {
    case C::kEq:
    case C::kNe:
      if constexpr (kHasOwnEq<T>) {
        return f(std::integral_constant<C, C::kEq>(), cmp == C::kNe);
      }
      break;
    case C::kLt:
      return f(std::integral_constant<C, C::kLt>(), false);
    case C::kGe:
      if constexpr (kHasOwnLeGe<T>) {
        return f(std::integral_constant<C, C::kGe>(), false);
      } else {
        return f(std::integral_constant<C, C::kLt>(), true);
      }
    case C::kGt:
      return f(std::integral_constant<C, C::kGt>(), false);
    case C::kLe:
      if constexpr (kHasOwnLeGe<T>) {
        return f(std::integral_constant<C, C::kLe>(), false);
      } else {
        return f(std::integral_constant<C, C::kGt>(), true);
      }
    case C::kNone:
      break;
  }
  PERFETTO_FATAL("Not a comparison");
}

}  // namespace

// ---------------------------------------------------------------------------
// simd.h
// ---------------------------------------------------------------------------

Level CurrentLevel() {
  int level = g_level.load(std::memory_order_relaxed);
  if (PERFETTO_UNLIKELY(level < 0)) {
    level = static_cast<int>(Detect());
    g_level.store(level, std::memory_order_relaxed);
  }
  return static_cast<Level>(level);
}

Level SetLevelForTesting(Level level) {
  Level cpu = Detect();
  level = level < cpu ? level : cpu;
  g_level.store(static_cast<int>(level), std::memory_order_relaxed);
  return level;
}

template <typename T>
uint32_t* Filter(Cmp cmp,
                 const T* data,
                 const uint32_t* begin,
                 const uint32_t* end,
                 uint32_t* output,
                 T value) {
  if constexpr (!kHasOwnEq<T>) {
    if (IsEquality(cmp)) {
      return Filter<int32_t>(cmp, reinterpret_cast<const int32_t*>(data), begin,
                             end, output, static_cast<int32_t>(value));
    }
  }
  return WithCmp<T>(cmp, [&](auto c, bool invert) -> uint32_t* {
    constexpr Cmp C = decltype(c)::value;
    PERFETTO_TP_DISPATCH_CMP(Filter, data, begin, end, output, value, invert);
  });
}

template <typename T>
uint32_t* FilterRange(Cmp cmp,
                      const T* data,
                      uint32_t begin,
                      uint32_t end,
                      uint32_t* out,
                      T value) {
  if constexpr (!kHasOwnEq<T>) {
    if (IsEquality(cmp)) {
      return FilterRange<int32_t>(cmp, reinterpret_cast<const int32_t*>(data),
                                  begin, end, out, static_cast<int32_t>(value));
    }
  }
  return WithCmp<T>(cmp, [&](auto c, bool invert) -> uint32_t* {
    constexpr Cmp C = decltype(c)::value;
    PERFETTO_TP_DISPATCH_CMP(FilterRange, data, begin, end, out, value, invert);
  });
}

template <typename T>
void AndCompare(Cmp cmp,
                const T* data,
                T value,
                uint32_t rows,
                uint64_t* mask) {
  if constexpr (!kHasOwnEq<T>) {
    if (IsEquality(cmp)) {
      return AndCompare<int32_t>(cmp, reinterpret_cast<const int32_t*>(data),
                                 static_cast<int32_t>(value), rows, mask);
    }
  }
  WithCmp<T>(cmp, [&](auto c, bool invert) {
    constexpr Cmp C = decltype(c)::value;
    PERFETTO_TP_DISPATCH_CMP(AndCompare, data, value, invert, rows, mask);
  });
}

template <typename T>
void AndCompareSparse(Cmp cmp,
                      const T* packed,
                      const uint64_t* valid,
                      T value,
                      uint32_t rows,
                      uint64_t* mask) {
  if constexpr (!kHasOwnEq<T>) {
    if (IsEquality(cmp)) {
      return AndCompareSparse<int32_t>(
          cmp, reinterpret_cast<const int32_t*>(packed), valid,
          static_cast<int32_t>(value), rows, mask);
    }
  }
  WithCmp<T>(cmp, [&](auto c, bool invert) {
    constexpr Cmp C = decltype(c)::value;
    PERFETTO_TP_DISPATCH_CMP(AndCompareSparse, packed, valid, value, invert,
                             rows, mask);
  });
}

#define PERFETTO_TP_INSTANTIATE(T)                                     \
  template uint32_t* Filter<T>(Cmp, const T*, const uint32_t*,         \
                               const uint32_t*, uint32_t*, T);         \
  template uint32_t* FilterRange<T>(Cmp, const T*, uint32_t, uint32_t, \
                                    uint32_t*, T);                     \
  template void AndCompare<T>(Cmp, const T*, T, uint32_t, uint64_t*);  \
  template void AndCompareSparse<T>(Cmp, const T*, const uint64_t*, T, \
                                    uint32_t, uint64_t*)
PERFETTO_TP_INSTANTIATE(uint32_t);
PERFETTO_TP_INSTANTIATE(int32_t);
PERFETTO_TP_INSTANTIATE(int64_t);
PERFETTO_TP_INSTANTIATE(double);
#undef PERFETTO_TP_INSTANTIATE

uint32_t* PackLeft(bool invert,
                   const uint64_t* words,
                   const uint32_t* begin,
                   const uint32_t* end,
                   uint32_t* target) {
  if (invert) {
    PERFETTO_TP_DISPATCH(PackLeft<true>(words, begin, end, target));
  }
  PERFETTO_TP_DISPATCH(PackLeft<false>(words, begin, end, target));
}

uint32_t MaskToRows(const uint64_t* words, uint32_t rows, uint32_t* out) {
  PERFETTO_TP_DISPATCH(MaskToRows(words, rows, out));
}

uint32_t MaskToRows(const uint64_t* words, uint32_t rows, uint16_t* out) {
  PERFETTO_TP_DISPATCH(MaskToRows(words, rows, out));
}

void NonZeroMask(const int64_t* x, uint32_t rows, uint64_t* mask) {
  for (uint32_t i = 0; i < rows; i += 64) {
    mask[i / 64] = FirstBits(rows - i);
  }
  AndCompare<int64_t>(Cmp::kNe, x, 0, rows, mask);
}

void BitsToBools(const uint64_t* words, uint32_t rows, int64_t* o) {
  PERFETTO_TP_DISPATCH(BitsToBools(words, rows, o));
}

template <typename T>
void Blend(const T* x,
           const T* y,
           const uint64_t* take_x,
           T* o,
           uint32_t rows) {
  PERFETTO_TP_DISPATCH(Blend<T>(x, y, take_x, o, rows));
}
template void Blend<uint32_t>(const uint32_t*,
                              const uint32_t*,
                              const uint64_t*,
                              uint32_t*,
                              uint32_t);
template void Blend<int64_t>(const int64_t*,
                             const int64_t*,
                             const uint64_t*,
                             int64_t*,
                             uint32_t);

bool Multiply(const int64_t* x, const int64_t* y, int64_t* o, uint32_t rows) {
  PERFETTO_TP_DISPATCH(Multiply(x, y, o, rows));
}

bool Divide(const int64_t* x,
            const int64_t* y,
            int64_t* o,
            uint32_t rows,
            bool remainder) {
  PERFETTO_TP_DISPATCH(Divide(x, y, o, rows, remainder));
}

bool SumMasked(const int64_t* v,
               const uint64_t* valid,
               uint32_t rows,
               int64_t* sum) {
  PERFETTO_TP_DISPATCH(SumMasked(v, valid, rows, sum));
}

void SumSplit(const int64_t* v,
              const uint64_t* valid,
              uint32_t rows,
              int64_t* high,
              uint64_t* low) {
  PERFETTO_TP_DISPATCH(SumSplit(v, valid, rows, high, low));
}

uint64_t MaxXor(const int64_t* v,
                const uint64_t* valid,
                uint32_t rows,
                uint64_t mask,
                uint64_t best) {
  PERFETTO_TP_DISPATCH(MaxXor(v, valid, rows, mask, best));
}

#undef PERFETTO_TP_DISPATCH
#undef PERFETTO_TP_DISPATCH_CMP
#undef PERFETTO_TP_FALLBACK
#undef PERFETTO_TP_UNUSED_FALLBACK
#undef PERFETTO_TP_NOINLINE

}  // namespace perfetto::trace_processor::core::simd
