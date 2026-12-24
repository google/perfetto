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

#ifndef SRC_TRACE_PROCESSOR_CORE_DATAFRAME_DISK_SPILL_H_
#define SRC_TRACE_PROCESSOR_CORE_DATAFRAME_DISK_SPILL_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/trace_processor/io.h"
#include "src/trace_processor/core/dataframe/column_store.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/util/decompressor.h"
#include "src/trace_processor/util/zstd_compressor.h"

namespace perfetto::trace_processor::core::dataframe {

// Implemented by chunked column stores registered with a DiskSpillPool.
class SpillableStore {
 public:
  virtual ~SpillableStore();
  virtual bool EvictChunk(uint32_t chunk) = 0;
};

// Raw spilled chunk frame cached in memory: `[ChunkBits (if
// nullable)][values]`.
struct CachedSpilledChunk {
  static constexpr uint32_t kValidityBytes =
      ChunkBits::kWords * sizeof(uint64_t);

  uint64_t key = 0;
  bool valid = false;
  bool has_validity = false;
  bool sparse = false;
  std::vector<uint8_t> raw;

  const ChunkBits* validity() const {
    return has_validity ? reinterpret_cast<const ChunkBits*>(raw.data())
                        : nullptr;
  }
  const uint8_t* values() const {
    return raw.data() + (has_validity ? kValidityBytes : 0);
  }
  size_t value_bytes() const {
    return raw.size() - (has_validity ? kValidityBytes : 0);
  }
};

// Coordinates one shared memory budget, global FIFO eviction queue, lazily
// opened temporary io::File, reusable Zstd codec context, and bounded L1 read
// cache across all columns in one or more Dataframes. Single-threaded.
class DiskSpillPool {
 public:
  static constexpr uint32_t kValidityBytes = CachedSpilledChunk::kValidityBytes;

  static std::shared_ptr<DiskSpillPool> Create(uint64_t memory_limit_bytes,
                                               io::FileSystem* file_system);

  DiskSpillPool(const DiskSpillPool&) = delete;
  DiskSpillPool& operator=(const DiskSpillPool&) = delete;
  ~DiskSpillPool();

  uint64_t memory_limit_bytes() const { return memory_limit_bytes_; }
  uint64_t resident_write_bytes() const { return resident_write_bytes_; }
  uint64_t read_cache_bytes() const { return read_cache_bytes_; }
  uint64_t evicted_chunks() const { return evicted_chunks_; }
  uint64_t reloaded_chunks() const { return reloaded_chunks_; }
  uint64_t disk_bytes_written() const { return disk_bytes_written_; }
  uint64_t read_cache_misses() const { return read_cache_misses_; }

  uint32_t AllocateColumnId() { return next_col_id_++; }
  void AdjustResidentBytes(int64_t delta) {
    resident_write_bytes_ = static_cast<uint64_t>(
        static_cast<int64_t>(resident_write_bytes_) + delta);
  }
  void TrackResidentChunk(SpillableStore* owner,
                          uint32_t chunk,
                          uint32_t bytes,
                          bool evict_now);
  void EvictForReload(uint32_t bytes_needed);
  void UnregisterOwner(SpillableStore* owner);
  void NoteEvicted() { ++evicted_chunks_; }
  void NoteReloaded() { ++reloaded_chunks_; }

  uint64_t WriteFrame(const ChunkBits* validity,
                      const void* values,
                      uint32_t value_bytes,
                      uint32_t* out_disk_size,
                      bool* out_compressed);
  const CachedSpilledChunk* GetOrLoadCached(uint32_t col_id,
                                            uint32_t chunk,
                                            uint64_t offset,
                                            uint32_t disk_size,
                                            bool compressed,
                                            uint32_t raw_len,
                                            bool has_validity,
                                            bool sparse);
  void InvalidateCache(uint32_t col_id, uint32_t chunk);

 private:
  struct PendingChunk {
    SpillableStore* owner = nullptr;
    uint32_t chunk = 0;
  };

  DiskSpillPool(uint64_t memory_limit_bytes, io::FileSystem* file_system);
  io::File* EnsureFile();
  void EvictToBudget(uint64_t target_bytes);
  bool ReadFrame(uint64_t offset,
                 uint32_t disk_size,
                 bool compressed,
                 uint32_t expected_raw_len,
                 uint8_t* dst);

  uint64_t memory_limit_bytes_ = 0;
  uint64_t write_budget_bytes_ = 0;
  uint64_t read_cache_budget_bytes_ = 0;

  uint32_t next_col_id_ = 1;
  uint64_t resident_write_bytes_ = 0;
  uint64_t read_cache_bytes_ = 0;
  uint64_t evicted_chunks_ = 0;
  uint64_t reloaded_chunks_ = 0;
  uint64_t disk_bytes_written_ = 0;
  uint64_t read_cache_misses_ = 0;

  std::vector<PendingChunk> evict_queue_;
  size_t evict_head_ = 0;

  io::FileSystem* file_system_ = nullptr;
  std::unique_ptr<io::File> file_;
  uint64_t file_size_ = 0;

  std::unique_ptr<util::ZstdStreamCompressor> compressor_;
  std::unique_ptr<util::Decompressor> decompressor_;
  std::vector<uint8_t> pack_scratch_;
  std::vector<uint8_t> compress_scratch_;
  std::vector<uint8_t> decompress_scratch_;

  std::vector<CachedSpilledChunk> read_cache_slots_;
  base::FlatHashMapV2<uint64_t, uint32_t> read_cache_index_;
  uint32_t read_cache_cursor_ = 0;
};

// Returns a ColumnStoreFactory that constructs disk-spilling ChunkedColumnStore
// instances sharing `pool`.
ColumnStoreFactory MakeDiskSpillColumnStoreFactory(
    std::shared_ptr<DiskSpillPool> pool);

}  // namespace perfetto::trace_processor::core::dataframe

#endif  // SRC_TRACE_PROCESSOR_CORE_DATAFRAME_DISK_SPILL_H_
