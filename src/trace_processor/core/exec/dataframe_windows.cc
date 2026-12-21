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

#include "src/trace_processor/core/exec/dataframe_windows.h"

#include <cstdint>
#include <cstring>
#include <memory>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/filter_kernels.h"
#include "src/trace_processor/core/common/null_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/dataframe/types.h"
#include "src/trace_processor/core/exec/buffer_pool.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/column_view.h"
#include "src/trace_processor/core/exec/context.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/selection.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/slab.h"

namespace perfetto::trace_processor::core::exec {

namespace {

// Copies the values of `view` at `rows` into `chunk`, as bytes, and returns
// which are there: the chunk's validity, or null if they all are. A null row's
// value is zero.
template <uint32_t kWidth>
const BitVector* GatherColumn(const ColumnView& view,
                              base::Span<const uint32_t> rows,
                              ColumnChunk& chunk) {
  uint8_t* values = chunk.Values<uint8_t>();
  const BitVector* validity = view.validity();
  bool sparse = view.kind() == ColumnView::Kind::kSparse;
  const auto* data = static_cast<const uint8_t*>(
      sparse ? view.sparse_data()
             : (view.kind() == ColumnView::Kind::kSequence ? nullptr
                                                           : view.data()));
  if (validity) {
    chunk.SizeValidity();
    chunk.validity.ClearAllBits();
  }
  // Locals: the bytes written could otherwise alias them.
  const uint32_t* popcount = view.popcount();
  const uint32_t* begin = rows.b;
  auto count = static_cast<uint32_t>(rows.size());
  if (!validity && !sparse && data) {
    for (uint32_t i = 0; i < count; ++i) {
      memcpy(values + uint64_t{i} * kWidth, data + uint64_t{begin[i]} * kWidth,
             kWidth);
    }
    return nullptr;
  }
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t row = begin[i];
    uint8_t* value = values + uint64_t{i} * kWidth;
    if (validity) {
      if (!validity->is_set(row)) {
        memset(value, 0, kWidth);
        continue;
      }
      chunk.validity.set(i);
    }
    uint32_t at = sparse ? filter::IndexToStorageIndex<SparseNull>(
                               row, validity, popcount)
                         : row;
    if (data) {
      memcpy(value, data + uint64_t{at} * kWidth, kWidth);
    } else {
      // No storage: the value is where it would be stored.
      memcpy(value, &at, sizeof(at));
    }
  }
  return validity ? &chunk.validity : nullptr;
}

}  // namespace

const uint32_t* PrefixPopcountOf(const dataframe::NullStorage& nulls,
                                 Slab<uint32_t>* built) {
  const auto& nullability = nulls.nullability();
  if (nullability.Is<SparseNullWithPopcountAlways>()) {
    return nulls.unchecked_get<SparseNull>()
        .prefix_popcount_for_cell_get.data();
  }
  if (!nullability.Is<SparseNull>() &&
      !nullability.Is<SparseNullWithPopcountUntilFinalization>()) {
    return nullptr;
  }
  *built = nulls.GetNullBitVector().PrefixPopcount();
  return built->data();
}

DataframeWindows::DataframeWindows() = default;
DataframeWindows::~DataframeWindows() = default;

void DataframeWindows::Init(
    base::Span<const dataframe::Column* const> columns) {
  PERFETTO_DCHECK(lent_.empty());
  lent_.resize(columns.size());
  buffers_.resize(columns.size());
  popcounts_.resize(columns.size());
  for (uint32_t i = 0; i < columns.size(); ++i) {
    const dataframe::Column& column = *columns[i];
    StorageType type = column.storage.type();
    bool id = type.Is<Id>();
    const BitVector* nulls = column.null_storage.MaybeGetNullBitVector();
    const uint32_t* popcount =
        PrefixPopcountOf(column.null_storage, &popcounts_[i]);
    // An id column stores no values: each is its row, or for a sparse one its
    // slot.
    if (popcount) {
      lent_[i] = ColumnView::Sparse(
          id ? StorageType{Uint32{}} : type,
          id ? nullptr : column.storage.untyped_data(), nulls, popcount);
    } else if (id) {
      lent_[i] = ColumnView::Sequence(nulls, 0);
    } else {
      lent_[i] =
          ColumnView::Reference(type, column.storage.untyped_data(), nulls);
    }
  }
}

void DataframeWindows::Gather(base::Span<const uint32_t> rows,
                              bool rows_outlive_run,
                              Context& context,
                              RowBatch& out) {
  gathered_.resize(lent_.size());
  gathered_buffers_.resize(lent_.size());
  for (uint32_t i = 0; i < lent_.size(); ++i) {
    const ColumnView& view = lent_[i];
    if (rows_outlive_run && view.kind() == ColumnView::Kind::kSequence &&
        !view.validity()) {
      // A non-null id's values are the rows themselves, so they are lent.
      gathered_[i] = ColumnView::Reference(StorageType{Uint32{}}, rows.b);
      gathered_buffers_[i] = ColumnBuffer();
      continue;
    }
    uint32_t width = ValueWidth(view.type());
    // A buffer a batch still holds is left to it: a fresh one is taken.
    gathered_buffers_[i] = context.TakeBuffer(width);
    ColumnChunk& chunk = gathered_buffers_[i].chunk();
    const BitVector* kept =
        width == sizeof(uint32_t)
            ? GatherColumn<sizeof(uint32_t)>(view, rows, chunk)
            : GatherColumn<sizeof(uint64_t)>(view, rows, chunk);
    gathered_[i] =
        ColumnView::Reference(view.type(), chunk.Values<uint8_t>(), kept);
  }
  out.SetColumns(gathered_.span(), gathered_buffers_);
  out.SetRowCount(static_cast<uint32_t>(rows.size()));
}

void RangeReader::Init(base::Span<const dataframe::Column* const> columns,
                       Context& context) {
  auto& windows = context.NewForState<DataframeWindows>();
  windows.Init(columns);
  windows_ = windows.lent();
}

bool RangeReader::ReadBackwards(RowBatch& out) {
  if (next_ == range_.b) {
    return false;
  }
  uint32_t count = std::min(kMaxBatchRows, next_ - range_.b);
  next_ -= count;
  windows_.Fill(next_, count, out);
  out.mutable_selection().Reverse();
  out.SetLast(next_ == range_.b);
  return true;
}

}  // namespace perfetto::trace_processor::core::exec
