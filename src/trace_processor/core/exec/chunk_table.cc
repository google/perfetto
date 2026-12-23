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

#include "src/trace_processor/core/exec/chunk_table.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/filter_kernels.h"
#include "src/trace_processor/core/common/null_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/core/util/slab.h"

namespace perfetto::trace_processor::core::exec {
namespace {

void EnsureValidity(ChunkColumn* col, uint32_t valid_prefix) {
  if (col->has_nulls) {
    return;
  }
  col->validity = BitVector::CreateWithSize(kMaxBatchRows, false);
  if (valid_prefix > 0) {
    col->validity.FillBits(0, valid_prefix, true);
  }
  col->has_nulls = true;
}

template <uint32_t kWidth>
void CopySelectedFlat(const ColumnView& view,
                      const Selection& sel,
                      uint32_t sel_offset,
                      uint32_t count,
                      ChunkColumn* dst,
                      uint32_t dst_offset,
                      uint8_t* any_non_null) {
  const auto* src = static_cast<const uint8_t*>(view.data());
  uint8_t* out = dst->data.data() + uint64_t{dst_offset} * kWidth;
  const BitVector* validity = view.validity();
  uint32_t start = view.start();
  if (sel.prefix()) {
    memcpy(out, src + uint64_t{start + sel_offset} * kWidth,
           uint64_t{count} * kWidth);
    if (!validity) {
      *any_non_null = 1;
      if (dst->has_nulls) {
        dst->validity.FillBits(dst_offset, count, true);
      }
    } else {
      EnsureValidity(dst, dst_offset);
      dst->validity.OrBitsFrom(dst_offset, *validity, start + sel_offset,
                               count);
    }
    return;
  }
  const uint16_t* indices = sel.indices() + sel_offset;
  if (!validity) {
    *any_non_null = 1;
    if (dst->has_nulls) {
      dst->validity.FillBits(dst_offset, count, true);
    }
    for (uint32_t i = 0; i < count; ++i) {
      uint32_t src_idx = start + indices[i];
      memcpy(out + uint64_t{i} * kWidth, src + uint64_t{src_idx} * kWidth,
             kWidth);
    }
    return;
  }
  EnsureValidity(dst, dst_offset);
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t src_idx = start + indices[i];
    memcpy(out + uint64_t{i} * kWidth, src + uint64_t{src_idx} * kWidth,
           kWidth);
    if (validity->is_set(src_idx)) {
      dst->validity.set(dst_offset + i);
      *any_non_null = 1;
    }
  }
}

void CopySelectedSequence(const ColumnView& view,
                          const Selection& sel,
                          uint32_t sel_offset,
                          uint32_t count,
                          ChunkColumn* dst,
                          uint32_t dst_offset,
                          uint8_t* any_non_null) {
  auto* out = reinterpret_cast<uint32_t*>(dst->data.data()) + dst_offset;
  const BitVector* validity = view.validity();
  uint32_t start = view.start();
  if (!validity) {
    *any_non_null = 1;
    if (dst->has_nulls) {
      dst->validity.FillBits(dst_offset, count, true);
    }
  } else {
    EnsureValidity(dst, dst_offset);
  }
  if (sel.prefix()) {
    uint32_t base = start + sel_offset;
    for (uint32_t i = 0; i < count; ++i) {
      out[i] = base + i;
    }
    if (validity) {
      dst->validity.OrBitsFrom(dst_offset, *validity, base, count);
    }
    return;
  }
  const uint16_t* indices = sel.indices() + sel_offset;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t src_idx = start + indices[i];
    out[i] = src_idx;
    if (validity && validity->is_set(src_idx)) {
      dst->validity.set(dst_offset + i);
      *any_non_null = 1;
    }
  }
}

template <uint32_t kWidth>
void CopySelectedSparse(const ColumnView& view,
                        const Selection& sel,
                        uint32_t sel_offset,
                        uint32_t count,
                        ChunkColumn* dst,
                        uint32_t dst_offset,
                        uint8_t* any_non_null) {
  uint8_t* out = dst->data.data() + uint64_t{dst_offset} * kWidth;
  const auto* src = static_cast<const uint8_t*>(view.sparse_data());
  const BitVector* validity = view.validity();
  const uint32_t* popcount = view.popcount();
  uint32_t start = view.start();
  if (validity) {
    EnsureValidity(dst, dst_offset);
  } else {
    *any_non_null = 1;
    if (dst->has_nulls) {
      dst->validity.FillBits(dst_offset, count, true);
    }
  }
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t src_idx = start + sel[sel_offset + i];
    uint8_t* dst_ptr = out + uint64_t{i} * kWidth;
    if (validity) {
      if (!validity->is_set(src_idx)) {
        memset(dst_ptr, 0, kWidth);
        continue;
      }
      dst->validity.set(dst_offset + i);
      *any_non_null = 1;
    }
    uint32_t storage_idx = validity ? filter::IndexToStorageIndex<SparseNull>(
                                          src_idx, validity, popcount)
                                    : src_idx;
    if (src) {
      memcpy(dst_ptr, src + uint64_t{storage_idx} * kWidth, kWidth);
    } else {
      memcpy(dst_ptr, &storage_idx, sizeof(storage_idx));
    }
  }
}

void CopySelectedVariant(const ColumnView& view,
                         const Selection& sel,
                         uint32_t sel_offset,
                         uint32_t count,
                         ChunkColumn* dst,
                         uint32_t dst_offset,
                         uint8_t* any_non_null) {
  const auto* src = static_cast<const Variant*>(view.data());
  auto* out = reinterpret_cast<Variant*>(dst->data.data()) + dst_offset;
  uint32_t start = view.start();
  if (sel.prefix()) {
    memcpy(out, src + start + sel_offset, uint64_t{count} * sizeof(Variant));
  } else {
    const uint16_t* indices = sel.indices() + sel_offset;
    for (uint32_t i = 0; i < count; ++i) {
      out[i] = src[start + indices[i]];
    }
  }
  if (!*any_non_null) {
    for (uint32_t i = 0; i < count; ++i) {
      if (!out[i].type.Is<Null>()) {
        *any_non_null = 1;
        break;
      }
    }
  }
}

void CopyColumnSlice(const ColumnView& view,
                     const Selection& sel,
                     uint32_t sel_offset,
                     uint32_t count,
                     uint32_t width,
                     ChunkColumn* dst,
                     uint32_t dst_offset,
                     uint8_t* any_non_null) {
  switch (view.kind().index()) {
    case ColumnView::Kind::GetTypeIndex<ColumnView::FlatColumn>():
      if (width == sizeof(uint32_t)) {
        CopySelectedFlat<sizeof(uint32_t)>(view, sel, sel_offset, count, dst,
                                           dst_offset, any_non_null);
      } else {
        PERFETTO_DCHECK(width == sizeof(int64_t));
        CopySelectedFlat<sizeof(int64_t)>(view, sel, sel_offset, count, dst,
                                          dst_offset, any_non_null);
      }
      return;
    case ColumnView::Kind::GetTypeIndex<ColumnView::SequenceColumn>():
      CopySelectedSequence(view, sel, sel_offset, count, dst, dst_offset,
                           any_non_null);
      return;
    case ColumnView::Kind::GetTypeIndex<ColumnView::SparseColumn>():
      if (width == sizeof(uint32_t)) {
        CopySelectedSparse<sizeof(uint32_t)>(view, sel, sel_offset, count, dst,
                                             dst_offset, any_non_null);
      } else {
        PERFETTO_DCHECK(width == sizeof(int64_t));
        CopySelectedSparse<sizeof(int64_t)>(view, sel, sel_offset, count, dst,
                                            dst_offset, any_non_null);
      }
      return;
    case ColumnView::Kind::GetTypeIndex<ColumnView::VariantColumn>():
      CopySelectedVariant(view, sel, sel_offset, count, dst, dst_offset,
                          any_non_null);
      return;
    default:
      PERFETTO_FATAL("Unexpected ColumnView kind");
  }
}

}  // namespace

ChunkTable::ChunkTable(std::vector<ChunkTableColumnSpec> columns,
                       std::vector<Chunk> chunks,
                       uint32_t row_count,
                       const StringPool* pool)
    : columns_(std::move(columns)),
      chunks_(std::move(chunks)),
      row_count_(row_count),
      pool_(pool) {}

ColumnView ChunkTable::ViewColumn(uint32_t chunk_idx, uint32_t col_idx) const {
  const ChunkTableColumnSpec& spec = columns_[col_idx];
  const ChunkColumn& col = chunks_[chunk_idx].columns[col_idx];
  if (spec.kind.Is<ColumnView::VariantColumn>()) {
    return ColumnView::Variants(
        reinterpret_cast<const Variant*>(col.data.data()), 0);
  }
  return ColumnView::Reference(spec.type, col.data.data(),
                               col.has_nulls ? &col.validity : nullptr, 0);
}

ChunkTableBuilder::ChunkTableBuilder(std::vector<std::string> column_names,
                                     const StringPool* pool)
    : any_non_null_(column_names.size(), 0),
      widths_(column_names.size(), 0),
      pool_(pool) {
  specs_.reserve(column_names.size());
  for (std::string& name : column_names) {
    ChunkTableColumnSpec spec;
    spec.name = std::move(name);
    spec.is_null_only = true;
    specs_.push_back(std::move(spec));
  }
}

void ChunkTableBuilder::InitSchema(base::Span<const ColumnView> views) {
  PERFETTO_CHECK(views.size() == specs_.size());
  for (uint32_t c = 0; c < specs_.size(); ++c) {
    const ColumnView& view = views.b[c];
    if (view.kind().Is<ColumnView::VariantColumn>()) {
      specs_[c].kind = ColumnView::VariantColumn{};
      specs_[c].type = StorageType{Int64{}};
      widths_[c] = sizeof(Variant);
    } else if (view.kind().Is<ColumnView::SequenceColumn>()) {
      specs_[c].kind = ColumnView::FlatColumn{};
      specs_[c].type = StorageType{Uint32{}};
      widths_[c] = sizeof(uint32_t);
    } else {
      specs_[c].kind = ColumnView::FlatColumn{};
      specs_[c].type = view.type();
      widths_[c] = ValueWidth(view.type());
    }
  }
  schema_initialized_ = true;
  ResetOpenChunk();
}

void ChunkTableBuilder::ResetOpenChunk() {
  open_.row_count = 0;
  open_.columns.clear();
  open_.columns.resize(specs_.size());
  for (uint32_t c = 0; c < specs_.size(); ++c) {
    open_.columns[c].data =
        Slab<uint8_t>::Alloc(uint64_t{kMaxBatchRows} * widths_[c]);
    open_.columns[c].has_nulls = false;
  }
}

void ChunkTableBuilder::FlushOpenChunk() {
  if (open_.row_count == 0) {
    return;
  }
  for (uint32_t c = 0; c < specs_.size(); ++c) {
    if (!any_non_null_[c] && !specs_[c].kind.Is<ColumnView::VariantColumn>()) {
      const ChunkColumn& col = open_.columns[c];
      if (!col.has_nulls || col.validity.AnyBitSet()) {
        any_non_null_[c] = 1;
      }
    }
  }
  chunks_.push_back(std::move(open_));
  open_ = Chunk{};
}

void ChunkTableBuilder::Append(base::Span<const ColumnView> views,
                               const Selection& sel) {
  if (sel.size() == 0) {
    return;
  }
  if (!schema_initialized_) {
    InitSchema(views);
  }
  PERFETTO_DCHECK(views.size() == specs_.size());
  uint32_t total = sel.size();
  row_count_ += total;

  for (uint32_t done = 0; done < total;) {
    if (open_.columns.empty()) {
      ResetOpenChunk();
    }
    uint32_t take = std::min(total - done, kMaxBatchRows - open_.row_count);
    for (uint32_t c = 0; c < specs_.size(); ++c) {
      CopyColumnSlice(views.b[c], sel, done, take, widths_[c],
                      &open_.columns[c], open_.row_count, &any_non_null_[c]);
    }
    open_.row_count += take;
    done += take;
    if (open_.row_count == kMaxBatchRows) {
      FlushOpenChunk();
    }
  }
}

std::shared_ptr<const ChunkTable> ChunkTableBuilder::Build() {
  FlushOpenChunk();
  for (uint32_t c = 0; c < specs_.size(); ++c) {
    specs_[c].is_null_only = row_count_ == 0 || !any_non_null_[c];
  }
  return std::make_shared<ChunkTable>(std::move(specs_), std::move(chunks_),
                                      row_count_, pool_);
}

ChunkTableScan::ChunkTableScan(std::shared_ptr<const ChunkTable> table,
                               std::vector<uint32_t> column_indices)
    : table_(std::move(table)), column_indices_(std::move(column_indices)) {}

OperatorState* ChunkTableScan::MakeState(Context& context) const {
  auto* state = context.NewState<State>();
  state->views.resize(column_indices_.size());
  state->buffers.resize(column_indices_.size());
  return state;
}

void ChunkTableScan::Rewind(OperatorState& state) const {
  state.Cast<State>().next_chunk = 0;
}

bool ChunkTableScan::GetData(RowBatch& out, OperatorState& state) const {
  auto& s = state.Cast<State>();
  uint32_t chunk_idx = s.next_chunk;
  if (chunk_idx >= table_->chunk_count()) {
    return false;
  }
  s.next_chunk = chunk_idx + 1;
  uint32_t count = static_cast<uint32_t>(column_indices_.size());
  for (uint32_t i = 0; i < count; ++i) {
    s.views[i] = table_->ViewColumn(chunk_idx, column_indices_[i]);
  }
  out.SetColumns({s.views.data(), s.views.data() + count},
                 {s.buffers.data(), s.buffers.data() + count});
  out.SetRowCount(table_->chunk(chunk_idx).row_count);
  out.SetLast(chunk_idx + 1 == table_->chunk_count());
  return true;
}

}  // namespace perfetto::trace_processor::core::exec
