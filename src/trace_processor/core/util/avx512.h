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

#ifndef SRC_TRACE_PROCESSOR_CORE_UTIL_AVX512_H_
#define SRC_TRACE_PROCESSOR_CORE_UTIL_AVX512_H_

// AVX-512 versions of the loops which keep some rows of many. Called through
// simd.h, only on CPUs which have the instructions (simd::Level::kAvx512).
#include "src/trace_processor/core/util/simd_common.h"

#if PERFETTO_TP_SIMD()

#include <immintrin.h>

#include <cstdint>
#include <functional>
#include <type_traits>

#include "perfetto/base/compiler.h"
#include "perfetto/public/compiler.h"

// Each definition below is compiled for these instructions, whatever the
// build targets: it is called only on CPUs with them (see simd.h).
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

namespace perfetto::trace_processor::core::avx512 {

using simd::Cmp;
using simd::kCmpOf;
using simd::kComparable;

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

// Compares up to 16 values from `data`; the lanes not in `lanes` aren't read.
template <typename T, Cmp C>
PERFETTO_ALWAYS_INLINE inline __mmask16 CompareLanes(const T* data,
                                                     __m512i value,
                                                     __mmask16 lanes) {
  if constexpr (sizeof(T) == 4) {
    __m512i v = _mm512_maskz_loadu_epi32(lanes, data);
    return static_cast<__mmask16>(CompareVector<T, C>(v, value) & lanes);
  } else {
    __m512i lo = _mm512_maskz_loadu_epi64(static_cast<__mmask8>(lanes), data);
    __m512i hi =
        _mm512_maskz_loadu_epi64(static_cast<__mmask8>(lanes >> 8), data + 8);
    return static_cast<__mmask16>(
        (CompareVector<T, C>(lo, value) | CompareVector<T, C>(hi, value) << 8) &
        lanes);
  }
}

// Compares the `n` <= 64 values from `data`.
template <typename T, Cmp C>
PERFETTO_ALWAYS_INLINE inline uint64_t CompareWord(const T* data,
                                                   __m512i value,
                                                   uint32_t n) {
  constexpr uint32_t kLanes = 64 / sizeof(T);
  uint64_t word = 0;
  if (PERFETTO_LIKELY(n == 64)) {
#ifndef PERFETTO_TP_NO_PREFETCH
    // As in avx2.h: ask for the lines 4 KB ahead.
    for (uint32_t k = 0; k < 64 * sizeof(T); k += 64) {
      _mm_prefetch(reinterpret_cast<const char*>(data) + 4096 + k, _MM_HINT_T0);
    }
#endif
    for (uint32_t i = 0; i < 64; i += kLanes) {
      word |= uint64_t{CompareVector<T, C>(_mm512_loadu_si512(data + i), value)}
              << i;
    }
    return word;
  }
  for (uint32_t i = 0; i < n; i += 16) {
    word |= uint64_t{CompareLanes<T, C>(data + i, value,
                                        FirstLanes(n - i < 16 ? n - i : 16))}
            << i;
  }
  return word;
}

// Rows [begin, end) whose value compares true.
template <typename T, Cmp C>
inline uint32_t* FilterRange(const T* data,
                             uint32_t begin,
                             uint32_t end,
                             uint32_t* out,
                             T value) {
  __m512i v = Splat(value);
  __m512i rows = Iota32(begin);
  const __m512i step = _mm512_set1_epi32(16);
  uint32_t i = begin;
  // `out` never gets ahead of `i`, so whole vectors fit until the last.
  for (; i + 16 <= end; i += 16) {
    out = Append(out, CompareLanes<T, C>(data + i, v, 0xffff), rows);
    rows = _mm512_add_epi32(rows, step);
  }
  if (i < end) {
    out = AppendExact(out, CompareLanes<T, C>(data + i, v, FirstLanes(end - i)),
                      rows);
  }
  return out;
}

// Runs `test(indices, lanes)`, giving the lanes to keep, over [begin, end), and
// keeps the entries of `output` in step with them.
template <typename Test>
PERFETTO_ALWAYS_INLINE inline uint32_t* FilterIndices(const uint32_t* begin,
                                                      const uint32_t* end,
                                                      uint32_t* output,
                                                      Test test) {
  const uint32_t* read = output;
  uint32_t* out = output;
  for (; end - begin >= 16; begin += 16, read += 16) {
    __m512i indices = _mm512_loadu_si512(begin);
    __m512i kept = _mm512_loadu_si512(read);
    out = Append(out, test(indices, __mmask16{0xffff}), kept);
  }
  if (begin != end) {
    __mmask16 lanes = FirstLanes(static_cast<uint32_t>(end - begin));
    __m512i indices = _mm512_maskz_loadu_epi32(lanes, begin);
    __m512i kept = _mm512_maskz_loadu_epi32(lanes, read);
    out = AppendExact(out, test(indices, lanes), kept);
  }
  return out;
}

// Whether the 16 indices are consecutive. They often are, as a filter usually
// follows an iota or one which kept most rows, and loading a run of values is
// several times faster than gathering them.
PERFETTO_ALWAYS_INLINE inline bool Consecutive(__m512i idx, uint32_t* first) {
  *first =
      static_cast<uint32_t>(_mm_cvtsi128_si32(_mm512_castsi512_si128(idx)));
  return _mm512_cmpneq_epi32_mask(idx, Iota32(*first)) == 0;
}

// The indices are gathered as signed, so must be below 2^31.
template <typename T, Cmp C>
inline uint32_t* Filter(const T* data,
                        const uint32_t* begin,
                        const uint32_t* end,
                        uint32_t* output,
                        T value) {
  __m512i v = Splat(value);
  return FilterIndices(
      begin, end, output,
      [data, v](__m512i idx, __mmask16 lanes) PERFETTO_ALWAYS_INLINE {
        uint32_t first;
        if (Consecutive(idx, &first)) {
          return CompareLanes<T, C>(data + first, v, lanes);
        }
        const __m512i zero = _mm512_setzero_si512();
        if constexpr (sizeof(T) == 4) {
          __m512i x = _mm512_mask_i32gather_epi32(zero, lanes, idx, data, 4);
          return static_cast<__mmask16>(CompareVector<T, C>(x, v) & lanes);
        } else {
          __m512i lo =
              _mm512_mask_i32gather_epi64(zero, static_cast<__mmask8>(lanes),
                                          _mm512_castsi512_si256(idx), data, 8);
          __m512i hi = _mm512_mask_i32gather_epi64(
              zero, static_cast<__mmask8>(lanes >> 8),
              _mm512_extracti64x4_epi64(idx, 1), data, 8);
          return static_cast<__mmask16>(
              (CompareVector<T, C>(lo, v) | CompareVector<T, C>(hi, v) << 8) &
              lanes);
        }
      });
}

// Which of `lanes` have the bit their index names set in `words`.
PERFETTO_ALWAYS_INLINE inline __mmask16 TestBits(const uint64_t* words,
                                                 __m512i idx,
                                                 __mmask16 lanes) {
  uint32_t first;
  if (Consecutive(idx, &first)) {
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

// ANDs into `mask` whether each of `rows` values from `data` compares true.
template <typename T, Cmp C>
void AndCompare(const T* data, T value, uint32_t rows, uint64_t* mask) {
  __m512i v = Splat(value);
  for (uint32_t i = 0; i < rows; i += 64) {
    uint32_t n = rows - i < 64 ? rows - i : 64;
    mask[i / 64] &= CompareWord<T, C>(data + i, v, n);
  }
}

// As AndCompare, for a column storing only the values of the rows in `valid`,
// the first of them at `packed`. Rows not in `valid` compare false.
template <typename T, Cmp C>
void AndCompareSparse(const T* packed,
                      const uint64_t* valid,
                      T value,
                      uint32_t rows,
                      uint64_t* mask) {
  constexpr uint32_t kLanes = 64 / sizeof(T);
  __m512i v = Splat(value);
  for (uint32_t i = 0; i < rows; i += 64) {
    uint64_t present = valid[i / 64];
    if (mask[i / 64] == 0) {
      packed += _mm_popcnt_u64(present);
      continue;
    }
    if (present == ~uint64_t{0}) {
      // All 64 rows have values, stored in order: compare them as dense ones.
      mask[i / 64] &= CompareWord<T, C>(packed, v, 64);
      packed += 64;
      continue;
    }
    uint64_t word = 0;
    for (uint32_t j = 0; j < 64; j += kLanes) {
      auto lanes = static_cast<__mmask16>((present >> j) & FirstBits(kLanes));
      auto n = static_cast<uint32_t>(_mm_popcnt_u32(lanes));
      __m512i x;
      if constexpr (sizeof(T) == 4) {
        x = _mm512_maskz_expand_epi32(
            lanes, _mm512_maskz_loadu_epi32(FirstLanes(n), packed));
      } else {
        x = _mm512_maskz_expand_epi64(
            static_cast<__mmask8>(lanes),
            _mm512_maskz_loadu_epi64(static_cast<__mmask8>(FirstLanes(n)),
                                     packed));
      }
      packed += n;
      word |= uint64_t{CompareVector<T, C>(x, v) & lanes} << j;
    }
    mask[i / 64] &= word;
  }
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

// Sets bit r of `mask` to whether row r of `x` is non-zero.
inline void NonZeroMask(const int64_t* x, uint32_t rows, uint64_t* mask) {
  const __m512i zero = _mm512_setzero_si512();
  for (uint32_t i = 0; i < rows; i += 64) {
    uint32_t n = rows - i < 64 ? rows - i : 64;
    mask[i / 64] = CompareWord<int64_t, Cmp::kNe>(x + i, zero, n);
  }
}

// Sets row r of `o` to bit r of `words`, as 0 or 1. `o` has room for `rows`
// rounded up to 8.
inline void BitsToBools(const uint64_t* words, uint32_t rows, int64_t* o) {
  for (uint32_t r = 0; r < rows; r += 8) {
    auto bits = static_cast<__mmask8>(words[r / 64] >> (r % 64));
    _mm512_storeu_si512(o + r, _mm512_maskz_set1_epi64(bits, 1));
  }
}

// Adds the high 32 bits of each of the `n` values of `v`, signed, to `high`
// and the low 32, unsigned, to `low`, as Sum does to sum without overflowing.
inline void SumSplit(const int64_t* v,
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
    for (uint32_t k = 0; k < 4; ++k) {
      __m512i x = _mm512_loadu_si512(v + i + 8 * k);
      h[k] = _mm512_add_epi64(h[k], _mm512_srai_epi64(x, 32));
      l[k] = _mm512_add_epi64(l[k], _mm512_and_si512(x, low_bits));
    }
  }
  for (; i < n; i += 8) {
    auto lanes = static_cast<__mmask8>(FirstLanes(n - i < 8 ? n - i : 8));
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

// As avx2::SumMasked: sums the values of `v` whose bit in `valid` is set, if
// all are in [-2^51, 2^51), which `n` <= 2^11 of can't overflow.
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

}  // namespace perfetto::trace_processor::core::avx512

#if defined(__clang__)
#pragma clang attribute pop
#else
#pragma GCC pop_options
#endif

#endif  // PERFETTO_TP_SIMD()

#endif  // SRC_TRACE_PROCESSOR_CORE_UTIL_AVX512_H_
