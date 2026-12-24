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

#include "src/trace_processor/core/dataframe/disk_spill.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/trace_processor/io.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/util/decompressor.h"
#include "src/trace_processor/util/zstd_compressor.h"

namespace perfetto::trace_processor::core::dataframe {

SpillableStore::~SpillableStore() = default;

namespace {

uint64_t MakeCacheKey(uint32_t col_id, uint32_t chunk) {
  return (uint64_t{col_id} << 32) | uint64_t{chunk};
}

}  // namespace

// static
std::shared_ptr<DiskSpillPool> DiskSpillPool::Create(
    uint64_t memory_limit_bytes,
    io::FileSystem* file_system) {
  return std::shared_ptr<DiskSpillPool>(
      new DiskSpillPool(memory_limit_bytes, file_system));
}

DiskSpillPool::DiskSpillPool(uint64_t memory_limit_bytes,
                             io::FileSystem* file_system)
    : memory_limit_bytes_(memory_limit_bytes),
      write_budget_bytes_(
          std::max<uint64_t>(memory_limit_bytes / 2, 64u * 1024u)),
      read_cache_budget_bytes_(
          std::max<uint64_t>(memory_limit_bytes > write_budget_bytes_
                                 ? memory_limit_bytes - write_budget_bytes_
                                 : 0,
                             64u * 1024u)),
      file_system_(file_system) {
  if (util::IsZstdSupported()) {
    compressor_ = std::make_unique<util::ZstdStreamCompressor>(/*level=*/1);
    decompressor_ = util::CreateDecompressor(util::CompressionType::kZstd);
  }
}

DiskSpillPool::~DiskSpillPool() = default;

io::File* DiskSpillPool::EnsureFile() {
  if (!file_) {
    PERFETTO_CHECK(file_system_ != nullptr);
    base::Status st = file_system_->CreateTempFile(&file_);
    PERFETTO_CHECK(st.ok());
    PERFETTO_CHECK(file_ != nullptr);
  }
  return file_.get();
}

void DiskSpillPool::TrackResidentChunk(SpillableStore* owner,
                                       uint32_t chunk,
                                       uint32_t bytes,
                                       bool evict_now) {
  resident_write_bytes_ += bytes;
  evict_queue_.push_back(PendingChunk{owner, chunk});
  if (evict_now) {
    EvictToBudget(write_budget_bytes_);
  }
}

void DiskSpillPool::EvictForReload(uint32_t bytes_needed) {
  EvictToBudget(write_budget_bytes_ > bytes_needed
                    ? write_budget_bytes_ - bytes_needed
                    : 0);
}

void DiskSpillPool::EvictToBudget(uint64_t target_bytes) {
  while (resident_write_bytes_ > target_bytes &&
         evict_head_ < evict_queue_.size()) {
    PendingChunk p = evict_queue_[evict_head_++];
    if (p.owner != nullptr) {
      p.owner->EvictChunk(p.chunk);
    }
  }
  if (evict_head_ >= 4096 && evict_head_ * 2 >= evict_queue_.size()) {
    evict_queue_.erase(
        evict_queue_.begin(),
        evict_queue_.begin() + static_cast<std::ptrdiff_t>(evict_head_));
    evict_head_ = 0;
  }
}

void DiskSpillPool::UnregisterOwner(SpillableStore* owner) {
  for (size_t i = evict_head_; i < evict_queue_.size(); ++i) {
    if (evict_queue_[i].owner == owner) {
      evict_queue_[i].owner = nullptr;
    }
  }
}

uint64_t DiskSpillPool::WriteFrame(const ChunkBits* validity,
                                   const void* values,
                                   uint32_t value_bytes,
                                   uint32_t* out_disk_size,
                                   bool* out_compressed) {
  uint32_t raw_len = value_bytes + (validity ? kValidityBytes : 0);
  const uint8_t* raw_ptr = static_cast<const uint8_t*>(values);
  if (validity) {
    pack_scratch_.resize(raw_len);
    memcpy(pack_scratch_.data(), validity, kValidityBytes);
    if (value_bytes > 0) {
      memcpy(pack_scratch_.data() + kValidityBytes, values, value_bytes);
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
  PERFETTO_CHECK(EnsureFile()->WriteAt(off, src, write_len).ok());
  file_size_ += write_len;
  disk_bytes_written_ += write_len;
  *out_disk_size = write_len;
  *out_compressed = compressed;
  return off;
}

bool DiskSpillPool::ReadFrame(uint64_t offset,
                              uint32_t disk_size,
                              bool compressed,
                              uint32_t expected_raw_len,
                              uint8_t* dst) {
  io::File* f = EnsureFile();
  size_t n = 0;
  if (!compressed) {
    PERFETTO_CHECK(disk_size == expected_raw_len);
    return f->ReadAt(offset, dst, disk_size, &n).ok() && n == disk_size;
  }
  decompress_scratch_.resize(disk_size);
  if (!f->ReadAt(offset, decompress_scratch_.data(), disk_size, &n).ok() ||
      n != disk_size) {
    return false;
  }
  PERFETTO_CHECK(decompressor_ != nullptr);
  decompressor_->Reset();
  auto out =
      util::DecompressToBuffer(*decompressor_, decompress_scratch_.data(),
                               disk_size, util::FrameMode::kSingleFrame);
  if (!out.has_value() || out->size != expected_raw_len) {
    return false;
  }
  memcpy(dst, out->data.get(), expected_raw_len);
  return true;
}

void DiskSpillPool::InvalidateCache(uint32_t col_id, uint32_t chunk) {
  uint64_t key = MakeCacheKey(col_id, chunk);
  auto* idx = read_cache_index_.Find(key);
  if (idx == nullptr) {
    return;
  }
  CachedSpilledChunk& slot = read_cache_slots_[*idx];
  read_cache_index_.Erase(key);
  if (slot.valid) {
    read_cache_bytes_ -= slot.raw.size();
    slot.valid = false;
    slot.raw.clear();
  }
}

const CachedSpilledChunk* DiskSpillPool::GetOrLoadCached(uint32_t col_id,
                                                         uint32_t chunk,
                                                         uint64_t offset,
                                                         uint32_t disk_size,
                                                         bool compressed,
                                                         uint32_t raw_len,
                                                         bool has_validity,
                                                         bool sparse) {
  uint64_t key = MakeCacheKey(col_id, chunk);
  if (auto* idx = read_cache_index_.Find(key); idx != nullptr) {
    return &read_cache_slots_[*idx];
  }
  ++read_cache_misses_;

  if (read_cache_slots_.empty()) {
    uint64_t max_slots =
        std::max<uint64_t>(read_cache_budget_bytes_ / (16u * 1024u), 8u);
    read_cache_slots_.resize(static_cast<size_t>(max_slots));
  }
  auto num_slots = static_cast<uint32_t>(read_cache_slots_.size());
  uint32_t slot_idx = read_cache_cursor_;
  read_cache_cursor_ = (read_cache_cursor_ + 1) % num_slots;

  auto evict_slot = [&](uint32_t idx) {
    CachedSpilledChunk& s = read_cache_slots_[idx];
    if (!s.valid) {
      return;
    }
    read_cache_index_.Erase(s.key);
    read_cache_bytes_ -= s.raw.size();
    s.valid = false;
    s.raw.clear();
  };
  evict_slot(slot_idx);
  for (uint32_t probe = read_cache_cursor_;
       read_cache_bytes_ + raw_len > read_cache_budget_bytes_ &&
       probe != slot_idx;
       probe = (probe + 1) % num_slots) {
    evict_slot(probe);
  }

  CachedSpilledChunk& dst = read_cache_slots_[slot_idx];
  dst.raw.resize(raw_len);
  PERFETTO_CHECK(
      ReadFrame(offset, disk_size, compressed, raw_len, dst.raw.data()));
  dst.key = key;
  dst.valid = true;
  dst.has_validity = has_validity;
  dst.sparse = sparse;
  read_cache_index_.Insert(key, slot_idx);
  read_cache_bytes_ += raw_len;
  return &dst;
}

}  // namespace perfetto::trace_processor::core::dataframe
