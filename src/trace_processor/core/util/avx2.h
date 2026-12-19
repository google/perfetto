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

#ifndef SRC_TRACE_PROCESSOR_CORE_UTIL_AVX2_H_
#define SRC_TRACE_PROCESSOR_CORE_UTIL_AVX2_H_

// AVX2 versions of the filter loops in avx512.h, with the same interface. AVX2
// has no mask registers nor compressing stores: comparisons are turned into
// bitmasks with movemask, and the lanes kept are moved together by a shuffle
// looked up from the mask.
#if defined(__AVX2__) && defined(__BMI2__) && defined(__POPCNT__) && \
    !defined(PERFETTO_TP_NO_SIMD_KERNELS)
#define PERFETTO_TP_AVX2() 1
#else
#define PERFETTO_TP_AVX2() 0
#endif

#if PERFETTO_TP_AVX2()

#include <immintrin.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <functional>
#include <type_traits>

#include "perfetto/base/compiler.h"
#include "perfetto/public/compiler.h"

namespace perfetto::trace_processor::core::avx2 {

enum class Cmp : uint8_t { kEq, kNe, kLt, kLe, kGt, kGe, kNone };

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

template <typename T>
inline constexpr bool kComparable =
    std::is_same_v<T, uint32_t> || std::is_same_v<T, int32_t> ||
    std::is_same_v<T, int64_t> || std::is_same_v<T, double>;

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

template <typename T, Cmp C>
PERFETTO_ALWAYS_INLINE inline bool CompareScalar(T a, T b) {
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

// Bit i of the result is whether lane i of `a` compares true with `b`'s: 8
// bits for 4 byte values, 4 for 8 byte ones.
template <typename T, Cmp C>
PERFETTO_ALWAYS_INLINE inline uint32_t CompareVector(__m256i a, __m256i b) {
  if constexpr (std::is_same_v<T, double>) {
    return static_cast<uint32_t>(_mm256_movemask_pd(_mm256_cmp_pd(
        _mm256_castsi256_pd(a), _mm256_castsi256_pd(b), DoublePredicate<C>())));
  } else {
    if constexpr (std::is_same_v<T, uint32_t>) {
      const __m256i bias = _mm256_set1_epi32(INT32_MIN);
      a = _mm256_xor_si256(a, bias);
      b = _mm256_xor_si256(b, bias);
    }
    auto eq = [](__m256i x, __m256i y) {
      return sizeof(T) == 4 ? _mm256_cmpeq_epi32(x, y)
                            : _mm256_cmpeq_epi64(x, y);
    };
    auto gt = [](__m256i x, __m256i y) {
      return sizeof(T) == 4 ? _mm256_cmpgt_epi32(x, y)
                            : _mm256_cmpgt_epi64(x, y);
    };
    __m256i r;
    bool invert = C == Cmp::kNe || C == Cmp::kLe || C == Cmp::kGe;
    if constexpr (C == Cmp::kEq || C == Cmp::kNe) {
      r = eq(a, b);
    } else if constexpr (C == Cmp::kGt || C == Cmp::kLe) {
      r = gt(a, b);
    } else {
      r = gt(b, a);
    }
    constexpr uint32_t kAll = sizeof(T) == 4 ? 0xff : 0xf;
    uint32_t m = sizeof(T) == 4
                     ? static_cast<uint32_t>(
                           _mm256_movemask_ps(_mm256_castsi256_ps(r)))
                     : static_cast<uint32_t>(
                           _mm256_movemask_pd(_mm256_castsi256_pd(r)));
    return invert ? m ^ kAll : m;
  }
}

// As CompareVector for 4 byte values, as a vector with each lane all ones if
// it compares true, before any inversion: `*invert` says whether to invert.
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
  __m256i b = _mm256_packs_epi16(_mm256_packs_epi32(eight(data), eight(data + 8)),
                                 _mm256_packs_epi32(eight(data + 16),
                                                    eight(data + 24)));
  b = _mm256_permutevar8x32_epi32(b, _mm256_setr_epi32(0, 4, 1, 5, 2, 6, 3, 7));
  // Each 8 bytes are now rows 0, 1, 4, 5, 2, 3, 6, 7.
  b = _mm256_shuffle_epi8(
      b, _mm256_setr_epi8(0, 1, 4, 5, 2, 3, 6, 7, 8, 9, 12, 13, 10, 11, 14, 15,
                          0, 1, 4, 5, 2, 3, 6, 7, 8, 9, 12, 13, 10, 11, 14, 15));
  auto m = static_cast<uint32_t>(_mm256_movemask_epi8(b));
  constexpr bool kInvert = !std::is_same_v<T, double> &&
                           (C == Cmp::kNe || C == Cmp::kLe || C == Cmp::kGe);
  return kInvert ? ~m : m;
}

// Compares 8 values from `data`.
template <typename T, Cmp C>
PERFETTO_ALWAYS_INLINE inline uint32_t Compare8(const T* data, __m256i value) {
  auto load = [](const T* p) {
    return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
  };
  if constexpr (sizeof(T) == 4) {
    return CompareVector<T, C>(load(data), value);
  } else {
    return CompareVector<T, C>(load(data), value) |
           CompareVector<T, C>(load(data + 4), value) << 4;
  }
}

// The low `n` <= 64 bits set.
PERFETTO_ALWAYS_INLINE inline uint64_t FirstBits(uint32_t n) {
  return _bzhi_u64(~uint64_t{0}, n);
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
  __m256i perm =
      _mm256_cvtepu8_epi32(_mm_cvtsi64_si128(static_cast<int64_t>(
          kCompress[keep])));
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

#ifndef PERFETTO_TP_PREFETCH_AHEAD
#define PERFETTO_TP_PREFETCH_AHEAD 4096
#endif
inline constexpr uint32_t kPrefetchAhead = PERFETTO_TP_PREFETCH_AHEAD;

// Compares the `n` <= 64 values from `data`.
template <typename T, Cmp C>
PERFETTO_ALWAYS_INLINE inline uint64_t CompareWord(const T* data,
                                                   __m256i value,
                                                   uint32_t n) {
  uint64_t word = 0;
  if (PERFETTO_LIKELY(n == 64)) {
#ifndef PERFETTO_TP_NO_PREFETCH
    // Large columns are read once, faster than the prefetchers fetch them
    // between batches: ask for the lines a few KB ahead. Prefetches don't
    // fault, so may run past the column.
    for (uint32_t k = 0; k < 64 * sizeof(T); k += 64) {
      _mm_prefetch(reinterpret_cast<const char*>(data) + kPrefetchAhead + k,
                   _MM_HINT_T0);
    }
#endif
    if constexpr (sizeof(T) == 4 && !std::is_same_v<T, double>) {
      return uint64_t{Compare32<T, C>(data, value)} |
             uint64_t{Compare32<T, C>(data + 32, value)} << 32;
    } else {
      return uint64_t{Compare32Wide<T, C>(data, value)} |
             uint64_t{Compare32Wide<T, C>(data + 32, value)} << 32;
    }
  }
  uint32_t i = 0;
  for (; i + 8 <= n; i += 8) {
    word |= uint64_t{Compare8<T, C>(data + i, value)} << i;
  }
  T scalar;
  memcpy(&scalar, &value, sizeof(T));
  for (; i < n; ++i) {
    word |= uint64_t{CompareScalar<T, C>(data[i], scalar)} << i;
  }
  return word;
}

// Rows [begin, end) whose value compares true.
template <typename T, Cmp C>
PERFETTO_ALWAYS_INLINE inline uint32_t* FilterRange(const T* data,
                                                    uint32_t begin,
                                                    uint32_t end,
                                                    uint32_t* out,
                                                    T value) {
  __m256i v = Splat(value);
  __m256i rows = _mm256_set1_epi32(static_cast<int32_t>(begin));
  const __m256i step = _mm256_set1_epi32(8);
  uint32_t i = begin;
  // `out` never gets ahead of `i`, so whole vectors fit until the last.
  for (; i + 8 <= end; i += 8) {
    out = AppendRows(out, Compare8<T, C>(data + i, v), rows);
    rows = _mm256_add_epi32(rows, step);
  }
  for (; i < end; ++i) {
    *out = i;
    out += CompareScalar<T, C>(data[i], value);
  }
  return out;
}

// Whether the 8 indices are consecutive.
PERFETTO_ALWAYS_INLINE inline bool Consecutive(__m256i idx, uint32_t* first) {
  *first = static_cast<uint32_t>(_mm256_cvtsi256_si32(idx));
  return _mm256_movemask_epi8(_mm256_cmpeq_epi32(idx, Iota32(*first))) == -1;
}

// The indices are gathered as signed, so must be below 2^31.
template <typename T, Cmp C>
PERFETTO_ALWAYS_INLINE inline uint32_t* Filter(const T* data,
                                               const uint32_t* begin,
                                               const uint32_t* end,
                                               uint32_t* output,
                                               T value) {
  __m256i v = Splat(value);
  const uint32_t* read = output;
  uint32_t* out = output;
  for (; end - begin >= 8; begin += 8, read += 8) {
    __m256i idx = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(begin));
    __m256i kept = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(read));
    uint32_t first;
    uint32_t keep;
    if (Consecutive(idx, &first)) {
      keep = Compare8<T, C>(data + first, v);
    } else if constexpr (sizeof(T) == 4) {
      __m256i x = _mm256_i32gather_epi32(reinterpret_cast<const int*>(data),
                                         idx, 4);
      keep = CompareVector<T, C>(x, v);
    } else {
      auto* base = reinterpret_cast<const long long*>(data);
      __m256i lo = _mm256_i32gather_epi64(base, _mm256_castsi256_si128(idx), 8);
      __m256i hi =
          _mm256_i32gather_epi64(base, _mm256_extracti128_si256(idx, 1), 8);
      keep = CompareVector<T, C>(lo, v) | CompareVector<T, C>(hi, v) << 4;
    }
    out = Append(out, keep, kept);
  }
  for (; begin != end; ++begin, ++read) {
    bool keep = CompareScalar<T, C>(data[*begin], value);
    *out = *read;
    out += keep;
  }
  return out;
}

// Which lanes have the bit their index names set in `words`.
PERFETTO_ALWAYS_INLINE inline uint32_t TestBits(const uint64_t* words,
                                                __m256i idx) {
  uint32_t first;
  if (Consecutive(idx, &first)) {
    uint64_t bits = words[first / 64] >> (first % 64);
    if (first % 64 > 56) {
      bits |= words[first / 64 + 1] << (64 - first % 64);
    }
    return static_cast<uint32_t>(bits & 0xff);
  }
  __m256i word = _mm256_i32gather_epi32(reinterpret_cast<const int*>(words),
                                        _mm256_srli_epi32(idx, 5), 4);
  __m256i bit = _mm256_sllv_epi32(
      _mm256_set1_epi32(1), _mm256_and_si256(idx, _mm256_set1_epi32(31)));
  __m256i set = _mm256_cmpeq_epi32(_mm256_and_si256(word, bit), bit);
  return static_cast<uint32_t>(_mm256_movemask_ps(_mm256_castsi256_ps(set)));
}

// Keeps the indices whose bit in `words` is set, or clear if `invert`.
template <bool invert>
PERFETTO_ALWAYS_INLINE inline uint32_t* PackLeft(const uint64_t* words,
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
      __m256i b = _mm256_add_epi16(
          _mm256_set1_epi16(static_cast<int16_t>(i)),
          _mm256_setr_epi16(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14,
                            15));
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

// ANDs into `mask` whether each of `rows` values from `data` compares true.
template <typename T, Cmp C>
void AndCompare(const T* data, T value, uint32_t rows, uint64_t* mask) {
  __m256i v = Splat(value);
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
  constexpr uint32_t kLanes = 32 / sizeof(T);
  __m256i v = Splat(value);
  const __m256i iota = sizeof(T) == 4
                           ? _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7)
                           : _mm256_setr_epi64x(0, 1, 2, 3);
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
      auto lanes = static_cast<uint32_t>((present >> j) & FirstBits(kLanes));
      auto n = static_cast<uint32_t>(_mm_popcnt_u32(lanes));
      // Reads only the first n values: masked loads don't fault past them.
      __m256i x;
      if constexpr (sizeof(T) == 4) {
        __m256i first_n = _mm256_cmpgt_epi32(
            _mm256_set1_epi32(static_cast<int32_t>(n)), iota);
        x = _mm256_maskload_epi32(reinterpret_cast<const int*>(packed),
                                  first_n);
        x = _mm256_permutevar8x32_epi32(
            x, _mm256_cvtepu8_epi32(
                   _mm_cvtsi64_si128(static_cast<int64_t>(kExpand[lanes]))));
      } else {
        __m256i first_n = _mm256_cmpgt_epi64(_mm256_set1_epi64x(n), iota);
        x = _mm256_maskload_epi64(reinterpret_cast<const long long*>(packed),
                                  first_n);
        x = _mm256_permutevar8x32_epi32(
            x, _mm256_cvtepu8_epi32(
                   _mm_cvtsi64_si128(static_cast<int64_t>(kExpand64[lanes]))));
      }
      packed += n;
      word |= uint64_t{CompareVector<T, C>(x, v) & lanes} << j;
    }
    mask[i / 64] &= word;
  }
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

}  // namespace perfetto::trace_processor::core::avx2

#endif  // PERFETTO_TP_AVX2()

#endif  // SRC_TRACE_PROCESSOR_CORE_UTIL_AVX2_H_
