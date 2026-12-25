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

#include <cstdint>
#include <vector>

#include "perfetto/ext/base/span.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/memory/memory_budget.h"
#include "src/trace_processor/local_file_system.h"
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
                        base::Span<const uint32_t> values,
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

}  // namespace

namespace {

TEST(BufferPoolTest, StorageIsSizedForTheWidthTaken) {
  BufferPool pool;
  EXPECT_EQ(pool.Take(4).chunk().storage.size(), kMaxBatchRows * 4u);
  EXPECT_EQ(pool.Take(8).chunk().storage.size(), kMaxBatchRows * 8u);
  EXPECT_EQ(pool.Take(16).chunk().storage.size(), kMaxBatchRows * 16u);
}

// A buffer given back is the next of its width given out, and never one of
// another width.
TEST(BufferPoolTest, ReusesTheLastBufferGivenBackOfTheSameWidth) {
  BufferPool pool;
  const ColumnChunk* narrow;
  const ColumnChunk* wide;
  {
    ColumnBuffer a = pool.Take(4);
    ColumnBuffer b = pool.Take(8);
    narrow = &a.chunk();
    wide = &b.chunk();
  }
  uint64_t allocated = pool.allocated_bytes();
  EXPECT_EQ(allocated, kMaxBatchRows * (4u + 8u));

  ColumnBuffer c = pool.Take(8);
  EXPECT_EQ(&c.chunk(), wide);
  ColumnBuffer d = pool.Take(8);
  EXPECT_NE(&d.chunk(), narrow);
  ColumnBuffer e = pool.Take(4);
  EXPECT_EQ(&e.chunk(), narrow);
  EXPECT_EQ(pool.allocated_bytes(), allocated + kMaxBatchRows * 8u);
}

// A buffer comes back only once no copy of its handle is left.
TEST(BufferPoolTest, ABufferHeldByACopyIsNotGivenOut) {
  BufferPool pool;
  ColumnBuffer copy;
  const ColumnChunk* held;
  {
    ColumnBuffer original = pool.Take(8);
    held = &original.chunk();
    copy = original;
  }
  EXPECT_NE(&pool.Take(8).chunk(), held);
  copy = ColumnBuffer();
  EXPECT_EQ(&pool.Take(8).chunk(), held);
}

TEST(BufferPoolTest, ValueWidthMatchesTheValuesStored) {
  EXPECT_EQ(ValueWidth(StorageType{Id{}}), 4u);
  EXPECT_EQ(ValueWidth(StorageType{Uint32{}}), 4u);
  EXPECT_EQ(ValueWidth(StorageType{Int32{}}), 4u);
  EXPECT_EQ(ValueWidth(StorageType{String{}}), 4u);
  EXPECT_EQ(ValueWidth(StorageType{Int64{}}), 8u);
  EXPECT_EQ(ValueWidth(StorageType{Double{}}), 8u);
  EXPECT_EQ(ValueWidth(ColumnView::Variants(nullptr)), sizeof(Variant));
}

TEST(BufferPoolTest, ChargesSharedMemoryBudgetAndTriggersEviction) {
  class FakeOwner final : public Spillable {
   public:
    explicit FakeOwner(MemoryBudget* budget)
        : budget_(budget), owner_id_(budget->AllocateOwnerId()) {}
    ~FakeOwner() override {
      if (resident_) {
        budget_->RemoveBytes(bytes_);
      }
      budget_->UnregisterOwner(this, owner_id_);
    }
    void Track(uint64_t bytes) {
      bytes_ = bytes;
      resident_ = true;
      budget_->TrackSpillable(this, 0, bytes,
                              MemoryBudget::EvictMode::kDeferred);
    }
    bool Evict(uint32_t) override {
      if (!resident_) {
        return false;
      }
      resident_ = false;
      budget_->RemoveBytes(bytes_);
      return true;
    }
    bool resident() const { return resident_; }

   private:
    MemoryBudget* budget_;
    uint32_t owner_id_;
    uint64_t bytes_ = 0;
    bool resident_ = false;
  };

  MemoryBudget budget(kMaxBatchRows * 8u, io::CreateLocalFileSystem());
  FakeOwner table_chunk(&budget);
  table_chunk.Track(kMaxBatchRows * 8u);
  ASSERT_TRUE(table_chunk.resident());
  EXPECT_EQ(budget.resident_bytes(), kMaxBatchRows * 8u);

  {
    BufferPool pool;
    pool.SetMemoryBudget(&budget);
    ColumnBuffer buf = pool.Take(8);
    EXPECT_EQ(pool.allocated_bytes(), kMaxBatchRows * 8u);
    EXPECT_FALSE(table_chunk.resident());
    EXPECT_EQ(budget.evicted_count(), 1u);
    EXPECT_EQ(budget.resident_bytes(), kMaxBatchRows * 8u);
  }
  EXPECT_EQ(budget.resident_bytes(), 0u);
}

}  // namespace
}  // namespace perfetto::trace_processor::core::exec
