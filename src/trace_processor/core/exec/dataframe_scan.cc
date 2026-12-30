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

// Copies `count` bits starting at `from` from a flat `BitVector` into `dst`.
void CopyWindowBits(const BitVector& src,
                    uint32_t from,
                    uint32_t count,
                    ChunkBits* dst) {
  dst->ClearAllBits();
  for (uint32_t i = 0; i < count; ++i) {
    if (src.is_set(from + i)) {
      dst->set(i);
    }
  }
}

// Copies the values of `col` at `rows` into `chunk`, as bytes, and returns
// which are there: the chunk's validity, or null if they all are. A null row's
// value is zero.
template <uint32_t kWidth>
const ChunkBits* GatherColumn(const dataframe::Column& col,
                              const uint32_t* popcount,
                              base::Span<const uint32_t> rows,
                              ColumnChunk& chunk) {
  uint8_t* values = chunk.Values<uint8_t>();
  const BitVector* validity = col.null_storage.MaybeGetNullBitVector();
  bool sparse = popcount != nullptr;
  bool id = col.storage.type().Is<Id>();
  const auto* data =
      id ? nullptr : static_cast<const uint8_t*>(col.storage.untyped_data());
  if (validity) {
    chunk.validity.ClearAllBits();
  }
  // Locals: the bytes written could otherwise alias them.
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

void LentWindows::Fill(uint32_t from, uint32_t count, RowBatch& out) {
  for (uint32_t i = 0; i < columns; ++i) {
    const dataframe::Column& col = *df_columns[i];
    const BitVector* nulls = col.null_storage.MaybeGetNullBitVector();
    if (!nulls) {
      views[i].set_start(from);
      continue;
    }
    CopyWindowBits(*nulls, from, count, &null_windows[i]);
    StorageType type = col.storage.type();
    bool id = type.Is<Id>();
    const uint32_t* popcount = popcounts[i];
    if (popcount) {
      auto base_slot = static_cast<uint32_t>(
          popcount[from / 64] + nulls->count_set_bits_until_in_word(from));
      StorageType out_type = id ? StorageType{Uint32{}} : type;
      const void* ptr = nullptr;
      if (!id) {
        uint32_t width = ValueWidth(type);
        ptr = static_cast<const uint8_t*>(col.storage.untyped_data()) +
              uint64_t{base_slot} * width;
      }
      views[i] = ColumnView::Sparse(out_type, ptr, &null_windows[i]);
    } else if (id) {
      views[i] = ColumnView::Sequence(&null_windows[i], from);
    } else {
      uint32_t width = ValueWidth(type);
      const uint8_t* ptr =
          static_cast<const uint8_t*>(col.storage.untyped_data()) +
          uint64_t{from} * width;
      views[i] = ColumnView::Reference(type, ptr, &null_windows[i]);
    }
  }
  out.SetColumns({views, views + columns}, {buffers, buffers + columns});
  out.SetRowCount(count);
}

DataframeWindows::DataframeWindows() = default;
DataframeWindows::~DataframeWindows() = default;

void DataframeWindows::Init(
    base::Span<const dataframe::Column* const> columns) {
  PERFETTO_DCHECK(lent_.empty());
  lent_.resize(columns.size());
  buffers_.resize(columns.size());
  df_columns_.resize(columns.size());
  popcount_ptrs_.resize(columns.size());
  null_windows_.resize(columns.size());
  popcounts_.resize(columns.size());
  for (uint32_t i = 0; i < columns.size(); ++i) {
    const dataframe::Column& column = *columns[i];
    df_columns_[i] = &column;
    StorageType type = column.storage.type();
    bool id = type.Is<Id>();
    const uint32_t* popcount =
        PrefixPopcountOf(column.null_storage, &popcounts_[i]);
    popcount_ptrs_[i] = popcount;
    if (id) {
      lent_[i] = ColumnView::Sequence(nullptr, 0);
    } else {
      lent_[i] = ColumnView::Reference(type, column.storage.untyped_data());
    }
  }
}

bool DataframeWindows::LendRows(base::Span<const uint32_t> rows,
                                RowBatch& out) {
  if (rows.empty()) {
    return false;
  }
  uint32_t first = rows.b[0];
  uint32_t last = rows.e[-1];
  if (last < first || last - first >= kMaxBatchRows) {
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
  lent().Fill(first, last - first + 1, out);
  out.mutable_selection().Keep(positions_.span());
  return true;
}

void DataframeWindows::Gather(base::Span<const uint32_t> rows,
                              bool rows_outlive_run,
                              Context& context,
                              RowBatch& out) {
  gathered_.resize(lent_.size());
  gathered_buffers_.resize(lent_.size());
  for (uint32_t i = 0; i < lent_.size(); ++i) {
    const dataframe::Column& col = *df_columns_[i];
    StorageType type = col.storage.type();
    bool id = type.Is<Id>();
    if (rows_outlive_run && id && !col.null_storage.MaybeGetNullBitVector()) {
      // A non-null id's values are the rows themselves, so they are lent.
      gathered_[i] = ColumnView::Reference(StorageType{Uint32{}}, rows.b);
      gathered_buffers_[i] = ColumnBuffer();
      continue;
    }
    StorageType out_type = id ? StorageType{Uint32{}} : type;
    uint32_t width = ValueWidth(out_type);
    // A buffer a batch still holds is left to it and a fresh one taken.
    // Otherwise the last one is refilled, as what it lent is now stale.
    ColumnBuffer& buffer = gathered_buffers_[i];
    if (!buffer.unshared()) {
      buffer = context.TakeBuffer(width);
    }
    ColumnChunk& chunk = buffer.chunk();
    const ChunkBits* kept = width == sizeof(uint32_t)
                                ? GatherColumn<sizeof(uint32_t)>(
                                      col, popcount_ptrs_[i], rows, chunk)
                                : GatherColumn<sizeof(uint64_t)>(
                                      col, popcount_ptrs_[i], rows, chunk);
    gathered_[i] =
        ColumnView::Reference(out_type, chunk.Values<uint8_t>(), kept);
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
    sorted_.push_back({{type, s.column->storage.untyped_data(), pool_},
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
            static_cast<const uint32_t*>(sorted_[i].column.data),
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
    const BitVector* nulls = column.null_storage.MaybeGetNullBitVector();
    // Built here rather than lazily in Find(), which runs far more often.
    const uint32_t* popcount = PrefixPopcountOf(
        column.null_storage, &state->NewForState<Slab<uint32_t>>());
    state->columns.push_back(
        {column.storage.type(), column.null_storage.nullability(),
         column.storage.untyped_data(), nulls, popcount, pool_});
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
