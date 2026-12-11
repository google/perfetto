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

#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core {
namespace {

struct Recorder {
  Recorder(std::vector<int>* l, int i) : log(l), id(i) {}
  ~Recorder() { log->push_back(id); }
  std::vector<int>* log;
  int id;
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
  for (int i = 0; i < 10; ++i) {
    arena.New<uint8_t>();
    auto* wide = arena.New<Wide>();
    EXPECT_EQ(reinterpret_cast<uintptr_t>(wide) % 64, 0u);
  }
}

}  // namespace
}  // namespace perfetto::trace_processor::core
