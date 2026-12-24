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

#ifndef SRC_TRACE_PROCESSOR_CORE_DATAFRAME_COLUMN_STORE_H_
#define SRC_TRACE_PROCESSOR_CORE_DATAFRAME_COLUMN_STORE_H_

#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>

#include "perfetto/base/compiler.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/core/common/duplicate_types.h"
#include "src/trace_processor/core/common/filter_value_cast.h"
#include "src/trace_processor/core/common/null_types.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/range.h"

namespace perfetto::trace_processor {
class StringPool;
namespace core::dataframe {

struct ColumnSpec;

// View over one 2048-row chunk slice returned by ColumnStore::ReadChunk.
struct ColumnChunkRef {
  // Element array (either direct store memory or caller's `scratch_values`).
  // Null for an Id sequence column.
  const void* data = nullptr;
  // Validity bitmap (either direct store memory or caller's
  // `scratch_validity`). Null when the column is non-null.
  const ChunkBits* validity = nullptr;
  // Index of the first requested row inside `data`/`validity` (or the first
  // row id when `data == nullptr`).
  uint32_t start = 0;
  // True when `data` stores only non-null rows packed sparsely.
  bool sparse = false;
};

// Direct pointers to an active 2048-row write tail lent by a mutable
// ColumnStore for fast inline appends.
struct TailChunk {
  void* data = nullptr;
  ChunkBits* validity = nullptr;
};

// Unified chunk-oriented read/write storage backend for a dataframe Column.
//
// Column delegates all chunk ownership to ColumnStore. During appends on a
// non-finalized Dataframe, the dataframe writes directly into the tail chunks
// lent by BeginTailChunk(); all other reads, mutations of older chunks, and
// serialization go through ColumnStore.
class ColumnStore {
 public:
  ColumnStore() = default;
  virtual ~ColumnStore();
  ColumnStore(const ColumnStore&) = delete;
  ColumnStore& operator=(const ColumnStore&) = delete;

  // Returns true if ReadChunk may write into caller-supplied scratch buffers.
  // Zero-copy chunk stores return false so scans avoid taking buffers for
  // non-sparse chunks.
  virtual bool UsesScratch() const;

  // Reads `count` rows starting at `offset` within `chunk`
  // (`offset + count <= kChunkSize`). When UsesScratch() is true, `scratch_*`
  // point to caller-owned 2048-row buffers that the store may populate and
  // reference in the returned ColumnChunkRef.
  virtual ColumnChunkRef ReadChunk(uint32_t chunk,
                                   uint32_t offset,
                                   uint32_t count,
                                   void* scratch_values,
                                   ChunkBits* scratch_validity) const = 0;

  // Register-returning single-cell reads (32-bit for Id/Uint32/Int32/String,
  // 64-bit for Int64/Double). ReadNullable* must also work on NonNull columns.
  virtual uint32_t ReadNonNull32(uint32_t row) const = 0;
  virtual uint64_t ReadNonNull64(uint32_t row) const = 0;
  virtual std::optional<uint32_t> ReadNullable32(uint32_t row) const = 0;
  virtual std::optional<uint64_t> ReadNullable64(uint32_t row) const = 0;

  template <typename T>
  PERFETTO_ALWAYS_INLINE T ReadNonNull(uint32_t row) const {
    T out;
    if constexpr (sizeof(T) == sizeof(uint32_t)) {
      uint32_t raw = ReadNonNull32(row);
      memcpy(&out, &raw, sizeof(T));
    } else {
      static_assert(sizeof(T) == sizeof(uint64_t));
      uint64_t raw = ReadNonNull64(row);
      memcpy(&out, &raw, sizeof(T));
    }
    return out;
  }

  template <typename T>
  PERFETTO_ALWAYS_INLINE std::optional<T> ReadNullable(uint32_t row) const {
    if constexpr (sizeof(T) == sizeof(uint32_t)) {
      std::optional<uint32_t> raw = ReadNullable32(row);
      if (!raw.has_value()) {
        return std::nullopt;
      }
      T out;
      memcpy(&out, &*raw, sizeof(T));
      return out;
    } else {
      static_assert(sizeof(T) == sizeof(uint64_t));
      std::optional<uint64_t> raw = ReadNullable64(row);
      if (!raw.has_value()) {
        return std::nullopt;
      }
      T out;
      memcpy(&out, &*raw, sizeof(T));
      return out;
    }
  }

  // Optionally returns the first value of `chunk` (without reading the chunk's
  // payload) to accelerate binary search on non-null sorted numeric columns.
  virtual bool ChunkFirstValue(uint32_t chunk, void* dst) const;

  // Returns false if the column is known to hold only nulls.
  virtual bool HasAnyNonNull() const;

  // --- Mutable write interface (for non-finalized Dataframes) ---

  // Allocates/prepares a writable 2048-row tail chunk at `chunk` and returns
  // direct pointers for inline appends.
  virtual TailChunk BeginTailChunk(uint32_t chunk);

  // Commits `len` written rows in tail `chunk` (called at chunk boundaries and
  // on Finalize).
  virtual void CommitTailChunk(uint32_t chunk, uint32_t len);

  // Updates a single cell at `row` in a committed chunk. Pass `value ==
  // nullptr` to set a nullable cell to NULL.
  virtual void SetCell(uint32_t row, const void* value);

  // Resets all stored chunks.
  virtual void Clear();

  // Finalizes the store for `row_count` total rows. Returns an estimated
  // distinct count when `estimate_distinct` is true (0 if unknown).
  virtual uint32_t Finalize(uint32_t row_count,
                            bool estimate_distinct,
                            DuplicateState duplicate_state);

  // --- Cross-chunk search and gather operations (implemented via the cell
  //     and ChunkFirstValue primitives above) ---

  // Narrows `range` on a non-null sorted store for `op` against `value`.
  Range SearchSorted(StorageType type,
                     RangeOp op,
                     const filter::CastFilterValueResult::Value& value,
                     Range range,
                     const StringPool* pool) const;

  // Narrows `range` on a non-null Uint32 SetIdSorted store for `= val`.
  void SetIdSortedEqualRange(uint32_t val, Range* range) const;

  // Narrows index `entries` (sorted by this store) to those equal to `value`.
  base::Span<const uint32_t> SearchIndexEqual(
      StorageType type,
      const filter::CastFilterValueResult::Value& value,
      base::Span<const uint32_t> entries,
      const StringPool* pool) const;

  // Filters index `entries` to those matching `list`, writing matching rows to
  // `out` in increasing order and returning the end pointer.
  uint32_t* SearchIndexIn(StorageType type,
                          const filter::CastFilterValueListResult& list,
                          base::Span<const uint32_t> entries,
                          uint32_t row_count,
                          uint32_t* out,
                          const StringPool* pool) const;

  // Gathers arbitrary `rows` (at most kChunkSize) into `dst_values` and, when
  // `dst_validity` is non-null, writes one validity bit per row.
  void Gather(StorageType type,
              base::Span<const uint32_t> rows,
              void* dst_values,
              ChunkBits* dst_validity) const;
};

// Factory invoked once per column at Dataframe construction to create a custom
// ColumnStore (e.g. disk-spilling or streaming storage). Returning nullptr uses
// the default ChunkedColumnStore for that column.
using ColumnStoreFactory =
    std::function<std::unique_ptr<ColumnStore>(const ColumnSpec&)>;

inline uint32_t StorageWidth(StorageType type) {
  return (type.Is<Int64>() || type.Is<Double>()) ? 8u : 4u;
}

// Creates an empty mutable chunk-backed ColumnStore.
std::unique_ptr<ColumnStore> MakeChunkedColumnStore(StorageType type,
                                                    Nullability nullability);

}  // namespace core::dataframe
}  // namespace perfetto::trace_processor

#endif  // SRC_TRACE_PROCESSOR_CORE_DATAFRAME_COLUMN_STORE_H_
