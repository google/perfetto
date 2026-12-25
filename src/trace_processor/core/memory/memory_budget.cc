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

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/trace_processor/io.h"
#include "src/trace_processor/util/decompressor.h"
#include "src/trace_processor/util/zstd_compressor.h"

namespace perfetto::trace_processor::core {

Spillable::~Spillable() = default;

MemoryBudget::MemoryBudget(uint64_t limit_bytes, io::FileSystem* file_system)
    : limit_bytes_(limit_bytes), file_system_(file_system) {
  PERFETTO_CHECK(limit_bytes_ > 0);
  uint64_t quarter =
      std::clamp<uint64_t>(limit_bytes_ / 4, 16u << 10, 16u << 20);
  read_cache_limit_ =
      std::max<uint64_t>(1, std::min(limit_bytes_ / 2, quarter));
  if (util::IsZstdSupported()) {
    compressor_ = std::make_unique<util::ZstdStreamCompressor>(/*level=*/1);
    decompressor_ = util::CreateDecompressor(util::CompressionType::kZstd);
  }
}

MemoryBudget::~MemoryBudget() = default;

void MemoryBudget::UpdatePeak() {
  uint64_t total = total_bytes();
  if (total > peak_bytes_) {
    peak_bytes_ = total;
  }
}

void MemoryBudget::AddBytes(uint64_t bytes) {
  resident_bytes_ += bytes;
  UpdatePeak();
  if (total_bytes() > limit_bytes_) {
    EvictToBudget(limit_bytes_);
  }
}

void MemoryBudget::RemoveBytes(uint64_t bytes) {
  PERFETTO_DCHECK(resident_bytes_ >= bytes);
  resident_bytes_ -= bytes;
}

void MemoryBudget::TrackSpillable(Spillable* owner,
                                  uint32_t item_id,
                                  uint64_t bytes,
                                  EvictMode mode) {
  resident_bytes_ += bytes;
  UpdatePeak();
  queue_.push_back(PendingItem{owner, item_id});
  if (mode == EvictMode::kImmediate && total_bytes() > limit_bytes_) {
    EvictToBudget(limit_bytes_);
  }
}

void MemoryBudget::ReserveForReload(uint64_t bytes) {
  uint64_t target = bytes < limit_bytes_ ? limit_bytes_ - bytes : 0;
  if (total_bytes() > target) {
    EvictToBudget(target);
  }
}

void MemoryBudget::UnregisterOwner(Spillable* owner, uint32_t owner_id) {
  for (size_t i = queue_head_; i < queue_.size(); ++i) {
    if (queue_[i].owner == owner) {
      queue_[i].owner = nullptr;
    }
  }
  InvalidateOwnerCache(owner_id);
}

io::File* MemoryBudget::EnsureFile() {
  if (file_) {
    return file_.get();
  }
  if (!can_spill()) {
    return nullptr;
  }
  base::Status st = file_system_->CreateTempFile(&file_);
  if (!st.ok() || !file_) {
    spill_failed_ = true;
    file_.reset();
    return nullptr;
  }
  return file_.get();
}

void MemoryBudget::CompactQueue() {
  size_t write = 0;
  for (size_t i = queue_head_; i < queue_.size(); ++i) {
    if (queue_[i].owner != nullptr) {
      queue_[write++] = queue_[i];
    }
  }
  queue_.resize(write);
  queue_head_ = 0;
}

void MemoryBudget::EvictToBudget(uint64_t target_bytes) {
  if (evicting_ || !can_spill()) {
    return;
  }
  evicting_ = true;
  while (total_bytes() > target_bytes && queue_head_ < queue_.size() &&
         can_spill()) {
    PendingItem item = queue_[queue_head_++];
    if (!item.owner) {
      continue;
    }
    if (item.owner->Evict(item.item_id)) {
      ++evicted_count_;
    }
  }
  if (queue_head_ >= 256 && queue_head_ * 2 >= queue_.size()) {
    CompactQueue();
  } else if (queue_head_ == queue_.size()) {
    queue_.clear();
    queue_head_ = 0;
  }
  evicting_ = false;
}

std::optional<SpillFrame> MemoryBudget::WriteFrame(
    base::Span<const uint8_t> header,
    base::Span<const uint8_t> payload) {
  io::File* f = EnsureFile();
  if (!f) {
    return std::nullopt;
  }
  uint64_t raw_len_u64 = header.size() + payload.size();
  PERFETTO_CHECK(raw_len_u64 <= UINT32_MAX);
  auto raw_len = static_cast<uint32_t>(raw_len_u64);

  const uint8_t* raw_ptr = payload.b;
  if (!header.empty()) {
    pack_scratch_.resize(raw_len);
    memcpy(pack_scratch_.data(), header.b, header.size());
    if (!payload.empty()) {
      memcpy(pack_scratch_.data() + header.size(), payload.b, payload.size());
    }
    raw_ptr = pack_scratch_.data();
  }

  const void* src = raw_ptr;
  uint32_t write_len = raw_len;
  bool compressed = false;
  if (compressor_ && raw_len > 0) {
    compress_scratch_.clear();
    if (compressor_->BeginFrame(raw_len) &&
        compressor_->Append(raw_ptr, raw_len, &compress_scratch_) &&
        compressor_->EndFrame(&compress_scratch_) &&
        compress_scratch_.size() < raw_len) {
      src = compress_scratch_.data();
      write_len = static_cast<uint32_t>(compress_scratch_.size());
      compressed = true;
    }
  }

  uint64_t off = file_size_;
  if (write_len > 0 && !f->WriteAt(off, src, write_len).ok()) {
    spill_failed_ = true;
    return std::nullopt;
  }
  file_size_ += write_len;
  disk_bytes_written_ += write_len;
  return SpillFrame{off, write_len, raw_len, compressed};
}

bool MemoryBudget::ReadFrame(const SpillFrame& frame, uint8_t* dst) {
  if (frame.raw_size == 0) {
    return true;
  }
  io::File* f = EnsureFile();
  if (!f) {
    return false;
  }
  if (!frame.compressed) {
    PERFETTO_CHECK(frame.disk_size == frame.raw_size);
    return f->ReadExact(frame.offset, dst, frame.disk_size).ok();
  }
  decompress_scratch_.resize(frame.disk_size);
  if (!f->ReadExact(frame.offset, decompress_scratch_.data(), frame.disk_size)
           .ok()) {
    return false;
  }
  PERFETTO_CHECK(decompressor_ != nullptr);
  decompressor_->Reset();
  std::optional<util::DecompressedBuffer> out =
      util::DecompressToBuffer(*decompressor_, decompress_scratch_.data(),
                               frame.disk_size, util::FrameMode::kSingleFrame);
  if (!out.has_value() || out->size != frame.raw_size) {
    return false;
  }
  memcpy(dst, out->data.get(), frame.raw_size);
  return true;
}

void MemoryBudget::EvictCacheSlot(uint32_t idx) {
  CacheSlot& slot = cache_slots_[idx];
  if (!slot.valid) {
    return;
  }
  cache_index_.Erase(slot.key);
  PERFETTO_DCHECK(read_cache_bytes_ >= slot.data.size());
  read_cache_bytes_ -= slot.data.size();
  slot.valid = false;
  slot.data.clear();
}

void MemoryBudget::InvalidateCache(uint32_t owner_id, uint32_t item_id) {
  uint64_t key = MakeCacheKey(owner_id, item_id);
  if (uint32_t* idx = cache_index_.Find(key); idx != nullptr) {
    EvictCacheSlot(*idx);
  }
}

void MemoryBudget::InvalidateOwnerCache(uint32_t owner_id) {
  for (uint32_t i = 0; i < cache_slots_.size(); ++i) {
    if (cache_slots_[i].valid && cache_slots_[i].owner_id == owner_id) {
      EvictCacheSlot(i);
    }
  }
}

const uint8_t* MemoryBudget::GetOrLoadCached(uint32_t owner_id,
                                             uint32_t item_id,
                                             const SpillFrame& frame) {
  uint64_t key = MakeCacheKey(owner_id, item_id);
  if (uint32_t* idx = cache_index_.Find(key); idx != nullptr) {
    return cache_slots_[*idx].data.data();
  }
  ++read_cache_misses_;

  if (cache_slots_.empty()) {
    uint64_t max_slots =
        std::max<uint64_t>(read_cache_limit_ / (16u * 1024u), 8u);
    cache_slots_.resize(static_cast<size_t>(max_slots));
  }
  auto num_slots = static_cast<uint32_t>(cache_slots_.size());
  uint32_t slot_idx = cache_cursor_;
  cache_cursor_ = (cache_cursor_ + 1) % num_slots;

  EvictCacheSlot(slot_idx);
  for (uint32_t probe = cache_cursor_;
       read_cache_bytes_ + frame.raw_size > read_cache_limit_ &&
       probe != slot_idx;
       probe = (probe + 1) % num_slots) {
    EvictCacheSlot(probe);
  }

  CacheSlot& dst = cache_slots_[slot_idx];
  dst.data.resize(frame.raw_size);
  if (!ReadFrame(frame, dst.data.data())) {
    dst.data.clear();
    return nullptr;
  }
  dst.key = key;
  dst.owner_id = owner_id;
  dst.valid = true;
  cache_index_.Insert(key, slot_idx);
  read_cache_bytes_ += frame.raw_size;
  UpdatePeak();
  return dst.data.data();
}

}  // namespace perfetto::trace_processor::core
