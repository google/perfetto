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

#include "src/trace_processor/core/exec/row_store.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_macros.h"
#include "perfetto/ext/base/status_or.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/duplicate_types.h"
#include "src/trace_processor/core/common/filter_kernels.h"
#include "src/trace_processor/core/common/null_types.h"
#include "src/trace_processor/core/common/sort_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/dataframe/types.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/core/util/slab.h"

namespace perfetto::trace_processor::core::exec {

RowStore::RowStore() = default;
RowStore::~RowStore() = default;

base::Status RowStore::Append(const RowBatch& in, Context& context) {
  if (!has_shape_) {
    SetShape(in, context);
  }
  if (!in.size()) {
    return base::OkStatus();
  }
  if (in.size() > std::numeric_limits<uint32_t>::max() - size_) {
    return base::ErrStatus("too many rows");
  }
  // The planner guarantees every batch of a step has the same columns.
  PERFETTO_DCHECK(shape_.column_count() == in.column_count());
#if PERFETTO_DCHECK_IS_ON()
  for (uint32_t c = 0; c < in.column_count(); ++c) {
    PERFETTO_DCHECK(SameLogicalType(ColumnShape::Of(shape_.column(c)),
                                    ColumnShape::Of(in.column(c))));
  }
#endif
  size_ += in.size();
  if (!drops()) {
    Keep(in, context);
    return base::OkStatus();
  }
  trimmed_.Project(in, held_columns_.span());
  Keep(trimmed_, context);
  // Not to keep the batch's buffers until the next one.
  trimmed_.Reset();
  return base::OkStatus();
}

void RowStore::SetShape(const RowBatch& in, Context& context) {
  shape_.CopyFrom(in);
  has_shape_ = true;
  held_columns_.clear();
  stored_column_.assign(in.column_count(), kNotHeld);
  for (uint32_t c = 0; c < in.column_count(); ++c) {
    const ColumnView& column = in.column(c);
    if (unread_ && c < unread_->size() && unread_->is_set(c) &&
        !column.kind().Is<ColumnView::VariantColumn>()) {
      // Read back as nulls.
      shape_.SetNullColumn(c, column.type(), context);
      continue;
    }
    stored_column_[c] = static_cast<uint32_t>(held_columns_.size());
    held_columns_.push_back(c);
  }
}

void RowStore::Keep(const RowBatch& in, Context& context) {
  if (Shares(in)) {
    // Rows packed before come first.
    Flush();
    Hold(in);
    return;
  }
  packed_ = true;
  RowBatch part;
  for (uint32_t done = 0; done < in.size();) {
    uint32_t take = std::min(in.size() - done, kMaxBatchRows - packing_.size());
    part.CopyFrom(in);
    part.mutable_selection().KeepRange(done, take);
    packing_.Append(part, context);
    done += take;
    if (packing_.size() == kMaxBatchRows) {
      Flush();
    }
  }
}

bool RowStore::Shares(const RowBatch& in) {
  if (uint64_t{in.size()} * 2 >= kMaxBatchRows) {
    return true;
  }
  bool buffers = false;
  for (uint32_t c = 0; c < in.column_count(); ++c) {
    // A sparse column cannot be packed, and borrows its storage.
    if (in.column(c).kind().Is<ColumnView::SparseColumn>()) {
      return true;
    }
    buffers |= static_cast<bool>(in.buffer(c));
  }
  return !buffers;
}

void RowStore::Hold(const RowBatch& in) {
  PERFETTO_CHECK(held_ < kMaxHeld);
  if (!held_) {
    nullable_.clear();
    nullable_.push_back_multiple(false, in.column_count());
    sequence_.clear();
    sequence_.push_back_multiple(false, in.column_count());
    sources_.resize(in.column_count());
  }
  if (held_ == batches_.size()) {
    batches_.push_back(std::make_unique<RowBatch>());
  }
  RowBatch& held = *batches_[held_];
  held.CopyFrom(in);
  for (uint32_t c = 0; c < in.column_count(); ++c) {
    const ColumnView& column = held.column(c);
    if (column.kind().Is<ColumnView::SparseColumn>()) {
      // Read only in place (see Place()): never gathered.
      holds_sparse_ = true;
      sources_[c].push_back({nullptr, nullptr, 0});
      continue;
    }
    sources_[c].push_back(GatherSource::Of(column));
    if (column.validity()) {
      nullable_[c] = true;
    }
    if (column.kind().Is<ColumnView::SequenceColumn>()) {
      sequence_[c] = true;
    }
  }
  if (dense_ == held_rows_ && held_rows_ == (held_ << kPlaceRowBits) &&
      in.selection().prefix()) {
    dense_ += in.size();
  } else {
    const Selection& selection = in.selection();
    for (uint32_t i = 0; i < in.size(); ++i) {
      places_.push_back((held_ << kPlaceRowBits) | selection[i]);
    }
  }
  held_rows_ += in.size();
  ++held_;
  ends_.push_back(held_rows_);
}

void RowStore::Flush() {
  if (!packing_.size()) {
    return;
  }
  RowBatch packed;
  packing_.Take(packed);
  Hold(packed);
}

void RowStore::Clear() {
  for (uint32_t i = 0; i < held_; ++i) {
    batches_[i]->Reset();
  }
  held_ = 0;
  held_rows_ = 0;
  ends_.clear();
  dense_ = 0;
  places_.clear();
  for (FlexVector<GatherSource>& sources : sources_) {
    sources.clear();
  }
  nullable_.clear();
  sequence_.clear();
  packing_.Clear();
  packed_ = false;
  holds_sparse_ = false;
  for (uint32_t i = 0; i < views_.size(); ++i) {
    views_[i]->Reset();
  }
  shape_.Reset();
  has_shape_ = false;
  held_columns_.clear();
  stored_column_.clear();
  size_ = 0;
}

void RowStore::EndRun(uint64_t kept) {
  Clear();
  Empty(&ends_, kept);
  Empty(&places_, kept);
  Empty(&nullable_, kept);
  Empty(&sequence_, kept);
  for (FlexVector<GatherSource>& sources : sources_) {
    Empty(&sources, kept);
  }
  // The batches kept for reuse take a few KB each.
  uint64_t keep = kept / sizeof(RowBatch);
  if (batches_.size() > keep) {
    batches_.resize(static_cast<size_t>(keep));
  }
  if (views_.size() > keep) {
    views_.resize(static_cast<size_t>(keep));
  }
}

uint32_t RowStore::View(RowBatch* out, uint32_t offset, uint32_t count) {
  out->Reset();
  if (!count) {
    return 0;
  }
  PERFETTO_DCHECK(offset < size_);
  Flush();
  uint32_t batch = Find(offset);
  uint32_t start = batch ? ends_[batch - 1] : 0;
  count = std::min(count, ends_[batch] - offset);
  ViewHeld(*batches_[batch], out);
  out->mutable_selection().KeepRange(offset - start, count);
  return count;
}

void RowStore::ViewHeld(const RowBatch& held, RowBatch* out) const {
  if (!drops()) {
    out->CopyFrom(held);
    return;
  }
  out->Project(held, {});
  for (uint32_t c = 0; c < shape_.column_count(); ++c) {
    uint32_t stored = stored_column_[c];
    if (stored == kNotHeld) {
      out->AddColumn(shape_.column(c), shape_.buffer(c));
    } else {
      out->AddColumn(held.column(stored), held.buffer(stored));
    }
  }
}

bool RowStore::Place(base::Span<const uint32_t> rows, RowsInPlace* out) {
  if (packed_ || packing_.size()) {
    return false;
  }
  out->batches.clear();
  for (uint32_t b = 0; b < held_; ++b) {
    if (!drops()) {
      out->batches.push_back(batches_[b].get());
      continue;
    }
    if (views_.size() == b) {
      views_.push_back(std::make_unique<RowBatch>());
    }
    ViewHeld(*batches_[b], views_[b].get());
    out->batches.push_back(views_[b].get());
  }
  auto count = static_cast<uint32_t>(rows.size());
  out->batch.resize(count);
  out->row.resize(count);
  for (uint32_t r = 0; r < count; ++r) {
    PERFETTO_DCHECK(rows[r] < size_);
    uint32_t batch = Find(rows[r]);
    out->batch[r] = batch;
    out->row[r] = RowInBatch(rows[r]);
  }
  return true;
}

uint32_t RowStore::Gather(RowBatch* out,
                          base::Span<const uint32_t> rows,
                          const Selection* kept,
                          Context& context) {
  PERFETTO_DCHECK(!holds_sparse_);
  out->Reset();
  auto count =
      static_cast<uint32_t>(std::min<size_t>(rows.size(), kMaxBatchRows));
  if (!count) {
    return 0;
  }
  Flush();
  if (!kept && ViewIfRun(out, rows.data(), count)) {
    return count;
  }
  // The positions in `rows` of the rows to gather (null means 0..kept_count-1).
  uint32_t kept_count = kept ? kept->size() : count;
  const uint16_t* kept_rows =
      (kept && !kept->prefix()) ? kept->indices() : nullptr;
  // Look up each row's place once, rather than once per column. While every
  // row so far is in the dense run, a row is its own place and there's
  // nothing to look up.
  std::array<uint32_t, kMaxBatchRows> found;
  const uint32_t* places = rows.data();
  if (!places_.empty()) {
    Selection::Local sel{kept_rows};
    for (uint32_t i = 0; i < kept_count; ++i) {
      uint32_t r = sel[i];
      found[r] = PlaceOf(rows[r]);
    }
    places = found.data();
  }
  for (uint32_t c = 0; c < shape_.column_count(); ++c) {
    const ColumnView& like = shape_.column(c);
    uint32_t stored = stored_column_[c];
    if (stored == kNotHeld) {
      out->AddColumn(like, shape_.buffer(c));
      continue;
    }
    ColumnBuffer buffer = context.TakeBuffer(ValueWidth(like));
    ColumnChunk& chunk = buffer.chunk();
    chunk.Gather(like, sources_[stored].data(), places, kept_rows, kept_count,
                 count, nullable_[stored], sequence_[stored]);
    out->AddColumn(chunk.View(like, nullable_[stored]), std::move(buffer));
  }
  out->SetRowCount(count);
  return count;
}

bool RowStore::ViewIfRun(RowBatch* out, const uint32_t* rows, uint32_t count) {
  uint32_t first = rows[0];
  PERFETTO_DCHECK(first < size_);
  uint32_t batch = Find(first);
  if (!batches_[batch]->selection().prefix() || first + count > ends_[batch]) {
    return false;
  }
  for (uint32_t r = 1; r < count; ++r) {
    if (rows[r] != first + r) {
      return false;
    }
  }
  ViewRun(out, batch, first, count);
  return true;
}

uint32_t RowStore::GatherInPlace(RowBatch* out,
                                 base::Span<const uint32_t> rows,
                                 Context& context) {
  auto count =
      static_cast<uint32_t>(std::min<size_t>(rows.size(), kMaxBatchRows));
  if (!count) {
    return Gather(out, rows, context);
  }
  Flush();
  uint32_t batch = Find(rows[0]);
  bool run = true;
  for (uint32_t r = 1; r < count; ++r) {
    if (Find(rows[r]) != batch) {
      return Gather(out, rows, context);
    }
    run &= rows[r] == rows[0] + r;
  }
  const RowBatch& held = *batches_[batch];
  out->Reset();
  if (run && held.selection().prefix()) {
    // Viewed as a run, which readers take in one go.
    return ViewRun(out, batch, rows[0], count);
  }
  ViewHeld(held, out);
  std::array<uint32_t, kMaxBatchRows> batch_rows;
  for (uint32_t r = 0; r < count; ++r) {
    batch_rows[r] = RowInBatch(rows[r]);
  }
  out->mutable_selection().Reorder(
      base::Span<const uint32_t>(batch_rows.data(), batch_rows.data() + count));
  return count;
}

uint32_t RowStore::ViewRun(RowBatch* out,
                           uint32_t batch,
                           uint32_t first,
                           uint32_t count) const {
  const RowBatch& held = *batches_[batch];
  uint32_t start = batch ? ends_[batch - 1] : 0;
  for (uint32_t c = 0; c < shape_.column_count(); ++c) {
    uint32_t stored = stored_column_[c];
    if (stored == kNotHeld) {
      out->AddColumn(shape_.column(c), shape_.buffer(c));
      continue;
    }
    ColumnView view = held.column(stored);
    view.set_start(view.start() + (first - start));
    out->AddColumn(view, held.buffer(stored));
  }
  out->SetRowCount(count);
  return count;
}

namespace {

template <typename T>
using DfChunks = dataframe::internal::ChunkedStorage<T>;
using DfBits = dataframe::internal::ChunkedBits;

template <typename T>
std::pair<SortState, DuplicateState> AnalyzeChunked(const DfChunks<T>& values,
                                                    const StringPool* pool) {
  uint32_t n = values.size();
  if (n == 0) {
    return {SortState{Sorted{}}, DuplicateState{NoDuplicates{}}};
  }
  bool sorted = true;
  bool no_dups = true;
  bool id_sorted = std::is_same_v<T, uint32_t>;
  bool setid_sorted = std::is_same_v<T, uint32_t>;
  T prev{};
  bool has_prev = false;
  uint32_t row = 0;
  for (uint32_t c = 0; c < values.chunk_count(); ++c) {
    const T* data = values.chunk_data(c);
    uint32_t len = values.chunk_size(c);
    for (uint32_t i = 0; i < len; ++i, ++row) {
      T v = data[i];
      if constexpr (std::is_same_v<T, double>) {
        if (std::isnan(v)) {
          return {SortState{Unsorted{}}, DuplicateState{HasDuplicates{}}};
        }
      } else if constexpr (std::is_same_v<T, StringPool::Id>) {
        if (v.is_null()) {
          return {SortState{Unsorted{}}, DuplicateState{HasDuplicates{}}};
        }
      }
      if constexpr (std::is_same_v<T, uint32_t>) {
        id_sorted &= (v == row);
        setid_sorted &= (v == row || (has_prev && v == prev));
      }
      if (has_prev) {
        if constexpr (std::is_same_v<T, StringPool::Id>) {
          auto a = pool->Get(prev);
          auto b = pool->Get(v);
          if (b < a) {
            sorted = false;
          } else if (b == a) {
            no_dups = false;
          }
        } else {
          if (v < prev) {
            sorted = false;
          } else if (!(prev < v)) {
            no_dups = false;
          }
        }
      }
      prev = v;
      has_prev = true;
      if (!sorted && !no_dups) {
        return {SortState{Unsorted{}}, DuplicateState{HasDuplicates{}}};
      }
    }
  }
  DuplicateState dup = sorted && no_dups ? DuplicateState{NoDuplicates{}}
                                         : DuplicateState{HasDuplicates{}};
  if (id_sorted) {
    return {SortState{IdSorted{}}, dup};
  }
  if (setid_sorted) {
    return {SortState{SetIdSorted{}}, dup};
  }
  return {sorted ? SortState{Sorted{}} : SortState{Unsorted{}}, dup};
}

template <typename T>
PERFETTO_NO_INLINE std::shared_ptr<dataframe::Column> FinalizeTypedColumn(
    DfChunks<T> values,
    DfBits nulls,
    bool has_nulls,
    const StringPool* pool,
    bool analyze) {
  if (has_nulls) {
    return std::make_shared<dataframe::Column>(dataframe::Column{
        dataframe::Storage{std::move(values)},
        dataframe::NullStorage{
            dataframe::NullStorage::Nullable{std::move(nulls)}},
        SortState{Unsorted{}}, DuplicateState{HasDuplicates{}}});
  }
  std::pair<SortState, DuplicateState> props =
      analyze ? AnalyzeChunked(values, pool)
              : std::pair<SortState, DuplicateState>{
                    SortState{Unsorted{}}, DuplicateState{HasDuplicates{}}};
  if constexpr (std::is_same_v<T, uint32_t>) {
    if (props.first.Is<IdSorted>()) {
      return std::make_shared<dataframe::Column>(dataframe::Column{
          dataframe::Storage{dataframe::Storage::Id{values.size()}},
          dataframe::NullStorage{dataframe::NullStorage::NonNull{}},
          props.first, props.second});
    }
  }
  return std::make_shared<dataframe::Column>(dataframe::Column{
      dataframe::Storage{std::move(values)},
      dataframe::NullStorage{dataframe::NullStorage::NonNull{}}, props.first,
      props.second});
}

template <typename T>
PERFETTO_NO_INLINE std::shared_ptr<dataframe::Column> BuildTypedColumn(
    std::vector<std::unique_ptr<RowBatch>>& batches,
    uint32_t held,
    uint32_t stored,
    bool maybe_nullable,
    const StringPool* pool,
    bool analyze) {
  DfChunks<T> values;
  DfBits nulls;
  bool has_nulls = false;
  for (uint32_t b = 0; b < held; ++b) {
    RowBatch& batch = *batches[b];
    const ColumnView& view = batch.column(stored);
    uint32_t count = batch.size();
    bool aligned = (values.size() & kChunkMask) == 0;
    if (aligned && (count == kChunkSize || b + 1 == held) &&
        batch.selection().prefix() && view.start() == 0 &&
        view.kind().Is<ColumnView::FlatColumn>() &&
        batch.buffer(stored).unshared() &&
        view.data() == batch.buffer(stored).chunk().storage.data() &&
        (!view.validity() ||
         view.validity() == &batch.buffer(stored).chunk().validity)) {
      ColumnChunk chunk = batch.TakeBuffer(stored).TakeChunk();
      values.AppendChunk(Slab<T>::FromBytes(std::move(chunk.storage)), count);
      if (maybe_nullable) {
        if (view.validity()) {
          chunk.validity.set_size_unchecked(count);
          if (chunk.validity.CountSetBits() < count) {
            has_nulls = true;
          }
          nulls.AppendChunk(std::move(chunk.validity));
        } else {
          nulls.AppendChunk(BitVector::CreateWithSize(count, true));
        }
      }
      continue;
    }
    const Selection& sel = batch.selection();
    for (uint32_t i = 0; i < count; ++i) {
      uint32_t r = sel[i];
      if (view.kind().Is<ColumnView::SparseColumn>()) {
        uint32_t slot = filter::IndexToStorageIndex<Nullable>(
            view.Index(r), view.validity(), view.popcount());
        bool valid = slot != std::numeric_limits<uint32_t>::max();
        T val{};
        if (valid) {
          if constexpr (std::is_same_v<T, uint32_t>) {
            val = view.sparse_data()
                      ? static_cast<const uint32_t*>(view.sparse_data())[slot]
                      : slot;
          } else {
            val = static_cast<const T*>(view.sparse_data())[slot];
          }
        }
        values.push_back(val);
        if (maybe_nullable) {
          nulls.push_back(valid);
          has_nulls |= !valid;
        }
        continue;
      }
      bool valid = view.IsValid(r);
      T val{};
      if (valid) {
        if constexpr (std::is_same_v<T, uint32_t>) {
          val = view.kind().Is<ColumnView::SequenceColumn>()
                    ? view.Index(r)
                    : view.At<uint32_t>(r);
        } else {
          val = view.At<T>(r);
        }
      }
      values.push_back(val);
      if (maybe_nullable) {
        nulls.push_back(valid);
        has_nulls |= !valid;
      }
    }
  }
  return FinalizeTypedColumn(std::move(values), std::move(nulls), has_nulls,
                             pool, analyze);
}

PERFETTO_NO_INLINE base::StatusOr<std::shared_ptr<dataframe::Column>>
BuildVariantColumn(base::Span<const std::unique_ptr<RowBatch>> batches,
                   uint32_t stored,
                   uint32_t size,
                   const std::string& name,
                   const StringPool* pool,
                   bool analyze) {
  ValueType detected{Null{}};
  for (const auto& batch_ptr : batches) {
    const RowBatch& batch = *batch_ptr;
    const ColumnView& view = batch.column(stored);
    const Selection& sel = batch.selection();
    for (uint32_t i = 0; i < batch.size(); ++i) {
      Variant v = view.At<Variant>(sel[i]);
      if (v.type.Is<Null>()) {
        continue;
      }
      if (detected.Is<Null>()) {
        detected = v.type;
      } else if (detected != v.type) {
        return base::ErrStatus(
            "Column '%s' contains values of incompatible types", name.c_str());
      }
    }
  }
  if (detected.Is<Null>()) {
    DfChunks<uint32_t> zeros;
    zeros.push_back_multiple(0u, size);
    return FinalizeTypedColumn(std::move(zeros),
                               DfBits::CreateWithSize(size, false),
                               /*has_nulls=*/true, pool, analyze);
  }
  auto populate = [&](auto tag) {
    using T = decltype(tag);
    DfChunks<T> values;
    DfBits nulls;
    bool has_nulls = false;
    for (const auto& batch_ptr : batches) {
      const RowBatch& batch = *batch_ptr;
      const ColumnView& view = batch.column(stored);
      const Selection& sel = batch.selection();
      for (uint32_t i = 0; i < batch.size(); ++i) {
        Variant v = view.At<Variant>(sel[i]);
        if (v.type.Is<Null>()) {
          values.push_back(T{});
          nulls.push_back(false);
          has_nulls = true;
        } else {
          if constexpr (std::is_same_v<T, int64_t>) {
            values.push_back(v.AsInt64());
          } else if constexpr (std::is_same_v<T, double>) {
            values.push_back(v.AsDouble());
          } else {
            values.push_back(v.AsString());
          }
          nulls.push_back(true);
        }
      }
    }
    return FinalizeTypedColumn(std::move(values), std::move(nulls), has_nulls,
                               pool, analyze);
  };
  if (detected.Is<Int64>()) {
    return populate(int64_t{});
  }
  if (detected.Is<Double>()) {
    return populate(double{});
  }
  return populate(StringPool::Id{});
}

bool IsIdentitySequence(base::Span<const std::unique_ptr<RowBatch>> batches,
                        uint32_t stored) {
  uint32_t row = 0;
  for (const auto& batch_ptr : batches) {
    const RowBatch& batch = *batch_ptr;
    const ColumnView& view = batch.column(stored);
    if (!batch.selection().prefix() ||
        !view.kind().Is<ColumnView::SequenceColumn>() || view.validity() ||
        view.start() != row) {
      return false;
    }
    row += batch.size();
  }
  return true;
}

}  // namespace

base::StatusOr<dataframe::Dataframe> RowStore::Finish(
    std::vector<std::string> column_names,
    StringPool* pool,
    bool analyze,
    bool emit_auto_id) {
  Flush();
  // Release any buffer references held by shape_ or views_ so single-owner
  // batches can be adopted without copying.
  std::vector<ColumnView> shape_views;
  if (has_shape_) {
    PERFETTO_CHECK(column_names.size() == shape_.column_count());
    shape_views.reserve(shape_.column_count());
    for (uint32_t c = 0; c < shape_.column_count(); ++c) {
      shape_views.push_back(shape_.column(c));
    }
    shape_.Reset();
  }
  for (auto& view : views_) {
    view->Reset();
  }

  std::vector<std::shared_ptr<dataframe::Column>> columns;
  columns.reserve(column_names.size());

  if (size_ == 0) {
    std::vector<dataframe::ColumnSpec> specs;
    specs.reserve(column_names.size());
    for (uint32_t c = 0; c < column_names.size(); ++c) {
      StorageType type =
          !shape_views.empty() &&
                  !shape_views[c].kind().Is<ColumnView::VariantColumn>()
              ? shape_views[c].type()
              : StorageType{Uint32{}};
      SortState sort = type.Is<Id>() ? SortState{IdSorted{}}
                                     : (analyze ? SortState{Sorted{}}
                                                : SortState{Unsorted{}});
      DuplicateState dup = (type.Is<Id>() || analyze)
                               ? DuplicateState{NoDuplicates{}}
                               : DuplicateState{HasDuplicates{}};
      specs.push_back(dataframe::ColumnSpec{type, NonNull{}, sort, dup});
    }
    columns = dataframe::Dataframe::CreateColumns(specs);
  } else {
    for (uint32_t c = 0; c < column_names.size(); ++c) {
      uint32_t stored = stored_column_[c];
      if (stored == kNotHeld) {
        DfChunks<uint32_t> zeros;
        zeros.push_back_multiple(0u, size_);
        columns.push_back(FinalizeTypedColumn(
            std::move(zeros), DfBits::CreateWithSize(size_, false),
            /*has_nulls=*/true, pool, analyze));
        continue;
      }
      const ColumnView& shape_col = shape_views[c];
      base::Span<const std::unique_ptr<RowBatch>> held_batches(
          batches_.data(), batches_.data() + held_);
      if (shape_col.kind().Is<ColumnView::VariantColumn>()) {
        ASSIGN_OR_RETURN(auto col,
                         BuildVariantColumn(held_batches, stored, size_,
                                            column_names[c], pool, analyze));
        columns.push_back(std::move(col));
        continue;
      }
      bool maybe_nullable = nullable_[stored] || holds_sparse_;
      StorageType type = shape_col.type();
      if (type.Is<Id>() && !maybe_nullable &&
          IsIdentitySequence(held_batches, stored)) {
        columns.push_back(std::make_shared<dataframe::Column>(dataframe::Column{
            dataframe::Storage{dataframe::Storage::Id{size_}},
            dataframe::NullStorage{dataframe::NullStorage::NonNull{}},
            SortState{IdSorted{}}, DuplicateState{NoDuplicates{}}}));
        continue;
      }
      switch (type.index()) {
        case StorageType::GetTypeIndex<Id>():
        case StorageType::GetTypeIndex<Uint32>():
          columns.push_back(BuildTypedColumn<uint32_t>(
              batches_, held_, stored, maybe_nullable, pool, analyze));
          break;
        case StorageType::GetTypeIndex<Int32>():
          columns.push_back(BuildTypedColumn<int32_t>(
              batches_, held_, stored, maybe_nullable, pool, analyze));
          break;
        case StorageType::GetTypeIndex<Int64>():
          columns.push_back(BuildTypedColumn<int64_t>(
              batches_, held_, stored, maybe_nullable, pool, analyze));
          break;
        case StorageType::GetTypeIndex<Double>():
          columns.push_back(BuildTypedColumn<double>(
              batches_, held_, stored, maybe_nullable, pool, analyze));
          break;
        case StorageType::GetTypeIndex<String>():
          columns.push_back(BuildTypedColumn<StringPool::Id>(
              batches_, held_, stored, maybe_nullable, pool, analyze));
          break;
        default:
          PERFETTO_FATAL("Unexpected storage type");
      }
    }
  }

  uint32_t row_count = size_;
  Clear();
  if (emit_auto_id) {
    column_names.emplace_back(dataframe::kAutoIdColumnName);
    columns.emplace_back(std::make_shared<dataframe::Column>(dataframe::Column{
        dataframe::Storage{dataframe::Storage::Id{row_count}},
        dataframe::NullStorage{dataframe::NullStorage::NonNull{}},
        SortState{IdSorted{}}, DuplicateState{NoDuplicates{}}}));
  }
  dataframe::Dataframe df = dataframe::Dataframe::FromColumns(
      std::move(column_names), std::move(columns), row_count, pool);
  if (analyze) {
    df.Finalize();
  } else {
    df.FinalizeWithoutStatistics();
  }
  return df;
}

}  // namespace perfetto::trace_processor::core::exec
