/*
 * Copyright (C) 2025 The Android Open Source Project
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

#include "src/trace_processor/core/util/flex_vector.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>

#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core {
namespace {

// Test that the default constructor creates an empty vector
TEST(FlexVectorTest, DefaultConstructor) {
  FlexVector<int> vec;
  EXPECT_EQ(vec.size(), 0u);
  EXPECT_EQ(vec.capacity(), 0u);
  EXPECT_TRUE(vec.empty());
}

// Test basic push_back functionality
TEST(FlexVectorTest, PushBack) {
  auto vec = FlexVector<int>::CreateWithCapacity(8);

  // Add a few elements
  vec.push_back(42);
  vec.push_back(123);
  vec.push_back(7);

  EXPECT_EQ(vec.size(), 3u);
  EXPECT_FALSE(vec.empty());

  // Check values
  EXPECT_EQ(vec[0], 42);
  EXPECT_EQ(vec[1], 123);
  EXPECT_EQ(vec[2], 7);
}

// Test automatic capacity growth
TEST(FlexVectorTest, CapacityGrowth) {
  // Start with small capacity
  constexpr size_t kInitialCapacity = 64;
  auto vec = FlexVector<int>::CreateWithCapacity(kInitialCapacity);

  EXPECT_EQ(vec.capacity(), kInitialCapacity);

  // Fill to initial capacity
  for (size_t i = 0; i < kInitialCapacity; ++i) {
    vec.push_back(static_cast<int>(i));
  }

  EXPECT_EQ(vec.size(), kInitialCapacity);

  // Add one more element to trigger resize
  vec.push_back(100);

  // Capacity should have grown by at least 1.5x
  EXPECT_GE(vec.capacity(), kInitialCapacity * 3 / 2);
  EXPECT_EQ(vec.size(), kInitialCapacity + 1);

  // Verify all elements preserved correctly after resize
  for (size_t i = 0; i < kInitialCapacity; ++i) {
    EXPECT_EQ(vec[i], static_cast<int>(i));
  }
  EXPECT_EQ(vec[kInitialCapacity], 100);
}

// Test that capacity grows to at least a cache line (64 bytes) on first growth
TEST(FlexVectorTest, MinimumCapacityGrowth) {
  auto vec = FlexVector<int>::CreateWithCapacity(1);
  EXPECT_EQ(vec.capacity(), 1u);

  vec.push_back(42);
  EXPECT_EQ(vec.size(), 1u);

  // Growing from 1 triggers at least 64 / sizeof(int) = 16 elements.
  vec.push_back(43);

  EXPECT_GE(vec.capacity(), 64u / sizeof(int));
  EXPECT_EQ(vec[0], 42);
  EXPECT_EQ(vec[1], 43);
}

// Test large growth across multiple power-of-two boundaries
TEST(FlexVectorTest, LargeGrowth) {
  auto vec = FlexVector<int>::CreateWithCapacity(2);

  // Add many elements requiring multiple resizes
  constexpr size_t kNumElements = 1000;
  for (size_t i = 0; i < kNumElements; ++i) {
    vec.push_back(static_cast<int>(i));
  }

  EXPECT_EQ(vec.size(), kNumElements);
  EXPECT_GE(vec.capacity(), kNumElements);

  // Verify all elements are correct
  for (size_t i = 0; i < kNumElements; ++i) {
    EXPECT_EQ(vec[i], static_cast<int>(i));
  }
}

// Test using different data types
TEST(FlexVectorTest, DifferentDataTypes) {
  // Test with double
  {
    auto vec = FlexVector<double>::CreateWithCapacity(4);
    vec.push_back(3.14);
    vec.push_back(2.71);

    EXPECT_EQ(vec.size(), 2u);
    EXPECT_DOUBLE_EQ(vec[0], 3.14);
    EXPECT_DOUBLE_EQ(vec[1], 2.71);
  }

  // Test with a struct
  {
    struct Point {
      int x;
      int y;

      bool operator==(const Point& other) const {
        return x == other.x && y == other.y;
      }
    };

    auto vec = FlexVector<Point>::CreateWithCapacity(4);
    vec.push_back({1, 2});
    vec.push_back({3, 4});

    EXPECT_EQ(vec.size(), 2u);
    EXPECT_EQ(vec[0], (Point{1, 2}));
    EXPECT_EQ(vec[1], (Point{3, 4}));
  }
}

// Test iteration with range-based for loop
TEST(FlexVectorTest, RangeBasedForLoop) {
  auto vec = FlexVector<int>::CreateWithCapacity(8);

  // Add some elements
  vec.push_back(10);
  vec.push_back(20);
  vec.push_back(30);

  // Sum using range-based for
  int sum = 0;
  for (int value : vec) {
    sum += value;
  }

  EXPECT_EQ(sum, 60);
}

// Test data() accessor
TEST(FlexVectorTest, DataAccessor) {
  auto vec = FlexVector<int>::CreateWithCapacity(8);

  vec.push_back(1);
  vec.push_back(2);
  vec.push_back(3);

  // Use data() to access elements
  int* data = vec.data();
  EXPECT_EQ(data[0], 1);
  EXPECT_EQ(data[1], 2);
  EXPECT_EQ(data[2], 3);

  // Modify through data()
  data[1] = 42;
  EXPECT_EQ(vec[1], 42);
}

// Test resize to shrink
TEST(FlexVectorTest, ResizeShrink) {
  auto vec = FlexVector<int>::CreateWithCapacity(64);
  for (size_t i = 0; i < 10; ++i) {
    vec.push_back(static_cast<int>(i * 10));
  }
  EXPECT_EQ(vec.size(), 10u);

  vec.resize(5);
  EXPECT_EQ(vec.size(), 5u);

  // Verify first 5 elements are preserved
  for (size_t i = 0; i < 5; ++i) {
    EXPECT_EQ(vec[i], static_cast<int>(i * 10));
  }
}

TEST(FlexVectorTest, CreateFilled) {
  auto vec = FlexVector<uint32_t>::CreateFilled(100, 0xffffffffu);
  ASSERT_EQ(vec.size(), 100u);
  for (uint64_t i = 0; i < vec.size(); ++i) {
    EXPECT_EQ(vec[i], 0xffffffffu);
  }
}

TEST(FlexVectorTest, TransfersBackingSlabAsBytes) {
  auto vec = FlexVector<int64_t>::CreateWithCapacity(64);
  vec.push_back(10);
  vec.push_back(20);
  int64_t* original_data = vec.data();

  Slab<int64_t> slab = std::move(vec).TakeSlab();
  ASSERT_EQ(slab.size(), 2u);
  EXPECT_EQ(slab.data(), original_data);
  EXPECT_EQ(slab[0], 10);
  EXPECT_EQ(slab[1], 20);

  Slab<uint8_t> bytes = std::move(slab).TakeAsBytes();
  ASSERT_EQ(bytes.size(), 2u * sizeof(int64_t));
  EXPECT_EQ(bytes.data(), reinterpret_cast<uint8_t*>(original_data));
  const int64_t* values = reinterpret_cast<const int64_t*>(bytes.data());
  EXPECT_EQ(values[0], 10);
  EXPECT_EQ(values[1], 20);
}

TEST(FlexVectorTest, Reserve) {
  FlexVector<int> vec;
  vec.push_back(1);
  vec.push_back(2);

  vec.reserve(1000);
  EXPECT_GE(vec.capacity(), 1000u);
  EXPECT_EQ(vec.size(), 2u);
  EXPECT_EQ(vec[0], 1);
  EXPECT_EQ(vec[1], 2);

  // Reserving less than the current capacity is a no-op.
  uint64_t capacity = vec.capacity();
  vec.reserve(10);
  EXPECT_EQ(vec.capacity(), capacity);
}

// Test resize to grow
TEST(FlexVectorTest, ResizeGrow) {
  auto vec = FlexVector<int>::CreateWithCapacity(64);
  vec.push_back(1);
  vec.push_back(2);
  vec.push_back(3);
  EXPECT_EQ(vec.size(), 3u);

  vec.resize(100);
  EXPECT_EQ(vec.size(), 100u);

  // Verify original elements are preserved
  EXPECT_EQ(vec[0], 1);
  EXPECT_EQ(vec[1], 2);
  EXPECT_EQ(vec[2], 3);
}

TEST(FlexVectorTest, ResizeGrowsGeometrically) {
  FlexVector<int> vec;
  vec.resize(1000);
  uint64_t capacity = vec.capacity();
  vec.resize(capacity + 1);
  EXPECT_GE(vec.capacity(), capacity * 3 / 2);
}

TEST(FlexVectorTest, CreatesSpan) {
  auto flex = FlexVector<uint32_t>::CreateFilled(2, 3);
  EXPECT_THAT(flex.span(), testing::ElementsAre(3u, 3u));
  flex.mutable_span().b[0] = 4;
  EXPECT_EQ(flex[0], 4u);
}

TEST(FlexVectorTest, MoveOnlyAndNonTrivialElements) {
  int live = 0;
  struct Tracked {
    explicit Tracked(int v, int* c) : val(v), counter(c) { ++*counter; }
    Tracked(Tracked&& o) noexcept : val(o.val), counter(o.counter) {
      o.counter = nullptr;
    }
    Tracked& operator=(Tracked&& o) noexcept {
      if (this != &o) {
        if (counter) {
          --*counter;
        }
        val = o.val;
        counter = o.counter;
        o.counter = nullptr;
      }
      return *this;
    }
    ~Tracked() {
      if (counter) {
        --*counter;
      }
    }
    int val;
    int* counter;
  };

  {
    FlexVector<Tracked> vec;
    for (int i = 0; i < 20; ++i) {
      vec.emplace_back(i, &live);
    }
    EXPECT_EQ(live, 20);
    EXPECT_EQ(vec[0].val, 0);
    EXPECT_EQ(vec[19].val, 19);

    vec.pop_back();
    EXPECT_EQ(live, 19);

    vec.shrink_to_fit();
    EXPECT_EQ(vec.capacity(), 19u);
    EXPECT_EQ(live, 19);
    EXPECT_EQ(vec[18].val, 18);

    vec.clear();
    EXPECT_EQ(live, 0);
    EXPECT_TRUE(vec.empty());
  }
  EXPECT_EQ(live, 0);
}

TEST(FlexVectorTest, UniquePtrResizeAndShrink) {
  FlexVector<std::unique_ptr<int>> vec;
  vec.push_back(std::make_unique<int>(10));
  vec.resize(4);
  EXPECT_EQ(*vec[0], 10);
  EXPECT_EQ(vec[1], nullptr);
  EXPECT_EQ(vec[3], nullptr);

  vec.resize(1);
  EXPECT_EQ(vec.size(), 1u);
  EXPECT_EQ(*vec[0], 10);

  vec.shrink_to_fit();
  EXPECT_EQ(vec.capacity(), 1u);
}

}  // namespace
}  // namespace perfetto::trace_processor::core
