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

#ifndef SRC_TRACE_PROCESSOR_CORE_MEMORY_MEMORY_BUDGET_H_
#define SRC_TRACE_PROCESSOR_CORE_MEMORY_MEMORY_BUDGET_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/trace_processor/io.h"
#include "src/trace_processor/util/decompressor.h"
#include "src/trace_processor/util/zstd_compressor.h"

namespace perfetto::trace_processor::core {

// Implemented by owners of spillable items registered with a MemoryBudget.
class Spillable {
 public:
  virtual ~Spillable();

  // Spills `item_id` out of memory and releases its resident bytes from the
  // MemoryBudget. Returns true if the item was evicted.
  virtual bool Evict(uint32_t item_id) = 0;
};

// Metadata describing a frame written to a MemoryBudget's spill file.
struct SpillFrame {
  uint64_t offset = 0;
  uint32_t disk_size = 0;
  uint32_t raw_size = 0;
  bool compressed = false;
};

// Coordinates one shared soft memory budget, global FIFO eviction queue,
// lazily opened temporary spill file, Zstd codec context, and bounded L1 read
// cache across table storage and query execution. Single-threaded.
class MemoryBudget {
 public:
  enum class EvictMode : uint8_t {
    kImmediate,
    kDeferred,
  };

  // Creates a budget targeting `limit_bytes` resident bytes, spilling to a
  // temporary file from `file_system` (may be null to disable spilling).
  MemoryBudget(uint64_t limit_bytes, io::FileSystem* file_system);
  ~MemoryBudget();

  MemoryBudget(const MemoryBudget&) = delete;
  MemoryBudget& operator=(const MemoryBudget&) = delete;

  uint64_t limit_bytes() const { return limit_bytes_; }
  uint64_t resident_bytes() const { return resident_bytes_; }
  uint64_t read_cache_bytes() const { return read_cache_bytes_; }
  uint64_t total_bytes() const { return resident_bytes_ + read_cache_bytes_; }
  uint64_t peak_bytes() const { return peak_bytes_; }
  uint64_t evicted_count() const { return evicted_count_; }
  uint64_t disk_bytes_written() const { return disk_bytes_written_; }
  uint64_t read_cache_misses() const { return read_cache_misses_; }
  bool can_spill() const { return file_system_ != nullptr && !spill_failed_; }

  uint32_t AllocateOwnerId() { return next_owner_id_++; }

  // Charges `bytes` of non-spillable memory (e.g. query execution buffers),
  // evicting spillable items if total resident memory exceeds the limit.
  void AddBytes(uint64_t bytes);

  // Releases `bytes` previously charged via AddBytes or TrackSpillable.
  void RemoveBytes(uint64_t bytes);

  // Tracks a spillable item of `bytes` bytes and queues it for FIFO eviction.
  void TrackSpillable(Spillable* owner,
                      uint32_t item_id,
                      uint64_t bytes,
                      EvictMode mode);

  // Evicts other spillable items so reloading `bytes` bytes stays within the
  // budget where possible.
  void ReserveForReload(uint64_t bytes);

  // Drops queued references and cached frames belonging to `owner`.
  void UnregisterOwner(Spillable* owner, uint32_t owner_id);

  // Writes `[header][payload]` to the temporary spill file (Zstd-compressed if
  // smaller). Returns std::nullopt if spilling is unavailable or I/O fails.
  std::optional<SpillFrame> WriteFrame(base::Span<const uint8_t> header,
                                       base::Span<const uint8_t> payload);

  // Reads and decompresses `frame` directly into `dst` (`frame.raw_size`
  // bytes).
  bool ReadFrame(const SpillFrame& frame, uint8_t* dst);

  // Returns a pointer to `frame.raw_size` cached bytes for `(owner_id,
  // item_id)`, loading from disk on a miss. The pointer remains valid until
  // the next GetOrLoadCached or Invalidate* call.
  const uint8_t* GetOrLoadCached(uint32_t owner_id,
                                 uint32_t item_id,
                                 const SpillFrame& frame);

  void InvalidateCache(uint32_t owner_id, uint32_t item_id);
  void InvalidateOwnerCache(uint32_t owner_id);

 private:
  struct PendingItem {
    Spillable* owner = nullptr;
    uint32_t item_id = 0;
  };

  struct CacheSlot {
    uint64_t key = 0;
    uint32_t owner_id = 0;
    bool valid = false;
    std::vector<uint8_t> data;
  };

  static uint64_t MakeCacheKey(uint32_t owner_id, uint32_t item_id) {
    return (static_cast<uint64_t>(owner_id) << 32) | item_id;
  }

  io::File* EnsureFile();
  void UpdatePeak();
  void EvictToBudget(uint64_t target_bytes);
  void EvictCacheSlot(uint32_t idx);
  void CompactQueue();

  uint64_t limit_bytes_ = 0;
  uint64_t read_cache_limit_ = 0;
  io::FileSystem* file_system_ = nullptr;
  std::unique_ptr<io::File> file_;
  uint64_t file_size_ = 0;
  bool spill_failed_ = false;
  bool evicting_ = false;

  uint64_t resident_bytes_ = 0;
  uint64_t read_cache_bytes_ = 0;
  uint64_t peak_bytes_ = 0;
  uint64_t evicted_count_ = 0;
  uint64_t disk_bytes_written_ = 0;
  uint64_t read_cache_misses_ = 0;
  uint32_t next_owner_id_ = 1;

  std::vector<PendingItem> queue_;
  size_t queue_head_ = 0;

  std::unique_ptr<util::ZstdStreamCompressor> compressor_;
  std::unique_ptr<util::Decompressor> decompressor_;
  std::vector<uint8_t> pack_scratch_;
  std::vector<uint8_t> compress_scratch_;
  std::vector<uint8_t> decompress_scratch_;

  std::vector<CacheSlot> cache_slots_;
  base::FlatHashMapV2<uint64_t, uint32_t> cache_index_;
  uint32_t cache_cursor_ = 0;
};

}  // namespace perfetto::trace_processor::core

#endif  // SRC_TRACE_PROCESSOR_CORE_MEMORY_MEMORY_BUDGET_H_
