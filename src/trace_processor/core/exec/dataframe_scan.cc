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
#include <memory>
#include <optional>
#include <utility>
#include <variant>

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
#include "src/trace_processor/core/util/slab.h"

namespace perfetto::trace_processor::core::exec {

namespace {

struct ChunkPopcounts {
  FlexVector<const uint32_t*> ptrs;
  std::vector<Slab<uint32_t>> built;
};

const uint32_t* const* ChunkPopcountsOf(const dataframe::NullStorage& nulls,
                                        ChunkPopcounts* out) {
  if (!nulls.HasSparseChunks()) {
    return nullptr;
  }
  const auto& bv = nulls.GetNullBitVector();
  uint32_t n = bv.chunk_count();
  out->ptrs.resize(n);
  out->built.resize(n);
  for (uint32_t c = 0; c < n; ++c) {
    if (bv.is_chunk_sparse(c)) {
      out->built[c] = bv.chunk(c).PrefixPopcount();
      out->ptrs[c] = out->built[c].data();
    } else {
      out->ptrs[c] = nullptr;
    }
  }
  return out->ptrs.data();
}

}  // namespace

DataframeWindows::DataframeWindows() = default;
DataframeWindows::~DataframeWindows() = default;

void DataframeWindows::Init(
    base::Span<const dataframe::Column* const> columns) {
  PERFETTO_DCHECK(columns_.empty());
  columns_.resize(columns.size());
  lent_.resize(columns.size());
  buffers_.resize(columns.size());
  for (uint32_t i = 0; i < columns.size(); ++i) {
    const dataframe::Column& column = *columns[i];
    ColumnInfo& info = columns_[i];
    info = ColumnInfo{};
    info.type = column.storage.type();
    info.chunks = column.storage.raw_chunks();
    const auto* null_bv = column.null_storage.MaybeGetNullBitVector();
    info.nulls = null_bv ? null_bv->raw_chunks() : nullptr;
    info.chunk_sparse = null_bv ? null_bv->raw_chunk_sparse() : nullptr;
    info.chunk_count =
        null_bv ? null_bv->chunk_count() : column.storage.chunk_count();
    info.has_sparse = null_bv && null_bv->has_sparse();
    if (info.has_sparse) {
      info.scratch_popcount_index =
          static_cast<uint32_t>(built_popcounts_.size());
      built_popcounts_.push_back(Slab<uint32_t>::Alloc(
          uint64_t{null_bv->chunk_count()} * kChunkWords));
      lent_[i] = ColumnView::Sparse(
          info.type.Is<Id>() ? StorageType{Uint32{}} : info.type, nullptr,
          nullptr, nullptr);
    } else if (info.type.Is<Id>()) {
      lent_[i] = ColumnView::Sequence(
          info.nulls ? reinterpret_cast<const BitVector*>(1) : nullptr, 0);
    } else {
      lent_[i] = ColumnView::Reference(
          info.type, nullptr,
          info.nulls ? reinterpret_cast<const BitVector*>(1) : nullptr, 0);
    }
  }
}

void DataframeWindows::FillChunk(uint32_t chunk,
                                 uint32_t offset,
                                 uint32_t count,
                                 RowBatch& out) {
  for (uint32_t i = 0; i < columns_.size(); ++i) {
    const ColumnInfo& info = columns_[i];
    if (info.has_sparse && info.chunk_sparse[chunk]) {
      const BitVector& bv = info.nulls[chunk];
      uint32_t* buf = built_popcounts_[info.scratch_popcount_index].data() +
                      uint64_t{chunk} * kChunkWords;
      bv.PrefixPopcountInto(buf);
      lent_[i] = ColumnView::Sparse(
          info.type.Is<Id>() ? StorageType{Uint32{}} : info.type,
          info.chunks ? info.chunks[chunk] : nullptr, &bv, buf);
      lent_[i].set_start(offset);
    } else if (info.type.Is<Id>()) {
      const BitVector* bv = info.nulls ? &info.nulls[chunk] : nullptr;
      if (info.has_sparse) {
        lent_[i] = ColumnView::Sequence(bv, (chunk << kChunkBits) + offset);
      } else {
        lent_[i].set_chunk(nullptr, bv, (chunk << kChunkBits) + offset);
      }
    } else {
      const BitVector* bv = info.nulls ? &info.nulls[chunk] : nullptr;
      if (info.has_sparse) {
        lent_[i] =
            ColumnView::Reference(info.type, info.chunks[chunk], bv, offset);
      } else {
        lent_[i].set_chunk(info.chunks[chunk], bv, offset);
      }
    }
  }
  out.SetColumns(lent_.span(), buffers_);
  out.SetRowCount(count);
}

bool DataframeWindows::LendRows(base::Span<const uint32_t> rows,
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
  positions_.resize(count);
  uint32_t prev = first;
  positions_[0] = 0;
  for (uint32_t i = 1; i < count; ++i) {
    uint32_t row = rows.b[i];
    if (row <= prev) {
      return false;
    }
    positions_[i] = row - first;
    prev = row;
  }
  FillChunk(chunk, first & kChunkMask, last - first + 1, out);
  out.mutable_selection().Keep(positions_.span());
  return true;
}

void DataframeWindows::Gather(base::Span<const uint32_t> rows,
                              bool rows_outlive_run,
                              Context& context,
                              RowBatch& out) {
  if (PERFETTO_UNLIKELY(gather_sources_.empty())) {
    gather_sources_.resize(columns_.size());
    for (uint32_t i = 0; i < columns_.size(); ++i) {
      const ColumnInfo& info = columns_[i];
      gather_sources_[i].resize(info.chunk_count);
      for (uint32_t c = 0; c < info.chunk_count; ++c) {
        bool c_sparse = info.has_sparse && info.chunk_sparse[c] != 0;
        gather_sources_[i][c] = {
            info.chunks ? info.chunks[c] : nullptr,
            info.nulls ? &info.nulls[c] : nullptr,
            (!info.chunks && !c_sparse) ? (c << kChunkBits) : 0u, c_sparse};
      }
    }
  }
  auto count = static_cast<uint32_t>(rows.size());
  gathered_.resize(columns_.size());
  gathered_buffers_.resize(columns_.size());
  for (uint32_t i = 0; i < columns_.size(); ++i) {
    const ColumnInfo& info = columns_[i];
    if (rows_outlive_run && info.type.Is<Id>() && !info.nulls) {
      // A non-null id's values are the rows themselves, so they are lent.
      gathered_[i] = ColumnView::Reference(StorageType{Uint32{}}, rows.b);
      gathered_buffers_[i] = ColumnBuffer();
      continue;
    }
    const ColumnView& like = lent_[i];
    // A buffer a batch still holds is left to it and a fresh one taken.
    // Otherwise the last one is refilled, as what it lent is now stale.
    ColumnBuffer& buffer = gathered_buffers_[i];
    if (!buffer.unshared()) {
      buffer = context.TakeBuffer(ValueWidth(like));
    }
    ColumnChunk& chunk = buffer.chunk();
    bool nullable = info.nulls != nullptr;
    chunk.Gather(like, gather_sources_[i].data(), rows.b, /*kept=*/nullptr,
                 count, count, nullable, /*sequence=*/!info.chunks,
                 info.has_sparse);
    gathered_[i] = chunk.View(like, nullable);
  }
  out.SetColumns(gathered_.span(), gathered_buffers_);
  out.SetRowCount(count);
}

void RangeReader::Init(base::Span<const dataframe::Column* const> columns,
                       Context& context) {
  windows_ = &context.NewForState<DataframeWindows>();
  windows_->Init(columns);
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
  windows_->FillChunk(chunk, from & kChunkMask, count, out);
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
PERFETTO_NO_INLINE Range SearchSortedString(const filter::SortedColumn& column,
                                            RangeOp op,
                                            const char* str,
                                            Range range) {
  return filter::SearchSorted(column, op,
                              filter::CastFilterValueResult::Value(str), range);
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
    sorted_.push_back({{type, s.column->storage.raw_chunks(), pool_},
                       *op,
                       type.Is<String>() && op->Is<Eq>()});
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
          range = SearchSortedString(sorted.column, sorted.op,
                                     pool_->Get(cast.string_id).c_str(), range);
        } else if (sorted.column.type.Is<String>()) {
          // `value` points into `text`, and goes stale if the value is moved.
          range = SearchSortedString(sorted.column, sorted.op,
                                     cast.text().c_str(), range);
        } else {
          range =
              filter::SearchSorted(sorted.column, sorted.op, cast.value, range);
        }
        break;
      }
      case Search::Kind::GetTypeIndex<Search::SetIdEq>():
        filter::SetIdSortedEqualRange(
            reinterpret_cast<const uint32_t* const*>(sorted_[i].column.chunks),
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
  for (uint32_t i = 0; i < equalities_.size(); ++i) {
    const dataframe::Column& column = *equalities_[i].column;
    const auto* null_bv = column.null_storage.MaybeGetNullBitVector();
    const BitVector* nulls = null_bv ? null_bv->raw_chunks() : nullptr;
    // Built here rather than lazily in Find(), which runs far more often.
    const uint32_t* const* popcounts = ChunkPopcountsOf(
        column.null_storage, &state->NewForState<ChunkPopcounts>());
    state->columns.push_back(
        {column.storage.type(), column.null_storage.nullability(),
         column.storage.raw_chunks(), nulls, popcounts, pool_});
  }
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
    const filter::IndexColumn& column = s.columns[i];
    if (eq.in) {
      s.in_list.resize(entries.size());
      uint32_t* end = filter::SearchIndexIn(
          column, cast.list(), entries,
          static_cast<uint32_t>(permutation_->size()), s.in_list.data());
      entries = base::Span<const uint32_t>(s.in_list.data(), end);
      *rows_outlive_run = false;
      // The rows are now in increasing order, as those of one key are.
      one_key = true;
    } else if (column.type.Is<String>()) {
      // String = values are cast to an interned id.
      entries =
          filter::SearchIndexEqual(column,
                                   filter::CastFilterValueResult::Value(
                                       pool_->Get(cast.string_id).c_str()),
                                   entries);
    } else {
      entries = filter::SearchIndexEqual(column, cast.value, entries);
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
