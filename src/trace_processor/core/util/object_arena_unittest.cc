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

#include "src/trace_processor/core/util/object_arena.h"

#include <cstdint>
#include <string>
#include <vector>

#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core {
namespace {

struct Recorder {
  Recorder(std::vector<int>* l, int i) : log(l), id(i) {}
  ~Recorder() { log->push_back(id); }
  std::vector<int>* log;
  int id;
};

struct Counter {
  void EndRun() { ++runs; }
  int runs = 0;
};

TEST(ObjectArenaTest, MakesObjectsFromArguments) {
  ObjectArena arena;
  auto* value = arena.New<uint64_t>(42u);
  auto* name = arena.New<std::string>("name");
  EXPECT_EQ(*value, 42u);
  EXPECT_EQ(*name, "name");
}

TEST(ObjectArenaTest, DestroysNewestFirst) {
  std::vector<int> log;
  {
    ObjectArena arena;
    arena.New<Recorder>(&log, 1);
    arena.New<Recorder>(&log, 2);
    arena.New<Recorder>(&log, 3);
    EXPECT_TRUE(log.empty());
  }
  EXPECT_EQ(log, (std::vector<int>{3, 2, 1}));
}

TEST(ObjectArenaTest, AlignsEachObject) {
  struct alignas(64) Wide {
    uint8_t byte;
  };
  ObjectArena arena;
  for (int i = 0; i < 100; ++i) {
    arena.New<uint8_t>();
    auto* wide = arena.New<Wide>();
    EXPECT_EQ(reinterpret_cast<uintptr_t>(wide) % 64, 0u);
  }
}

TEST(ObjectArenaTest, MakesObjectsLargerThanABlock) {
  ObjectArena arena;
  base::Span<uint64_t> big = arena.NewArray<uint64_t>(10000);
  ASSERT_EQ(big.size(), 10000u);
  EXPECT_EQ(big[0], 0u);
  EXPECT_EQ(big[9999], 0u);
  big[9999] = 7;
  auto* after = arena.New<uint64_t>(3u);
  EXPECT_EQ(*after, 3u);
  EXPECT_EQ(big[9999], 7u);
}

TEST(ObjectArenaTest, EndRunKeepsSmallVectors) {
  ObjectArena arena;
  RunScope scope;
  auto* v = arena.NewForRun<FlexVector<uint32_t>>(scope);
  v->push_back(1);
  scope.EndRun();
  EXPECT_TRUE(v->empty());
  EXPECT_GT(v->capacity(), 0u);
}

TEST(ObjectArenaTest, EndRunFreesLargeVectors) {
  ObjectArena arena;
  RunScope scope;
  auto* v = arena.NewForRun<FlexVector<uint32_t>>(scope);
  for (uint32_t i = 0; i < kRunKeptBytes; ++i) {
    v->push_back(i);
  }
  scope.EndRun();
  EXPECT_TRUE(v->empty());
  EXPECT_EQ(v->capacity(), 0u);
}

TEST(ObjectArenaTest, EndRunClearsBitVectors) {
  ObjectArena arena;
  RunScope scope;
  auto* bits = arena.NewForRun<BitVector>(scope);
  bits->push_back(true);
  scope.EndRun();
  EXPECT_EQ(bits->size(), 0u);
}

TEST(ObjectArenaTest, EndRunOnlyEndsItsOwnScope) {
  ObjectArena arena;
  RunScope outer;
  RunScope inner;
  auto* a = arena.NewForRun<Counter>(outer);
  auto* b = arena.NewForRun<Counter>(inner);
  inner.EndRun();
  EXPECT_EQ(a->runs, 0);
  EXPECT_EQ(b->runs, 1);
}

TEST(ObjectArenaTest, EndRunCallsAnObjectsOwnEndRun) {
  ObjectArena arena;
  RunScope scope;
  auto* counter = arena.NewForRun<Counter>(scope);
  auto* untouched = arena.New<Counter>();
  scope.EndRun();
  scope.EndRun();
  EXPECT_EQ(counter->runs, 2);
  EXPECT_EQ(untouched->runs, 0);
}

}  // namespace
}  // namespace perfetto::trace_processor::core
