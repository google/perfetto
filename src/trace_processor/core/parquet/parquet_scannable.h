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

#ifndef SRC_TRACE_PROCESSOR_CORE_PARQUET_PARQUET_SCANNABLE_H_
#define SRC_TRACE_PROCESSOR_CORE_PARQUET_PARQUET_SCANNABLE_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_or.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/scannable.h"
#include "src/trace_processor/core/parquet/parquet_codec.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/object_arena.h"

namespace perfetto::trace_processor {
class StringPool;
namespace io {
class RandomAccessReader;
}  // namespace io
namespace util {
class Decompressor;
}  // namespace util

namespace core::parquet {

// Optional column specification passed to ParquetScannable::Open to preserve
// virtual Id columns and sort/duplicate metadata from a Perfetto manifest.
struct ParquetColumnSpec {
  std::string name;
  exec::ScannableColumn info;
};

// Table-level Scannable backed by a Parquet 1.0 file (or a byte range inside a
// container such as a TAR archive). Decodes row groups lazily with multi-column
// I/O coalescing, a bounded decoded-column cache, O(1) virtual-Id seeks, and
// zone-map row-group pruning from standard Parquet min/max statistics.
//
// Does not own `reader` or `pool`; both must outlive this ParquetScannable.
class ParquetScannable final : public exec::Scannable {
 public:
  // Opens a Parquet file at [base_offset, base_offset + file_size).
  // If `spec` is empty, the schema is inferred from the Parquet footer.
  static base::StatusOr<std::unique_ptr<ParquetScannable>> Open(
      io::RandomAccessReader* reader,
      uint64_t base_offset,
      uint64_t file_size,
      StringPool* pool,
      base::Span<const ParquetColumnSpec> spec);

  ~ParquetScannable() override;

  uint32_t column_count() const override {
    return static_cast<uint32_t>(columns_.size());
  }
  std::string_view column_name(uint32_t col) const override {
    return columns_[col].name;
  }
  exec::ScannableColumn column_info(uint32_t col) const override {
    return columns_[col].info;
  }
  uint32_t row_count() const override { return meta_.num_rows; }
  StringPool* string_pool() const override { return pool_; }
  bool is_immutable() const override { return true; }
  uint64_t version() const override { return 1; }

  std::optional<exec::SearchPlan> PlanSearch(
      base::Span<const exec::SearchCondition> conditions) const override;

  exec::Source* MakeSource(ObjectArena* arena,
                           const exec::ScanSpec& spec) const override;

 private:
  static constexpr uint32_t kVirtualIdCol = UINT32_MAX;
  static constexpr uint32_t kCacheSlots = 64;

  struct ColumnBinding {
    std::string name;
    exec::ScannableColumn info;
    uint32_t phys_col = kVirtualIdCol;
    bool has_stats = false;
  };

  struct DecodedColumn {
    uint32_t rg = UINT32_MAX;
    uint32_t phys_col = UINT32_MAX;
    uint64_t last_used = 0;
    std::vector<uint8_t> data;
    std::vector<ChunkBits> validity;
  };

  class ParquetSource;

  ParquetScannable(io::RandomAccessReader* reader,
                   uint64_t base_offset,
                   StringPool* pool,
                   ParquetFileMeta meta,
                   std::vector<ColumnBinding> columns,
                   std::vector<uint32_t> rg_starts);

  base::Status EnsureLoaded(uint32_t rg,
                            base::Span<const uint32_t> phys_cols) const;
  const DecodedColumn* FindCached(uint32_t rg, uint32_t phys_col) const;
  base::Status DecodeChunk(uint32_t rg,
                           uint32_t phys_col,
                           const uint8_t* raw,
                           size_t raw_size,
                           DecodedColumn* out) const;

  io::RandomAccessReader* reader_;
  uint64_t base_offset_;
  StringPool* pool_;
  ParquetFileMeta meta_;
  std::vector<ColumnBinding> columns_;
  std::vector<uint32_t> phys_to_logical_;
  std::vector<uint32_t> rg_starts_;

  mutable std::unique_ptr<util::Decompressor> decomp_;
  mutable std::vector<DecodedColumn> cache_;
  mutable uint64_t clock_ = 0;
  mutable std::vector<uint8_t> raw_buf_;
  mutable std::vector<uint8_t> page_buf_;
  mutable std::vector<uint8_t> dict_buf_;
  mutable std::vector<uint32_t> dict_idx_buf_;
  mutable std::vector<StringPool::Id> dict_ids_buf_;
};

}  // namespace core::parquet
}  // namespace perfetto::trace_processor

#endif  // SRC_TRACE_PROCESSOR_CORE_PARQUET_PARQUET_SCANNABLE_H_
