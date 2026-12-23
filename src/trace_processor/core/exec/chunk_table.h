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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_CHUNK_TABLE_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_CHUNK_TABLE_H_

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "perfetto/ext/base/span.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/slab.h"

namespace perfetto::trace_processor::core::exec {

// One column's data within a single fixed-capacity chunk (<= kMaxBatchRows).
struct ChunkColumn {
  Slab<uint8_t> data;
  BitVector validity;
  bool has_nulls = false;
};

// One chunk of rows across all columns of a ChunkTable.
struct Chunk {
  uint32_t row_count = 0;
  std::vector<ChunkColumn> columns;
};

// Metadata for one column of a ChunkTable.
struct ChunkTableColumnSpec {
  std::string name;
  ColumnView::Kind kind{ColumnView::FlatColumn{}};
  StorageType type{Int64{}};
  bool is_null_only = false;
};

// Batch-native immutable materialized table storing columns in flat POD chunks
// of up to kMaxBatchRows rows.
class ChunkTable {
 public:
  ChunkTable(std::vector<ChunkTableColumnSpec> columns,
             std::vector<Chunk> chunks,
             uint32_t row_count,
             const StringPool* pool);
  ChunkTable(const ChunkTable&) = delete;
  ChunkTable& operator=(const ChunkTable&) = delete;

  uint32_t row_count() const { return row_count_; }
  uint32_t chunk_count() const { return static_cast<uint32_t>(chunks_.size()); }
  uint32_t column_count() const {
    return static_cast<uint32_t>(columns_.size());
  }
  const Chunk& chunk(uint32_t chunk_idx) const { return chunks_[chunk_idx]; }
  base::Span<const ChunkTableColumnSpec> columns() const { return columns_; }
  const StringPool* pool() const { return pool_; }

  // Zero-copy view of one column within one chunk.
  ColumnView ViewColumn(uint32_t chunk_idx, uint32_t col_idx) const;

 private:
  std::vector<ChunkTableColumnSpec> columns_;
  std::vector<Chunk> chunks_;
  uint32_t row_count_ = 0;
  const StringPool* pool_ = nullptr;
};

// Accumulates incoming RowBatch column views into fixed-size ChunkTable chunks.
class ChunkTableBuilder {
 public:
  ChunkTableBuilder(std::vector<std::string> column_names,
                    const StringPool* pool);
  ChunkTableBuilder(const ChunkTableBuilder&) = delete;
  ChunkTableBuilder& operator=(const ChunkTableBuilder&) = delete;

  // Appends the rows selected by `sel` from `views` into fixed-size chunks.
  void Append(base::Span<const ColumnView> views, const Selection& sel);

  // Flushes any partial open chunk and returns the immutable ChunkTable.
  std::shared_ptr<const ChunkTable> Build();

 private:
  void InitSchema(base::Span<const ColumnView> views);
  void ResetOpenChunk();
  void FlushOpenChunk();

  std::vector<ChunkTableColumnSpec> specs_;
  std::vector<Chunk> chunks_;
  Chunk open_;
  std::vector<uint8_t> any_non_null_;
  std::vector<uint32_t> widths_;
  uint32_t row_count_ = 0;
  const StringPool* pool_ = nullptr;
  bool schema_initialized_ = false;
};

// Zero-copy Source scanning selected columns of a ChunkTable one chunk at a
// time.
class ChunkTableScan final : public Source {
 public:
  static constexpr char kType = 0;

  ChunkTableScan(std::shared_ptr<const ChunkTable> table,
                 std::vector<uint32_t> column_indices);
  ChunkTableScan(const ChunkTableScan&) = delete;
  ChunkTableScan& operator=(const ChunkTableScan&) = delete;

  OperatorState* MakeState(Context& context) const override;
  bool GetData(RowBatch& out, OperatorState& state) const override;
  void Rewind(OperatorState& state) const override;
  const void* type() const override { return &kType; }

 private:
  struct State : OperatorState {
    explicit State(Context& ctx) : OperatorState(ctx) {}
    uint32_t& next_chunk = NewValue<uint32_t>(0);
    FlexVector<ColumnView>& views = NewForState<FlexVector<ColumnView>>();
    std::vector<ColumnBuffer>& buffers =
        NewForState<std::vector<ColumnBuffer>>();
  };

  std::shared_ptr<const ChunkTable> table_;
  std::vector<uint32_t> column_indices_;
};

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_CHUNK_TABLE_H_
