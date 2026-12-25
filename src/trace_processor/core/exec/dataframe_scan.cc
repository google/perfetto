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

#include "src/trace_processor/core/exec/dataframe_scan.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <utility>

#include "perfetto/base/bits.h"
#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/variant.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/filter_kernels.h"
#include "src/trace_processor/core/common/filter_value_cast.h"
#include "src/trace_processor/core/common/null_types.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/dataframe/types.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/filter.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/core/util/range.h"

namespace perfetto::trace_processor::core::exec {

namespace {

template <uint32_t kWidth>
void ExpandSparseSlice(const void* data,
                       const ChunkBits& bits,
                       uint32_t offset,
                       uint32_t count,
                       uint8_t* dst) {
  const auto* packed = static_cast<const uint8_t*>(data);
  uint32_t slot = bits.CountSetBitsBefore(offset);
  uint32_t end = offset + count;
  uint32_t first_word = offset >> 6;
  uint32_t last_word = (end - 1) >> 6;
  for (uint32_t w = first_word; w <= last_word; ++w) {
    uint64_t word = bits.data()[w];
    if (w == first_word) {
      word &= ~uint64_t{0} << (offset & 63);
    }
    if (w == last_word && (end & 63) != 0) {
      word &= (uint64_t{1} << (end & 63)) - 1;
    }
    uint32_t base = w << 6;
    while (word != 0) {
      uint32_t bit = base + base::CountTrailZeros64(word);
      if (packed) {
        memcpy(dst + uint64_t{bit} * kWidth, packed + uint64_t{slot} * kWidth,
               kWidth);
      } else {
        memcpy(dst + uint64_t{bit} * kWidth, &slot, sizeof(slot));
      }
      ++slot;
      word &= word - 1;
    }
  }
}

PERFETTO_NO_INLINE void GatherSpilledColumn(const dataframe::Column& col,
                                            base::Span<const uint32_t> rows,
                                            bool nullable,
                                            ColumnChunk* chunk) {
  uint32_t width = col.ElementSize();
  uint8_t* dst = chunk->Values<uint8_t>();
  auto count = static_cast<uint32_t>(rows.size());
  if (nullable) {
    chunk->validity.FillBits(0, count, false);
  }
  uint32_t cached_chunk = std::numeric_limits<uint32_t>::max();
  GatherSource src{};
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t row = rows.b[i];
    uint32_t c = row >> kChunkBits;
    uint32_t off = row & kChunkMask;
    if (c != cached_chunk) {
      cached_chunk = c;
      src = col.ResolveChunk(c);
    }
    if (src.validity) {
      if (!src.validity->is_set(off)) {
        continue;
      }
      chunk->validity.set(i);
    }
    uint32_t slot = src.sparse ? src.validity->CountSetBitsBefore(off) : off;
    memcpy(dst + static_cast<size_t>(i) * width,
           static_cast<const uint8_t*>(src.data) +
               static_cast<size_t>(slot) * width,
           width);
  }
}

}  // namespace

DataframeWindows::DataframeWindows() = default;
DataframeWindows::~DataframeWindows() = default;

void DataframeWindows::Init(
    base::Span<const dataframe::Column* const> columns) {
  PERFETTO_DCHECK(columns_.empty());
  columns_ = columns;
  views_.resize(columns.size());
  buffers_.resize(columns.size());
}

void DataframeWindows::FillChunk(uint32_t chunk,
                                 uint32_t offset,
                                 uint32_t count,
                                 Context& context,
                                 RowBatch& out) {
  for (uint32_t i = 0; i < columns_.size(); ++i) {
    const dataframe::Column& col = *columns_[i];
    const GatherSource& src = col.sources[chunk];
    StorageType type = col.storage.type();
    if (PERFETTO_UNLIKELY(src.spilled || col.IsBudgeted())) {
      StorageType out_type = type.Is<Id>() ? StorageType{Uint32{}} : type;
      uint32_t width = ValueWidth(out_type);
      ColumnBuffer& buffer = buffers_[i];
      if (!buffer.unshared()) {
        buffer = context.TakeBuffer(width);
      }
      // Resolve after TakeBuffer: allocating a new buffer under a shared
      // MemoryBudget may evict this chunk before we copy from it.
      GatherSource resolved = col.ResolveChunk(chunk);
      uint8_t* dst = buffer.chunk().Values<uint8_t>();
      const ChunkBits* validity = nullptr;
      if (resolved.validity) {
        buffer.chunk().validity = *resolved.validity;
        validity = &buffer.chunk().validity;
      }
      if (resolved.sparse) {
        if (width == sizeof(uint32_t)) {
          ExpandSparseSlice<sizeof(uint32_t)>(resolved.data, *resolved.validity,
                                              offset, count, dst);
        } else {
          ExpandSparseSlice<sizeof(uint64_t)>(resolved.data, *resolved.validity,
                                              offset, count, dst);
        }
      } else {
        memcpy(dst + static_cast<size_t>(offset) * width,
               static_cast<const uint8_t*>(resolved.data) +
                   static_cast<size_t>(offset) * width,
               static_cast<size_t>(count) * width);
      }
      views_[i] = ColumnView::Reference(out_type, dst, validity, offset);
      continue;
    }
    if (src.sparse) {
      StorageType out_type = type.Is<Id>() ? StorageType{Uint32{}} : type;
      uint32_t width = ValueWidth(out_type);
      ColumnBuffer& buffer = buffers_[i];
      if (!buffer.unshared()) {
        buffer = context.TakeBuffer(width);
      }
      uint8_t* dst = buffer.chunk().Values<uint8_t>();
      if (width == sizeof(uint32_t)) {
        ExpandSparseSlice<sizeof(uint32_t)>(src.data, *src.validity, offset,
                                            count, dst);
      } else {
        ExpandSparseSlice<sizeof(uint64_t)>(src.data, *src.validity, offset,
                                            count, dst);
      }
      views_[i] = ColumnView::Reference(out_type, dst, src.validity, offset);
    } else {
      if (buffers_[i].unshared()) {
        buffers_[i] = ColumnBuffer();
      }
      if (!src.data) {
        views_[i] = ColumnView::Sequence(src.validity, src.start + offset);
      } else {
        views_[i] = ColumnView::Reference(type, src.data, src.validity, offset);
      }
    }
  }
  out.SetColumns(views_.span(), buffers_);
  out.SetRowCount(count);
}

bool DataframeWindows::LendRows(base::Span<const uint32_t> rows,
                                Context& context,
                                RowBatch& out) {
  if (rows.empty()) {
    return false;
  }
  uint32_t first = rows.b[0];
  uint32_t last = rows.e[-1];
  uint32_t chunk = first >> kChunkBits;
  if (last < first || (last >> kChunkBits) != chunk) {
    return false;
  }
  auto count = static_cast<uint32_t>(rows.size());
  uint32_t positions[kMaxBatchRows];
  uint32_t prev = first;
  positions[0] = 0;
  for (uint32_t i = 1; i < count; ++i) {
    uint32_t row = rows.b[i];
    if (row <= prev) {
      return false;
    }
    positions[i] = row - first;
    prev = row;
  }
  FillChunk(chunk, first & kChunkMask, last - first + 1, context, out);
  out.mutable_selection().Keep({positions, positions + count});
  return true;
}

void DataframeWindows::Gather(base::Span<const uint32_t> rows,
                              bool rows_outlive_run,
                              Context& context,
                              RowBatch& out) {
  auto count = static_cast<uint32_t>(rows.size());
  gathered_buffers_.resize(columns_.size());
  for (uint32_t i = 0; i < columns_.size(); ++i) {
    const dataframe::Column& col = *columns_[i];
    StorageType type = col.storage.type();
    const auto* null_bv = col.null_storage.MaybeGetNullBitVector();
    if (rows_outlive_run && type.Is<Id>() && !null_bv) {
      // A non-null id's values are the rows themselves, so they are lent.
      views_[i] = ColumnView::Reference(StorageType{Uint32{}}, rows.b);
      gathered_buffers_[i] = ColumnBuffer();
      continue;
    }
    StorageType out_type = type.Is<Id>() ? StorageType{Uint32{}} : type;
    ColumnView like = ColumnView::Reference(out_type, nullptr);
    // A buffer a batch still holds is left to it and a fresh one taken.
    // Otherwise the last one is refilled, as what it lent is now stale.
    ColumnBuffer& buffer = gathered_buffers_[i];
    if (!buffer.unshared()) {
      buffer = context.TakeBuffer(ValueWidth(like));
    }
    ColumnChunk& chunk = buffer.chunk();
    bool nullable = null_bv != nullptr;
    if (PERFETTO_UNLIKELY(col.HasSpilledChunks())) {
      GatherSpilledColumn(col, rows, nullable, &chunk);
    } else {
      chunk.Gather(like, col.sources.data(), rows.b, /*kept=*/nullptr, count,
                   count, nullable, /*sequence=*/type.Is<Id>(),
                   /*sparse=*/col.HasSparseChunks());
    }
    views_[i] = chunk.View(like, nullable);
  }
  out.SetColumns(views_.span(), gathered_buffers_);
  out.SetRowCount(count);
}

void RangeReader::Init(base::Span<const dataframe::Column* const> columns,
                       Context& context) {
  windows_ = &context.NewForState<DataframeWindows>();
  windows_->Init(columns);
  context_ = &context;
}

bool RangeReader::ReadBackwards(RowBatch& out) {
  if (next_ == range_.b) {
    return false;
  }
  uint32_t last = next_ - 1;
  uint32_t chunk = last >> kChunkBits;
  uint32_t from = std::max(range_.b, chunk << kChunkBits);
  uint32_t count = next_ - from;
  next_ = from;
  windows_->FillChunk(chunk, from & kChunkMask, count, *context_, out);
  out.mutable_selection().Reverse();
  out.SetLast(next_ == range_.b);
  return true;
}

DataframeScan::DataframeScan(FlexVector<const dataframe::Column*> columns,
                             uint32_t row_count,
                             ReadDirection direction)
    : columns_(std::move(columns)),
      row_count_(row_count),
      direction_(direction) {}

OperatorState* DataframeScan::MakeState(Context& context) const {
  auto state = context.NewState<State>();
  state->reader.Init(columns_, context);
  state->reader.Start({0, row_count_}, direction_);
  return state;
}

void DataframeScan::Rewind(OperatorState& state) const {
  state.Cast<State>().reader.Start({0, row_count_}, direction_);
}

bool DataframeScan::GetData(RowBatch& out, OperatorState& state) const {
  return state.Cast<State>().reader.Read(out);
}

namespace {

// Out of line, so that FindAll builds no filter::CastFilterValueResult::Value
// on the path of every other search.
PERFETTO_NO_INLINE Range SearchSortedString(const dataframe::Column& column,
                                            RangeOp op,
                                            const char* str,
                                            const StringPool* pool,
                                            Range range) {
  return column.SearchSorted(op, filter::CastFilterValueResult::Value(str),
                             pool, range);
}

}  // namespace

SortedSearches::SortedSearches(FlexVector<Search> searches,
                               const StringPool* pool)
    : searches_(std::move(searches)), pool_(pool) {
  for (const Search& s : searches_) {
    std::optional<RangeOp> op = s.op.TryDowncast<RangeOp>();
    PERFETTO_CHECK(op);
    PERFETTO_CHECK(s.column->null_storage.nullability().Is<NonNull>());
    PERFETTO_CHECK(s.kind.Is<Search::BinarySearch>() || s.op.Is<Eq>());
    StorageType type = s.column->storage.type();
    sorted_.push_back({*op, type.Is<String>() && op->Is<Eq>()});
  }
  only_id_eq_ = searches_.size() == 1 &&
                searches_[0].column->storage.type().Is<Id>() &&
                searches_[0].op.Is<Eq>();
}

SortedSearches::~SortedSearches() = default;

Range SortedSearches::Find(const Context& context, Range rows) const {
  return only_id_eq_ ? FindIdEq(context, rows) : FindAll(context, rows);
}

SortedScan::SortedScan(FlexVector<const dataframe::Column*> columns,
                       uint32_t row_count,
                       FlexVector<Search> searches,
                       const StringPool* pool,
                       ReadDirection direction)
    : columns_(std::move(columns)),
      row_count_(row_count),
      searches_(std::move(searches), pool),
      direction_(direction) {}

OperatorState* SortedScan::MakeState(Context& context) const {
  auto state = context.NewState<State>();
  state->reader.Init(columns_, context);
  return state;
}

void SortedScan::Rewind(OperatorState& state) const {
  state.Cast<State>().searched = false;
}

Range SortedSearches::FindAll(const Context& context, Range rows) const {
  const ParamValue* values = context.params().b;
  Range range = rows;
  for (uint32_t i = 0; i < searches_.size() && !range.empty(); ++i) {
    const Search& s = searches_[i];
    PERFETTO_DCHECK(s.param < context.params().size());
    const ParamValue& cast = values[s.param];
    if (cast.validity == filter::CastFilterValueResult::kNoneMatch) {
      range.e = range.b;
      break;
    }
    if (cast.validity == filter::CastFilterValueResult::kAllMatch) {
      continue;
    }
    switch (s.kind.index()) {
      case Search::Kind::GetTypeIndex<Search::BinarySearch>(): {
        const Sorted& sorted = sorted_[i];
        if (sorted.string_eq) {
          // String = values are cast to an interned id.
          range = SearchSortedString(*s.column, sorted.op,
                                     pool_->Get(cast.string_id).c_str(), pool_,
                                     range);
        } else if (s.column->storage.type().Is<String>()) {
          // `value` points into `text`, and goes stale if the value is moved.
          range = SearchSortedString(*s.column, sorted.op, cast.text().c_str(),
                                     pool_, range);
        } else {
          range = s.column->SearchSorted(sorted.op, cast.value, pool_, range);
        }
        break;
      }
      case Search::Kind::GetTypeIndex<Search::SetIdEq>():
        s.column->SetIdSortedEqualRange(
            base::unchecked_get<uint32_t>(cast.value), range);
        break;
      case Search::Kind::GetTypeIndex<Search::SmallValueEq>(): {
        const auto& small =
            s.column->specialized_storage
                .unchecked_get<dataframe::SpecializedStorage::SmallValueEq>();
        filter::SmallValueEqualRange(
            small.bit_vector, small.prefix_popcount.data(),
            base::unchecked_get<uint32_t>(cast.value), range);
        break;
      }
      default:
        PERFETTO_FATAL("Unreachable");
    }
  }
  return range;
}

Range SortedSearches::FindIdEq(const Context& context, Range rows) const {
  Range range = rows;
  const ParamValue& cast = context.params().b[searches_[0].param];
  if (PERFETTO_LIKELY(cast.validity == filter::CastFilterValueResult::kValid)) {
    filter::IdEqualRange(base::unchecked_get<uint32_t>(cast.value), range);
  } else if (cast.validity == filter::CastFilterValueResult::kNoneMatch) {
    range.e = range.b;
  }
  return range;
}

bool SortedScan::GetData(RowBatch& out, OperatorState& state) const {
  State& s = state.Cast<State>();
  if (PERFETTO_UNLIKELY(!s.searched)) {
    s.reader.Start(searches_.Find(s.context(), {0, row_count_}), direction_);
    s.searched = true;
  }
  return s.reader.Read(out);
}

IndexScan::IndexScan(FlexVector<const dataframe::Column*> columns,
                     const dataframe::Index& index,
                     FlexVector<Equality> equalities,
                     FlexVector<SortedSearches::Search> searches,
                     const StringPool* pool)
    : columns_(std::move(columns)),
      permutation_(index.permutation_vector().get()),
      equalities_(std::move(equalities)),
      searches_(std::move(searches), pool),
      pool_(pool),
      whole_key_(equalities_.size() == index.columns().size()) {
  PERFETTO_CHECK(equalities_.size() <= index.columns().size());
  for (uint32_t i = 0; i < equalities_.size(); ++i) {
    PERFETTO_CHECK(!equalities_[i].column->storage.type().Is<Id>());
    PERFETTO_CHECK(!equalities_[i].in || i + 1 == equalities_.size());
  }
}

OperatorState* IndexScan::MakeState(Context& context) const {
  auto state = context.NewState<State>();
  state->reader.Init(columns_, context);
  return state;
}

void IndexScan::Rewind(OperatorState& state) const {
  state.Cast<State>().searched = false;
}

base::Span<const uint32_t> IndexScan::Find(State& s,
                                           bool* rows_outlive_run) const {
  *rows_outlive_run = true;
  base::Span<const uint32_t> entries(
      permutation_->data(), permutation_->data() + permutation_->size());
  const ParamValue* values = s.context().params().b;
  bool one_key = whole_key_;
  for (uint32_t i = 0; i < equalities_.size() && !entries.empty(); ++i) {
    const Equality& eq = equalities_[i];
    PERFETTO_DCHECK(eq.param < s.context().params().size());
    const ParamValue& cast = values[eq.param];
    if (cast.validity == filter::CastFilterValueResult::kNoneMatch) {
      entries.e = entries.b;
      break;
    }
    if (cast.validity == filter::CastFilterValueResult::kAllMatch) {
      one_key = false;
      continue;
    }
    const dataframe::Column& column = *eq.column;
    if (eq.in) {
      s.in_list.resize(entries.size());
      uint32_t* end = column.SearchIndexIn(
          cast.list(), pool_, entries,
          static_cast<uint32_t>(permutation_->size()), s.in_list.data());
      entries = base::Span<const uint32_t>(s.in_list.data(), end);
      *rows_outlive_run = false;
      // The rows are now in increasing order, as those of one key are.
      one_key = true;
    } else if (column.storage.type().Is<String>()) {
      // String = values are cast to an interned id.
      entries = column.SearchIndexEqual(filter::CastFilterValueResult::Value(
                                            pool_->Get(cast.string_id).c_str()),
                                        pool_, entries);
    } else {
      entries = column.SearchIndexEqual(cast.value, pool_, entries);
    }
  }
  if (searches_.empty() || entries.empty()) {
    return base::Span<const uint32_t>(entries.b, entries.e);
  }
  if (one_key) {
    // The entries are rows in order, so only the rows between the first and
    // the last need searching.
    Range range =
        searches_.Find(s.context(), {*entries.b, *(entries.e - 1) + 1});
    const uint32_t* b = std::lower_bound(entries.b, entries.e, range.b);
    const uint32_t* e = std::lower_bound(b, entries.e, range.e);
    return base::Span<const uint32_t>(b, e);
  }
  auto rows = static_cast<uint32_t>(permutation_->size());
  Range range = searches_.Find(s.context(), {0, rows});
  *rows_outlive_run = false;
  s.in_range.resize(entries.size());
  uint32_t* end =
      filter::CopySpanIntersectingRange(entries, range, s.in_range.data());
  return base::Span<const uint32_t>(s.in_range.data(), end);
}

bool IndexScan::GetData(RowBatch& out, OperatorState& state) const {
  State& s = state.Cast<State>();
  if (PERFETTO_UNLIKELY(!s.searched)) {
    bool rows_outlive_run;
    base::Span<const uint32_t> rows = Find(s, &rows_outlive_run);
    s.reader.Start(rows, rows_outlive_run);
    s.searched = true;
  }
  return s.reader.Read(out);
}

}  // namespace perfetto::trace_processor::core::exec
