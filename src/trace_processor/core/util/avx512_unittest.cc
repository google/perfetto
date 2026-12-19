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

#include "src/trace_processor/core/util/avx512.h"

#if PERFETTO_TP_AVX512()

#include <cstdint>
#include <functional>
#include <limits>
#include <random>
#include <vector>

#include "perfetto/ext/base/utils.h"
#include "test/gtest_and_gmock.h"

// Checks each kernel against a loop over rows, for every length of tail. The
// inputs are allocated to size, so that a sanitizer catches reads past them.

namespace perfetto::trace_processor::core::avx512 {
namespace {

constexpr uint32_t kMaxRows = 200;

template <typename T>
std::vector<T> Values(std::mt19937_64& rng, uint32_t rows) {
  std::vector<T> out(rows);
  for (T& v : out) {
    v = static_cast<T>(static_cast<int64_t>(rng() % 7) - 3);
    if constexpr (std::is_same_v<T, double>) {
      if (rng() % 8 == 0) {
        v = std::numeric_limits<double>::quiet_NaN();
      }
    } else if (rng() % 8 == 0) {
      v = rng() % 2 ? std::numeric_limits<T>::max()
                    : std::numeric_limits<T>::min();
    }
  }
  return out;
}

std::vector<uint64_t> Bits(std::mt19937_64& rng, uint32_t rows) {
  std::vector<uint64_t> out((rows + 63) / 64);
  for (uint32_t i = 0; i < rows; ++i) {
    out[i / 64] |= uint64_t{rng() % 4 != 0} << (i % 64);
  }
  return out;
}

bool IsSet(const std::vector<uint64_t>& bits, uint32_t i) {
  return (bits[i / 64] >> (i % 64)) & 1;
}

// Increasing indices below `rows`, with runs of consecutive ones.
std::vector<uint32_t> Indices(std::mt19937_64& rng, uint32_t rows) {
  std::vector<uint32_t> out;
  bool dense = rng() % 2;
  for (uint32_t i = 0; i < rows; ++i) {
    if (dense ? rng() % 64 != 0 : rng() % 2 == 0) {
      out.push_back(i);
    }
  }
  return out;
}

template <typename T, typename F>
void TestFilters() {
  constexpr Cmp kCmp = kCmpOf<F>;
  std::mt19937_64 rng(1);
  for (uint32_t rows = 0; rows < kMaxRows; ++rows) {
    std::vector<T> data = Values<T>(rng, rows);
    T value = static_cast<T>(1);

    std::vector<uint32_t> expected;
    for (uint32_t i = 0; i < rows; ++i) {
      if (F()(data[i], value)) {
        expected.push_back(i);
      }
    }
    std::vector<uint32_t> out(rows);
    out.resize(static_cast<size_t>(
        FilterRange<T, kCmp>(data.data(), 0, rows, out.data(), value) -
        out.data()));
    ASSERT_EQ(out, expected);

    // In place, and with other indices kept in step.
    std::vector<uint32_t> indices = Indices(rng, rows);
    std::vector<uint32_t> in_step;
    std::vector<uint32_t> expected_indices;
    std::vector<uint32_t> expected_in_step;
    for (uint32_t i : indices) {
      in_step.push_back(i * 3);
      if (F()(data[i], value)) {
        expected_indices.push_back(i);
        expected_in_step.push_back(i * 3);
      }
    }
    const uint32_t* end = indices.data() + indices.size();
    in_step.resize(static_cast<size_t>(
        Filter<T, kCmp>(data.data(), indices.data(), end, in_step.data(),
                        value) -
        in_step.data()));
    ASSERT_EQ(in_step, expected_in_step);
    indices.resize(static_cast<size_t>(
        Filter<T, kCmp>(data.data(), indices.data(), end, indices.data(),
                        value) -
        indices.data()));
    ASSERT_EQ(indices, expected_indices);

    // A dense column, then a sparse one.
    std::vector<uint64_t> start = Bits(rng, rows);
    std::vector<uint64_t> valid = Bits(rng, rows);
    std::vector<uint64_t> mask = start;
    AndCompare<T, kCmp>(data.data(), value, rows, mask.data());
    std::vector<uint64_t> sparse_mask = start;
    std::vector<T> packed;
    for (uint32_t i = 0; i < rows; ++i) {
      if (IsSet(valid, i)) {
        packed.push_back(data[i]);
      }
    }
    packed.shrink_to_fit();
    AndCompareSparse<T, kCmp>(packed.data(), valid.data(), value, rows,
                              sparse_mask.data());
    for (uint32_t i = 0; i < rows; ++i) {
      bool kept = IsSet(start, i) && F()(data[i], value);
      ASSERT_EQ(IsSet(mask, i), kept);
      ASSERT_EQ(IsSet(sparse_mask, i), kept && IsSet(valid, i));
    }
  }
}

template <typename T>
void TestAllFilters() {
  TestFilters<T, std::equal_to<T>>();
  TestFilters<T, std::not_equal_to<T>>();
  TestFilters<T, std::less<T>>();
  TestFilters<T, std::less_equal<T>>();
  TestFilters<T, std::greater<T>>();
  TestFilters<T, std::greater_equal<T>>();
}

TEST(Avx512Test, FilterUint32) {
  TestAllFilters<uint32_t>();
}
TEST(Avx512Test, FilterInt32) {
  TestAllFilters<int32_t>();
}
TEST(Avx512Test, FilterInt64) {
  TestAllFilters<int64_t>();
}
TEST(Avx512Test, FilterDouble) {
  TestAllFilters<double>();
}

TEST(Avx512Test, PackLeftAndMaskToRows) {
  std::mt19937_64 rng(2);
  for (uint32_t rows = 0; rows < kMaxRows; ++rows) {
    std::vector<uint64_t> bits = Bits(rng, rows);
    std::vector<uint32_t> indices = Indices(rng, rows);
    std::vector<uint32_t> set;
    std::vector<uint32_t> clear;
    for (uint32_t i : indices) {
      (IsSet(bits, i) ? set : clear).push_back(i);
    }
    const uint32_t* b = indices.data();
    const uint32_t* e = b + indices.size();
    std::vector<uint32_t> out(indices.size());
    out.resize(static_cast<size_t>(
        PackLeft<false>(bits.data(), b, e, out.data()) - out.data()));
    ASSERT_EQ(out, set);
    out.resize(indices.size());
    out.resize(static_cast<size_t>(
        PackLeft<true>(bits.data(), b, e, out.data()) - out.data()));
    ASSERT_EQ(out, clear);

    std::vector<uint32_t> all;
    for (uint32_t i = 0; i < rows; ++i) {
      if (IsSet(bits, i)) {
        all.push_back(i);
      }
    }
    std::vector<uint32_t> wide((rows + 31) / 32 * 32);
    wide.resize(MaskToRows(bits.data(), rows, wide.data()));
    ASSERT_EQ(wide, all);
    std::vector<uint16_t> narrow((rows + 31) / 32 * 32);
    narrow.resize(MaskToRows(bits.data(), rows, narrow.data()));
    ASSERT_EQ(std::vector<uint32_t>(narrow.begin(), narrow.end()), all);
  }
}

template <typename T>
void TestBlend() {
  std::mt19937_64 rng(3);
  for (uint32_t rows = 0; rows < kMaxRows; ++rows) {
    std::vector<T> x = Values<T>(rng, rows);
    std::vector<T> y = Values<T>(rng, rows);
    std::vector<uint64_t> take = Bits(rng, rows);
    std::vector<T> out(rows);
    Blend(x.data(), y.data(), take.data(), out.data(), rows);
    for (uint32_t i = 0; i < rows; ++i) {
      ASSERT_EQ(out[i], IsSet(take, i) ? x[i] : y[i]);
    }
  }
}
TEST(Avx512Test, Blend) {
  TestBlend<uint32_t>();
  TestBlend<int64_t>();
}

TEST(Avx512Test, MultiplyStopsBeforeOverflow) {
  std::mt19937_64 rng(4);
  for (int i = 0; i < 200000; ++i) {
    int64_t x[8], y[8], o[8];
    for (int j = 0; j < 8; ++j) {
      x[j] = static_cast<int64_t>(rng()) >> (rng() % 64);
      y[j] = static_cast<int64_t>(rng()) >> (rng() % 64);
    }
    if (MultiplyPrefix(x, y, o, 0, 8) == 0) {
      continue;
    }
    for (int j = 0; j < 8; ++j) {
      int64_t expected;
      ASSERT_TRUE(base::CheckedMul(x[j], y[j], &expected));
      ASSERT_EQ(o[j], expected);
    }
  }
}

TEST(Avx512Test, DivideIsExact) {
  constexpr int64_t kMax = (int64_t{1} << 53) - 1;
  std::mt19937_64 rng(5);
  for (int i = 0; i < 1000000; ++i) {
    int64_t x[8], y[8], q[8], rem[8];
    for (int j = 0; j < 8; ++j) {
      y[j] = static_cast<int64_t>(rng()) >> (11 + rng() % 53);
      x[j] = static_cast<int64_t>(rng()) >> (11 + rng() % 53);
      if (rng() % 2 && y[j] != 0) {
        // Next to a multiple of y, as large as fits: the hardest to round.
        x[j] = kMax / y[j] * y[j] - static_cast<int64_t>(rng() % 3) + 1;
        x[j] = std::min(std::max(x[j], -kMax), kMax);
      }
    }
    if (DividePrefix(x, y, q, 0, 8, false) == 0) {
      continue;
    }
    ASSERT_EQ(DividePrefix(x, y, rem, 0, 8, true), 8u);
    for (int j = 0; j < 8; ++j) {
      int64_t d = y[j] == 0 ? 1 : y[j];
      ASSERT_EQ(q[j], x[j] / d) << x[j] << " / " << d;
      ASSERT_EQ(rem[j], x[j] % d) << x[j] << " % " << d;
    }
  }
  int64_t x[8] = {std::numeric_limits<int64_t>::min()};
  int64_t y[8] = {-1};
  int64_t o[8];
  EXPECT_EQ(DividePrefix(x, y, o, 0, 8, false), 0u);
}

}  // namespace
}  // namespace perfetto::trace_processor::core::avx512

#endif  // PERFETTO_TP_AVX512()
