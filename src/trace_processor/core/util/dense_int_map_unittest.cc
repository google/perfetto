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

#include "src/trace_processor/core/util/dense_int_map.h"

#include <cstdint>
#include <optional>
#include <vector>

#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core {
namespace {

TEST(DenseIntMapTest, BuildSelectsTierAndDetectsDuplicates) {
  DenseIntMap map;
  std::vector<int64_t> contiguous{100, 101, 102};
  EXPECT_EQ(map.Build(contiguous), std::nullopt);
  EXPECT_TRUE(map.contiguous());
  EXPECT_EQ(map.Find(101), 1u);
  EXPECT_EQ(map.Find(99), DenseIntMap::kNotFound);

  std::vector<int64_t> dense{50, 10, 30};
  EXPECT_EQ(map.Build(dense), std::nullopt);
  EXPECT_EQ(map.Find(30), 2u);
  std::vector<int64_t> dup{50, 10, 50};
  EXPECT_EQ(map.Build(dup), 50);

  std::vector<int64_t> sparse{-1'000'000'000LL, 1'000'000'000LL};
  EXPECT_EQ(map.Build(sparse), std::nullopt);
  EXPECT_EQ(map.Find(1'000'000'000LL), 1u);
}

TEST(DenseIntMapTest, StreamingPromotesPreservingOrder) {
  DenseIntMap map;
  EXPECT_EQ(map.FindOrInsert(0), 0u);
  EXPECT_EQ(map.FindOrInsert(1), 1u);
  EXPECT_TRUE(map.contiguous());
  EXPECT_EQ(map.FindOrInsert(100), 2u);
  EXPECT_EQ(map.FindOrInsert(5), 3u);
  EXPECT_EQ(map.FindOrInsert(-7), 4u);
  EXPECT_EQ(map.Find(0), 0u);
  EXPECT_EQ(map.Find(100), 2u);
  EXPECT_EQ(map.Find(-7), 4u);
  EXPECT_EQ(map.FindOrInsert(5), 3u);
  map.EndRun(0);
  EXPECT_EQ(map.size(), 0u);
  EXPECT_TRUE(map.contiguous());
}

}  // namespace
}  // namespace perfetto::trace_processor::core
