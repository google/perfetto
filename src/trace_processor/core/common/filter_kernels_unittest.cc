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

#include "src/trace_processor/core/common/filter_kernels.h"

#include <algorithm>
#include <cstdint>
#include <random>
#include <string>
#include <vector>

#include "perfetto/ext/base/string_utils.h"
#include "src/trace_processor/containers/string_pool.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core::filter {
namespace {

TEST(FilterKernelsChunkTest, ChunkSortedBoundAndEqualEndInt64) {
  std::minstd_rand rng(1);
  for (uint32_t size : {0u, 1u, 2u, 15u, 64u, 2048u}) {
    std::vector<int64_t> values;
    int64_t v = 0;
    for (uint32_t i = 0; i < size; ++i) {
      v += static_cast<int64_t>(rng() % 3 == 0);
      values.push_back(v);
    }
    for (uint32_t i = 0; i < 40; ++i) {
      uint32_t b = size ? static_cast<uint32_t>(rng() % (size + 1)) : 0;
      uint32_t e =
          b + (size - b ? static_cast<uint32_t>(rng() % (size - b + 1)) : 0);
      int64_t target = (size ? values[rng() % size] : 0) +
                       static_cast<int64_t>(rng() % 5) - 2;
      auto exp_lb = static_cast<uint32_t>(
          std::lower_bound(values.begin() + b, values.begin() + e, target) -
          values.begin());
      auto exp_ub = static_cast<uint32_t>(
          std::upper_bound(values.begin() + b, values.begin() + e, target) -
          values.begin());
      EXPECT_EQ(ChunkSortedBound<false>(values.data(), b, e, target, nullptr),
                exp_lb);
      EXPECT_EQ(ChunkSortedBound<true>(values.data(), b, e, target, nullptr),
                exp_ub);
      EXPECT_EQ(ChunkEqualEnd(values.data(), exp_lb, e, target), exp_ub);
    }
  }
}

TEST(FilterKernelsChunkTest, ChunkSortedBoundString) {
  std::minstd_rand rng(2);
  StringPool pool;
  std::vector<std::string> text;
  std::vector<StringPool::Id> ids;
  uint32_t v = 0;
  for (uint32_t i = 0; i < 2048; ++i) {
    v += static_cast<uint32_t>(rng() % 3 == 0);
    text.push_back(base::StackString<16>("s%06u", 2 * v).ToStdString());
    ids.push_back(pool.InternString(base::StringView(text.back())));
  }
  for (uint32_t i = 0; i < 40; ++i) {
    uint32_t b = static_cast<uint32_t>(rng() % 2049);
    uint32_t e = b + static_cast<uint32_t>(rng() % (2049 - b));
    uint32_t n = *base::StringToUInt32(text[rng() % text.size()].substr(1)) +
                 static_cast<uint32_t>(rng() % 3) - 1;
    std::string target = base::StackString<16>("s%06u", n).ToStdString();
    auto exp_lb = static_cast<uint32_t>(
        std::lower_bound(text.begin() + b, text.begin() + e, target) -
        text.begin());
    auto exp_ub = static_cast<uint32_t>(
        std::upper_bound(text.begin() + b, text.begin() + e, target) -
        text.begin());
    EXPECT_EQ(ChunkSortedBound<false>(ids.data(), b, e, target.c_str(), &pool),
              exp_lb);
    EXPECT_EQ(ChunkSortedBound<true>(ids.data(), b, e, target.c_str(), &pool),
              exp_ub);
  }
}

}  // namespace
}  // namespace perfetto::trace_processor::core::filter
