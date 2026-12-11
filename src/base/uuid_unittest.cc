/*
 * Copyright (C) 2019 The Android Open Source Project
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

#include "perfetto/ext/base/uuid.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <thread>
#include <vector>

#include "perfetto/base/logging.h"
#include "test/gtest_and_gmock.h"

namespace perfetto {
namespace base {
namespace {

// Runs fn(0) ... fn(num_tasks - 1), each on its own thread, and joins them.
template <typename Fn>
void RunInParallel(size_t num_tasks, Fn fn) {
  std::vector<std::thread> threads;
  for (size_t i = 0; i < num_tasks; i++)
    threads.emplace_back(fn, i);
  for (auto& thread : threads)
    thread.join();
}

TEST(UuidTest, DefaultConstructorIsBlank) {
  Uuid a;
  Uuid b;
  EXPECT_EQ(a, b);
  EXPECT_EQ(a.msb(), 0);
  EXPECT_EQ(a.lsb(), 0);
}

TEST(UuidTest, TwoUuidsShouldBeDifferent) {
  Uuid a = Uuidv4();
  Uuid b = Uuidv4();
  EXPECT_NE(a, b);
  EXPECT_EQ(a, a);
  EXPECT_EQ(b, b);
}

TEST(UuidTest, CanRoundTripUuid) {
  Uuid uuid = Uuidv4();
  EXPECT_EQ(Uuid(uuid.ToString()), uuid);
}

TEST(UuidTest, SetGet) {
  Uuid a = Uuidv4();
  Uuid b;
  b.set_lsb_msb(a.lsb(), a.msb());
  EXPECT_EQ(a, b);
}

TEST(UuidTest, LsbMsbConstructor) {
  Uuid uuid(-6605018796207623390, 1314564453825188563);
  EXPECT_EQ(uuid.ToPrettyString(), "123e4567-e89b-12d3-a456-426655443322");
}

TEST(UuidTest, UuidToPrettyString) {
  Uuid uuid;
  uuid.set_lsb_msb(-6605018796207623390, 1314564453825188563);
  EXPECT_EQ(uuid.ToPrettyString(), "123e4567-e89b-12d3-a456-426655443322");
}

TEST(UuidTest, BoolOperator) {
  Uuid uuid;
  EXPECT_FALSE(uuid);

  uuid.set_lsb(1);
  EXPECT_TRUE(uuid);

  uuid.set_lsb(0);
  EXPECT_FALSE(uuid);

  uuid.set_msb(0x80000000);
  EXPECT_TRUE(uuid);

  uuid = Uuid();
  EXPECT_FALSE(uuid);

  uuid = Uuidv4();
  EXPECT_TRUE(uuid);
}

// Generate kRounds UUIDs and check that, for each bit, we see roughly as many
// zeros as ones.
// Marking as DISABLED as this really checks the STD implementation not our
// code. Invoke manually only when needed.
TEST(UuidTest, DISABLED_BitRandomDistribution) {
  const int kRounds = 100000;
  std::array<int64_t, 128> bit_count{};
  for (int i = 0; i < kRounds; i++) {
    Uuid uuid = Uuidv4();
    for (size_t b = 0; b < 64; b++) {
      bit_count[b] += (uint64_t(uuid.lsb()) & (1ull << b)) ? 1 : -1;
      bit_count[64 + b] += (uint64_t(uuid.msb()) & (1ull << b)) ? 1 : -1;
    }
  }

  // By adding +1 / -1 for each one/zero, `bit_count` contains for each bit,
  // their imbalance. In an ideal world we expect `bit_count` to be 0 at each
  // position. In practice we accept a 2% imbalance to pass the test.
  int64_t max_diff = 0;
  for (size_t i = 0; i < bit_count.size(); i++)
    max_diff = std::max(max_diff, std::abs(bit_count[i]));

  const double diff_pct =
      100.0 * static_cast<double>(max_diff) / static_cast<double>(kRounds);
  PERFETTO_DLOG("Max bit imbalance: %.2f %%", diff_pct);

  // Local runs show a 1% imbalance. We take a 5x margin for the test.
  ASSERT_LT(diff_pct, 5.0);
}

// Generates kSpace UUIDs using all the CPUs of the system and checks that
// neither the msb nor the lsb halves collide.
// It takes a few minutes and ~5GB of RAM, hence the disabled-by-default.
TEST(UuidTest, DISABLED_NoCollisions) {
  const size_t kSpace = 300ul * 1000ul * 1000ul;
  const size_t num_threads = std::max(1u, std::thread::hardware_concurrency());

  // Thread t handles the slice [bounds[t], bounds[t + 1]).
  std::vector<size_t> bounds;
  for (size_t t = 0; t <= num_threads; t++)
    bounds.push_back(kSpace * t / num_threads);

  std::vector<uint64_t> msbs(kSpace);
  std::vector<uint64_t> lsbs(kSpace);
  PERFETTO_LOG("Generating %zu UUIDs on %zu threads", kSpace, num_threads);
  RunInParallel(num_threads, [&](size_t t) {
    for (size_t i = bounds[t]; i < bounds[t + 1]; i++) {
      Uuid uuid = Uuidv4();
      msbs[i] = static_cast<uint64_t>(uuid.msb());
      lsbs[i] = static_cast<uint64_t>(uuid.lsb());
    }
  });

  auto count_collisions = [&](std::vector<uint64_t>* v) {
    auto at = [v](size_t i) { return v->begin() + static_cast<ptrdiff_t>(i); };
    // Sort each slice in parallel, then merge pairs of adjacent slices in
    // parallel, doubling the width at each round.
    RunInParallel(num_threads, [&](size_t t) {
      std::sort(at(bounds[t]), at(bounds[t + 1]));
    });
    for (size_t width = 1; width < num_threads; width *= 2) {
      size_t num_merges = (num_threads + 2 * width - 1) / (2 * width);
      RunInParallel(num_merges, [&](size_t m) {
        size_t lo = m * 2 * width;
        size_t mid = std::min(lo + width, num_threads);
        size_t hi = std::min(lo + 2 * width, num_threads);
        std::inplace_merge(at(bounds[lo]), at(bounds[mid]), at(bounds[hi]));
      });
    }
    size_t collisions = 0;
    for (size_t i = 1; i < v->size(); i++)
      collisions += (*v)[i] == (*v)[i - 1] ? 1 : 0;
    return collisions;
  };

  EXPECT_EQ(count_collisions(&msbs), 0u);
  EXPECT_EQ(count_collisions(&lsbs), 0u);
}

}  // namespace
}  // namespace base
}  // namespace perfetto
