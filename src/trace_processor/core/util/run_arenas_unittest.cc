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

#include "src/trace_processor/core/util/run_arenas.h"

#include <cstdint>
#include <vector>

#include "perfetto/ext/base/flat_hash_map.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core {
namespace {

void FillPast(FlexVector<uint32_t>* v, uint64_t bytes) {
  for (uint64_t i = 0; i * sizeof(uint32_t) <= bytes; ++i) {
    v->push_back(static_cast<uint32_t>(i));
  }
}

TEST(RunArenaTest, ClearKeepsSmallMemory) {
  RunArena arena;
  auto* v = arena.New<FlexVector<uint32_t>>();
  v->push_back(1);
  arena.Clear();
  EXPECT_TRUE(v->empty());
  EXPECT_GT(v->capacity(), 0u);
}

TEST(RunArenaTest, ClearFreesLargeMemory) {
  RunArena arena;
  auto* v = arena.New<FlexVector<uint32_t>>();
  FillPast(v, kRunKeptBytes);
  arena.Clear();
  EXPECT_TRUE(v->empty());
  EXPECT_EQ(v->capacity(), 0u);
}

TEST(RunArenaTest, ClearsEachContainerKind) {
  RunArena arena;
  auto* bits = arena.New<BitVector>();
  auto* map = arena.New<base::FlatHashMapV2<uint64_t, uint32_t>>();
  bits->push_back(true);
  map->Insert(1, 2);
  arena.Clear();
  EXPECT_EQ(bits->size(), 0u);
  EXPECT_EQ(map->size(), 0u);
  EXPECT_EQ(map->Find(1), nullptr);
}

TEST(ScratchArenaTest, ClearKeepsAllMemory) {
  ScratchArena arena;
  auto* v = arena.New<FlexVector<uint32_t>>();
  FillPast(v, kRunKeptBytes);
  uint64_t capacity = v->capacity();
  arena.Clear();
  EXPECT_TRUE(v->empty());
  EXPECT_EQ(v->capacity(), capacity);
}

TEST(ValueArenaTest, ClearPutsBackInitialValues) {
  ValueArena arena;
  auto* count = arena.New<uint64_t>(0);
  auto* flag = arena.New<bool>(true);
  auto* offset = arena.New<int32_t>(-5);
  *count = 10;
  *flag = false;
  *offset = 3;
  arena.Clear();
  EXPECT_EQ(*count, 0u);
  EXPECT_TRUE(*flag);
  EXPECT_EQ(*offset, -5);
}

TEST(ValueArenaTest, ValuesSpanChunksAndStayAligned) {
  ValueArena arena;
  std::vector<uint64_t*> values;
  for (uint64_t i = 0; i < 1000; ++i) {
    arena.New<uint8_t>(1);
    values.push_back(arena.New<uint64_t>(i));
  }
  for (uint64_t* value : values) {
    EXPECT_EQ(reinterpret_cast<uintptr_t>(value) % alignof(uint64_t), 0u);
    *value = 12345;
  }
  arena.Clear();
  for (uint64_t i = 0; i < values.size(); ++i) {
    EXPECT_EQ(*values[i], i);
  }
}

}  // namespace
}  // namespace perfetto::trace_processor::core
