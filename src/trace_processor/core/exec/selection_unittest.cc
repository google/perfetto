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

#include "src/trace_processor/core/exec/selection.h"

#include <cstdint>
#include <vector>

#include "src/trace_processor/core/util/simd.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core::exec {
namespace {

std::vector<uint32_t> Kept(const Selection& selection) {
  std::vector<uint32_t> rows;
  for (uint32_t i = 0; i < selection.size(); ++i) {
    rows.push_back(selection[i]);
  }
  return rows;
}

// One pseudo-random value per row, where roughly one row in every `one_in`
// is 7.
std::vector<uint32_t> Values(uint32_t rows, uint32_t one_in) {
  std::vector<uint32_t> values(rows);
  uint32_t state = 12345;
  for (uint32_t& value : values) {
    state = state * 1103515245 + 12345;
    value = (state >> 16) % one_in == 0 ? 7 : state >> 16;
  }
  return values;
}

// Checks KeepMatching() on `selection` against a simple row-by-row loop.
void ExpectKeepMatching(Selection& selection,
                        const std::vector<uint32_t>& values,
                        bool equal) {
  std::vector<uint32_t> expected;
  for (uint32_t row : Kept(selection)) {
    if ((values[row] == 7) == equal) {
      expected.push_back(row);
    }
  }
  selection.KeepMatching(values.data(), 7, equal);
  EXPECT_EQ(Kept(selection), expected);
}

TEST(SelectionTest, KeepMatchingAPrefix) {
  for (uint32_t rows : {0u, 1u, 7u, 8u, 9u, 16u, 37u, kMaxBatchRows}) {
    for (uint32_t one_in : {1u, 2u, 10u, 1000u}) {
      for (bool equal : {true, false}) {
        std::vector<uint32_t> values = Values(rows, one_in);
        Selection selection;
        selection.Reset(rows);
        ExpectKeepMatching(selection, values, equal);
      }
    }
  }
}

TEST(SelectionTest, KeepMatchingIndices) {
  std::vector<uint32_t> values = Values(kMaxBatchRows, 3);
  Selection selection;
  selection.Reset(kMaxBatchRows);
  std::vector<uint32_t> odd;
  for (uint32_t row = 1; row < kMaxBatchRows; row += 2) {
    odd.push_back(row);
  }
  selection.KeepRows({odd.data(), odd.data() + odd.size()});
  ExpectKeepMatching(selection, values, false);
  ExpectKeepMatching(selection, values, true);
}

TEST(SelectionTest, KeepMatchingTheFirstRowsStaysAPrefix) {
  std::vector<uint32_t> values(20, 7);
  values[18] = 0;
  values[19] = 0;
  Selection selection;
  selection.Reset(20);
  selection.KeepMatching(values.data(), 7, true);
  EXPECT_TRUE(selection.prefix());
  EXPECT_EQ(selection.size(), 18u);
}

#if PERFETTO_TP_SIMD()
// The rows of `mask_rows` whose bit is set in `mask`.
std::vector<uint32_t> MaskRows(const uint64_t* mask, uint32_t mask_rows) {
  std::vector<uint32_t> rows;
  for (uint32_t i = 0; i < mask_rows; ++i) {
    if ((mask[i / 64] >> (i % 64)) & 1) {
      rows.push_back(i);
    }
  }
  return rows;
}

TEST(SelectionTest, KeepMaskKeepsTheMaskUntilChanged) {
  if (!simd::Enabled()) {
    GTEST_SKIP() << "No vector kernels on this CPU";
  }
  uint64_t mask[kMaxBatchRows / 64] = {};
  for (uint32_t i = 0; i < 100; i += 3) {
    mask[i / 64] |= uint64_t{1} << (i % 64);
  }
  Selection selection;
  selection.Reset(100);
  selection.KeepMask(mask);
  ASSERT_TRUE(selection.masked());
  EXPECT_EQ(selection.mask_rows(), 100u);
  EXPECT_EQ(MaskRows(selection.mask(), 100), Kept(selection));

  // A copy keeps it.
  Selection copy;
  copy.CopyFrom(selection);
  ASSERT_TRUE(copy.masked());
  EXPECT_EQ(MaskRows(copy.mask(), copy.mask_rows()), Kept(selection));

  // Every change drops it.
  Selection changed;
  changed.CopyFrom(selection);
  changed.KeepRange(1, 3);
  EXPECT_FALSE(changed.masked());
  changed.CopyFrom(selection);
  changed.Reverse();
  EXPECT_FALSE(changed.masked());
  changed.CopyFrom(selection);
  std::vector<uint32_t> first = {0, 1};
  changed.Keep({first.data(), first.data() + first.size()});
  EXPECT_FALSE(changed.masked());
  changed.CopyFrom(selection);
  changed.Reset(10);
  EXPECT_FALSE(changed.masked());

  // Keeping every row leaves a prefix, with no mask.
  uint64_t all[kMaxBatchRows / 64] = {~uint64_t{0}, (uint64_t{1} << 36) - 1};
  Selection whole;
  whole.Reset(100);
  whole.KeepMask(all);
  EXPECT_TRUE(whole.prefix());
  EXPECT_FALSE(whole.masked());
}
#endif

}  // namespace
}  // namespace perfetto::trace_processor::core::exec
