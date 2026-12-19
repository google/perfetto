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

#include <algorithm>
#include <cstdint>
#include <functional>
#include <limits>
#include <random>
#include <string>
#include <type_traits>
#include <vector>

#include "perfetto/ext/base/utils.h"
#include "test/gtest_and_gmock.h"

// Checks each kernel, at each level the CPU has, against a plain loop, for
// every length of tail. Inputs are allocated to size, so that a sanitizer
// catches reads past them.

namespace perfetto::trace_processor::core::simd {
namespace {

class SimdTest : public ::testing::TestWithParam<Level> {
 protected:
  void SetUp() override {
    previous_ = CurrentLevel();
    if (SetLevelForTesting(GetParam()) != GetParam()) {
      GTEST_SKIP() << "The CPU lacks the instructions";
    }
  }
  void TearDown() override { SetLevelForTesting(previous_); }

 private:
  Level previous_ = Level::kScalar;
};

INSTANTIATE_TEST_SUITE_P(Levels,
                         SimdTest,
                         ::testing::Values(Level::kScalar,
                                           Level::kAvx2,
                                           Level::kAvx512),
                         [](const ::testing::TestParamInfo<Level>& info) {
                           switch (info.param) {
                             case Level::kScalar:
                               return std::string("Scalar");
                             case Level::kAvx2:
                               return std::string("Avx2");
                             case Level::kAvx512:
                               return std::string("Avx512");
                           }
                           return std::string();
                         });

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
        FilterRange(kCmp, data.data(), 0, rows, out.data(), value) -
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
        Filter(kCmp, data.data(), indices.data(), end, in_step.data(), value) -
        in_step.data()));
    ASSERT_EQ(in_step, expected_in_step);
    indices.resize(static_cast<size_t>(
        Filter(kCmp, data.data(), indices.data(), end, indices.data(), value) -
        indices.data()));
    ASSERT_EQ(indices, expected_indices);

    // A dense column, then a sparse one.
    std::vector<uint64_t> start = Bits(rng, rows);
    std::vector<uint64_t> valid = Bits(rng, rows);
    if (rows % 3 == 0) {
      // Every row has a value: whole words take a faster path.
      for (uint32_t i = 0; i < rows; ++i) {
        valid[i / 64] |= uint64_t{1} << (i % 64);
      }
    }
    std::vector<uint64_t> mask = start;
    AndCompare(kCmp, data.data(), value, rows, mask.data());
    std::vector<uint64_t> sparse_mask = start;
    std::vector<T> packed;
    for (uint32_t i = 0; i < rows; ++i) {
      if (IsSet(valid, i)) {
        packed.push_back(data[i]);
      }
    }
    packed.shrink_to_fit();
    AndCompareSparse(kCmp, packed.data(), valid.data(), value, rows,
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

TEST_P(SimdTest, FilterUint32) {
  TestAllFilters<uint32_t>();
}
TEST_P(SimdTest, FilterInt32) {
  TestAllFilters<int32_t>();
}
TEST_P(SimdTest, FilterInt64) {
  TestAllFilters<int64_t>();
}
TEST_P(SimdTest, FilterDouble) {
  TestAllFilters<double>();
}

TEST_P(SimdTest, Bitmasks) {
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
        PackLeft(false, bits.data(), b, e, out.data()) - out.data()));
    ASSERT_EQ(out, set);
    out.resize(indices.size());
    out.resize(static_cast<size_t>(
        PackLeft(true, bits.data(), b, e, out.data()) - out.data()));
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

    std::vector<int64_t> bools((rows + 7) / 8 * 8);
    BitsToBools(bits.data(), rows, bools.data());
    std::vector<int64_t> values = Values<int64_t>(rng, rows);
    std::vector<uint64_t> non_zero((rows + 63) / 64);
    NonZeroMask(values.data(), rows, non_zero.data());
    for (uint32_t i = 0; i < rows; ++i) {
      ASSERT_EQ(bools[i], IsSet(bits, i));
      ASSERT_EQ(IsSet(non_zero, i), values[i] != 0);
    }
  }
}

template <typename T>
void TestBlend() {
  std::mt19937_64 rng(3);
  for (uint32_t rows = 0; rows < kMaxRows; ++rows) {
    std::vector<T> x = Values<T>(rng, rows);
    std::vector<T> y = Values<T>(rng, rows);
    std::vector<uint64_t> take = Bits(rng, rows);
    std::vector<T> o(rows);
    Blend(x.data(), y.data(), take.data(), o.data(), rows);
    for (uint32_t i = 0; i < rows; ++i) {
      ASSERT_EQ(o[i], IsSet(take, i) ? x[i] : y[i]);
    }
  }
}

TEST_P(SimdTest, Blend) {
  TestBlend<uint32_t>();
  TestBlend<int64_t>();
}

TEST_P(SimdTest, Multiply) {
  std::mt19937_64 rng(4);
  for (uint32_t rows = 0; rows < kMaxRows; rows += 1 + rng() % 7) {
    std::vector<int64_t> x(rows), y(rows), o(rows);
    // Mostly small enough to fit, so the vectors are used.
    bool small = rng() % 4 != 0;
    for (uint32_t i = 0; i < rows; ++i) {
      x[i] = static_cast<int64_t>(rng()) >> (small ? 34 : rng() % 64);
      y[i] = static_cast<int64_t>(rng()) >> (small ? 34 : rng() % 64);
    }
    bool fits = true;
    std::vector<int64_t> expected(rows);
    for (uint32_t i = 0; i < rows; ++i) {
      fits &= base::CheckedMul(x[i], y[i], &expected[i]);
    }
    ASSERT_EQ(Multiply(x.data(), y.data(), o.data(), rows), fits);
    if (fits) {
      ASSERT_EQ(o, expected);
    }
  }
}

TEST_P(SimdTest, DivideIsExact) {
  constexpr int64_t kMax = (int64_t{1} << 53) - 1;
  std::mt19937_64 rng(5);
  for (int i = 0; i < 200000; ++i) {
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
    ASSERT_TRUE(Divide(x, y, q, 8, false));
    ASSERT_TRUE(Divide(x, y, rem, 8, true));
    for (int j = 0; j < 8; ++j) {
      int64_t d = y[j] == 0 ? 1 : y[j];
      ASSERT_EQ(q[j], x[j] / d) << x[j] << " / " << d;
      ASSERT_EQ(rem[j], x[j] % d) << x[j] << " % " << d;
    }
  }
  int64_t x[9] = {1, 2, 3, 4, 5, 6, 7, 8, std::numeric_limits<int64_t>::min()};
  int64_t y[9] = {1, 1, 1, 1, 1, 1, 1, 1, -1};
  int64_t o[9];
  EXPECT_FALSE(Divide(x, y, o, 9, false));
  EXPECT_TRUE(Divide(x, y, o, 9, true));
  EXPECT_EQ(o[8], 0);
}

TEST_P(SimdTest, SumMasked) {
  std::mt19937_64 rng(6);
  for (uint32_t rows = 0; rows <= 2048; rows += 1 + rng() % 97) {
    std::vector<int64_t> v(rows);
    for (int64_t& x : v) {
      x = static_cast<int64_t>(rng() % (uint64_t{1} << 52)) -
          (int64_t{1} << 51);
    }
    std::vector<uint64_t> bits = Bits(rng, rows);
    if (rng() % 3 == 0 && !bits.empty()) {
      bits[rng() % bits.size()] = 0;
    }
    int64_t expected = 0;
    for (uint32_t i = 0; i < rows; ++i) {
      expected += IsSet(bits, i) ? v[i] : 0;
    }
    int64_t sum = -1;
    ASSERT_TRUE(SumMasked(v.data(), bits.data(), rows, &sum));
    ASSERT_EQ(sum, expected);
    if (rows > 0) {
      // A value out of range is refused only if its row is kept.
      uint32_t at = static_cast<uint32_t>(rng() % rows);
      v[at] =
          rng() % 2 ? int64_t{1} << 51 : std::numeric_limits<int64_t>::min();
      int64_t unchanged = 7;
      bool kept = IsSet(bits, at);
      ASSERT_EQ(SumMasked(v.data(), bits.data(), rows, &unchanged), !kept);
      if (kept) {
        ASSERT_EQ(unchanged, 7);
      }
    }
  }
}

TEST_P(SimdTest, SumSplitAndMaxXor) {
  std::mt19937_64 rng(7);
  for (uint32_t rows = 0; rows <= 2048; rows += 1 + rng() % 97) {
    std::vector<int64_t> v(rows);
    for (int64_t& x : v) {
      x = static_cast<int64_t>(rng());
    }
    std::vector<uint64_t> bits = Bits(rng, rows);
    for (bool use_valid : {false, true}) {
      const uint64_t* valid = use_valid ? bits.data() : nullptr;
      auto kept = [&](uint32_t i) { return !use_valid || IsSet(bits, i); };

      int64_t expected_high = 5;
      uint64_t expected_low = 9;
      for (uint32_t i = 0; i < rows; ++i) {
        if (kept(i)) {
          expected_high += v[i] >> 32;
          expected_low += static_cast<uint32_t>(v[i]);
        }
      }
      int64_t high = 5;
      uint64_t low = 9;
      SumSplit(v.data(), valid, rows, &high, &low);
      ASSERT_EQ(high, expected_high);
      ASSERT_EQ(low, expected_low);

      for (uint64_t mask : {uint64_t{1} << 63, ~(uint64_t{1} << 63)}) {
        uint64_t best = rng() % 4 == 0 ? rng() : 0;
        uint64_t expected = best;
        for (uint32_t i = 0; i < rows; ++i) {
          if (kept(i)) {
            expected = std::max(expected, static_cast<uint64_t>(v[i]) ^ mask);
          }
        }
        ASSERT_EQ(MaxXor(v.data(), valid, rows, mask, best), expected);
      }
    }
  }
}

}  // namespace
}  // namespace perfetto::trace_processor::core::simd
