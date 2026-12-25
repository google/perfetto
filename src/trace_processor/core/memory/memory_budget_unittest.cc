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

#include "src/trace_processor/core/memory/memory_budget.h"

#include <cstdint>
#include <cstring>
#include <optional>
#include <vector>

#include "perfetto/ext/base/span.h"
#include "perfetto/trace_processor/io.h"
#include "src/trace_processor/local_file_system.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core {
namespace {

struct FakeChunk {
  std::vector<uint8_t> header;
  std::vector<uint8_t> payload;
  std::optional<SpillFrame> spilled;
  bool resident = false;
};

class FakeSpillable final : public Spillable {
 public:
  explicit FakeSpillable(MemoryBudget* budget)
      : budget_(budget), owner_id_(budget->AllocateOwnerId()) {}

  ~FakeSpillable() override {
    for (FakeChunk& c : chunks_) {
      if (c.resident) {
        budget_->RemoveBytes(c.header.size() + c.payload.size());
        c.resident = false;
      }
    }
    budget_->UnregisterOwner(this, owner_id_);
  }

  uint32_t AddChunk(std::vector<uint8_t> header,
                    std::vector<uint8_t> payload,
                    MemoryBudget::EvictMode mode) {
    uint32_t id = static_cast<uint32_t>(chunks_.size());
    uint64_t bytes = header.size() + payload.size();
    chunks_.push_back(FakeChunk{std::move(header), std::move(payload),
                                std::nullopt, /*resident=*/true});
    budget_->TrackSpillable(this, id, bytes, mode);
    return id;
  }

  bool Evict(uint32_t item_id) override {
    FakeChunk& c = chunks_[item_id];
    if (!c.resident) {
      return false;
    }
    std::optional<SpillFrame> frame =
        budget_->WriteFrame(base::Span<const uint8_t>(c.header),
                            base::Span<const uint8_t>(c.payload));
    if (!frame.has_value()) {
      return false;
    }
    uint64_t bytes = c.header.size() + c.payload.size();
    c.spilled = *frame;
    c.resident = false;
    c.header.clear();
    c.payload.clear();
    budget_->RemoveBytes(bytes);
    evicted_order_.push_back(item_id);
    return true;
  }

  const FakeChunk& chunk(uint32_t id) const { return chunks_[id]; }
  uint32_t owner_id() const { return owner_id_; }
  const std::vector<uint32_t>& evicted_order() const { return evicted_order_; }

 private:
  MemoryBudget* budget_;
  uint32_t owner_id_;
  std::vector<FakeChunk> chunks_;
  std::vector<uint32_t> evicted_order_;
};

std::vector<uint8_t> MakePattern(size_t size, uint8_t seed) {
  std::vector<uint8_t> out(size);
  for (size_t i = 0; i < size; ++i) {
    out[i] = static_cast<uint8_t>((i * 31 + seed) & 0xff);
  }
  return out;
}

TEST(MemoryBudgetTest, FifoEvictionAndCachedReload) {
  MemoryBudget budget(16u * 1024u, io::CreateLocalFileSystem());
  FakeSpillable owner(&budget);

  // Add 4 x 8 KB chunks under a 16 KB limit: chunks 0 and 1 must evict in FIFO
  // order while chunks 2 and 3 remain resident.
  std::vector<std::vector<uint8_t>> expected_hdrs;
  std::vector<std::vector<uint8_t>> expected_payloads;
  for (uint32_t i = 0; i < 4; ++i) {
    auto hdr = MakePattern(256, static_cast<uint8_t>(i));
    auto body = MakePattern(8192 - 256, static_cast<uint8_t>(i + 10));
    expected_hdrs.push_back(hdr);
    expected_payloads.push_back(body);
    owner.AddChunk(std::move(hdr), std::move(body),
                   MemoryBudget::EvictMode::kImmediate);
  }

  EXPECT_EQ(budget.evicted_count(), 2u);
  EXPECT_EQ(owner.evicted_order(), (std::vector<uint32_t>{0, 1}));
  EXPECT_LE(budget.resident_bytes(), 16u * 1024u);
  EXPECT_GT(budget.disk_bytes_written(), 0u);
  EXPECT_FALSE(owner.chunk(0).resident);
  EXPECT_FALSE(owner.chunk(1).resident);
  EXPECT_TRUE(owner.chunk(2).resident);
  EXPECT_TRUE(owner.chunk(3).resident);

  // Read chunk 0 through the L1 cache twice (1 miss, then 1 hit).
  const SpillFrame& f0 = *owner.chunk(0).spilled;
  const uint8_t* p0 = budget.GetOrLoadCached(owner.owner_id(), 0, f0);
  ASSERT_NE(p0, nullptr);
  EXPECT_EQ(budget.read_cache_misses(), 1u);
  EXPECT_EQ(memcmp(p0, expected_hdrs[0].data(), expected_hdrs[0].size()), 0);
  EXPECT_EQ(memcmp(p0 + expected_hdrs[0].size(), expected_payloads[0].data(),
                   expected_payloads[0].size()),
            0);

  const uint8_t* p0_again = budget.GetOrLoadCached(owner.owner_id(), 0, f0);
  EXPECT_EQ(p0_again, p0);
  EXPECT_EQ(budget.read_cache_misses(), 1u);

  // Direct ReadFrame round-trips into caller buffer.
  std::vector<uint8_t> direct(f0.raw_size);
  ASSERT_TRUE(budget.ReadFrame(f0, direct.data()));
  EXPECT_EQ(memcmp(direct.data() + expected_hdrs[0].size(),
                   expected_payloads[0].data(), expected_payloads[0].size()),
            0);

  // Invalidating removes the cached entry.
  budget.InvalidateCache(owner.owner_id(), 0);
  EXPECT_EQ(budget.read_cache_bytes(), 0u);
  ASSERT_NE(budget.GetOrLoadCached(owner.owner_id(), 0, f0), nullptr);
  EXPECT_EQ(budget.read_cache_misses(), 2u);
}

TEST(MemoryBudgetTest, NonSpillableBytesEvictSpillableChunks) {
  MemoryBudget budget(16u * 1024u, io::CreateLocalFileSystem());
  FakeSpillable owner(&budget);

  owner.AddChunk({}, MakePattern(8192, 1), MemoryBudget::EvictMode::kImmediate);
  owner.AddChunk({}, MakePattern(8192, 2), MemoryBudget::EvictMode::kImmediate);
  EXPECT_EQ(budget.evicted_count(), 0u);
  EXPECT_EQ(budget.resident_bytes(), 16u * 1024u);

  // Charging 8 KB of non-spillable execution memory evicts chunk 0.
  budget.AddBytes(8192);
  EXPECT_EQ(budget.evicted_count(), 1u);
  EXPECT_FALSE(owner.chunk(0).resident);
  EXPECT_TRUE(owner.chunk(1).resident);
  EXPECT_EQ(budget.resident_bytes(), 16u * 1024u);

  // Charging 16 KB more evicts chunk 1 and stays soft-bounded (does not crash).
  budget.AddBytes(16384);
  EXPECT_EQ(budget.evicted_count(), 2u);
  EXPECT_FALSE(owner.chunk(1).resident);
  EXPECT_EQ(budget.resident_bytes(), 24u * 1024u);
  EXPECT_GE(budget.peak_bytes(), 24u * 1024u);

  budget.RemoveBytes(8192 + 16384);
  EXPECT_EQ(budget.resident_bytes(), 0u);
}

TEST(MemoryBudgetTest, GracefulDegradationWithoutTempFileSupport) {
  MemoryBudget budget(8u * 1024u, io::CreateNoopFileSystem());
  FakeSpillable owner(&budget);

  // Pushing past the limit when CreateTempFile fails keeps chunks resident
  // without crashing.
  owner.AddChunk({}, MakePattern(8192, 1), MemoryBudget::EvictMode::kImmediate);
  owner.AddChunk({}, MakePattern(8192, 2), MemoryBudget::EvictMode::kImmediate);

  EXPECT_FALSE(budget.can_spill());
  EXPECT_EQ(budget.evicted_count(), 0u);
  EXPECT_TRUE(owner.chunk(0).resident);
  EXPECT_TRUE(owner.chunk(1).resident);
  EXPECT_EQ(budget.resident_bytes(), 16u * 1024u);
}

TEST(MemoryBudgetTest, UnregisterOwnerDropsQueueAndCache) {
  MemoryBudget budget(32u * 1024u, io::CreateLocalFileSystem());
  {
    FakeSpillable transient(&budget);
    transient.AddChunk({}, MakePattern(16384, 1),
                       MemoryBudget::EvictMode::kDeferred);
    transient.AddChunk({}, MakePattern(16384, 2),
                       MemoryBudget::EvictMode::kDeferred);
    budget.ReserveForReload(16384);
    ASSERT_TRUE(transient.chunk(0).spilled.has_value());
    ASSERT_NE(budget.GetOrLoadCached(transient.owner_id(), 0,
                                     *transient.chunk(0).spilled),
              nullptr);
    EXPECT_GT(budget.read_cache_bytes(), 0u);
  }
  // Destructor unregistered owner: resident bytes, cache bytes, and queued
  // entries are all cleaned up safely.
  EXPECT_EQ(budget.resident_bytes(), 0u);
  EXPECT_EQ(budget.read_cache_bytes(), 0u);

  // Subsequent pressure safely skips tombstoned entries.
  budget.AddBytes(64u * 1024u);
  budget.RemoveBytes(64u * 1024u);
  EXPECT_EQ(budget.resident_bytes(), 0u);
}

}  // namespace
}  // namespace perfetto::trace_processor::core
