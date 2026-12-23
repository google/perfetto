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
#include <cstdint>
#include <limits>
#include <memory>
#include <utility>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/core/common/filter_kernels.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/util/flex_vector.h"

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
    sparse_.clear();
    sparse_.push_back_multiple(false, in.column_count());
    sources_.resize(in.column_count());
  }
  if (held_ == batches_.size()) {
    batches_.push_back(std::make_unique<RowBatch>());
  }
  RowBatch& held = *batches_[held_];
  held.CopyFrom(in);
  for (uint32_t c = 0; c < in.column_count(); ++c) {
    const ColumnView& column = held.column(c);
    sources_[c].push_back(GatherSource::Of(column));
    if (column.kind().Is<ColumnView::SparseColumn>()) {
      holds_sparse_ = true;
      sparse_[c] = true;
      nullable_[c] = true;
      continue;
    }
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
  sparse_.clear();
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
  Empty(&sparse_, kept);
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

bool RowStore::SetIdRange(uint32_t column,
                          uint32_t val,
                          uint32_t* out_begin,
                          uint32_t* out_end) {
  Flush();
  if (val >= held_rows_) {
    return false;
  }
  uint32_t stored = stored_column_[column];
  PERFETTO_DCHECK(stored != kNotHeld);
  base::Span<const GatherSource> sources = sources_[stored].span();
  uint32_t batch = (val < dense_ &&
                    (dense_ == held_rows_ || ends_[val >> kPlaceRowBits] > val))
                       ? (val >> kPlaceRowBits)
                       : Find(val);
  uint32_t batch_start = batch ? ends_[batch - 1] : 0;
  uint32_t batch_len = ends_[batch] - batch_start;
  uint32_t off = val - batch_start;
  const RowBatch& held = *batches_[batch];
  if (held.selection().prefix() && sources[batch].data &&
      !sources[batch].validity) {
    const auto* data = static_cast<const uint32_t*>(sources[batch].data) +
                       sources[batch].start;
    if (data[off] != val) {
      return false;
    }
    const uint32_t* it = GallopingPartitionPoint(
        data + off, data + batch_len, [val](uint32_t v) { return v == val; });
    uint32_t end = batch_start + static_cast<uint32_t>(it - data);
    while (it == data + batch_len && ++batch < held_) {
      const RowBatch& next_held = *batches_[batch];
      uint32_t next_start = ends_[batch - 1];
      uint32_t next_len = ends_[batch] - next_start;
      if (!next_held.selection().prefix() || !sources[batch].data ||
          sources[batch].validity) {
        break;
      }
      data = static_cast<const uint32_t*>(sources[batch].data) +
             sources[batch].start;
      if (data[0] != val) {
        break;
      }
      it = GallopingPartitionPoint(data, data + next_len,
                                   [val](uint32_t v) { return v == val; });
      end = next_start + static_cast<uint32_t>(it - data);
    }
    *out_begin = val;
    *out_end = end;
    return true;
  }
  // Non-prefix or nullable fallback (rare).
  uint32_t place = PlaceOf(val);
  const GatherSource& s0 = sources[place >> kPlaceRowBits];
  uint32_t idx0 = s0.start + (place & kPlaceRowMask);
  if (!s0.data || (s0.validity && !s0.validity->is_set(idx0)) ||
      static_cast<const uint32_t*>(s0.data)[idx0] != val) {
    return false;
  }
  uint32_t end = val + 1;
  while (end < held_rows_) {
    uint32_t p = PlaceOf(end);
    const GatherSource& src = sources[p >> kPlaceRowBits];
    uint32_t idx = src.start + (p & kPlaceRowMask);
    if (!src.data || (src.validity && !src.validity->is_set(idx)) ||
        static_cast<const uint32_t*>(src.data)[idx] != val) {
      break;
    }
    ++end;
  }
  *out_begin = val;
  *out_end = end;
  return true;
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
  out->Reset();
  auto count =
      static_cast<uint32_t>(std::min<size_t>(rows.size(), kMaxBatchRows));
  if (!count) {
    return 0;
  }
  Flush();
  if (!holds_sparse_ && (!kept || (kept->prefix() && kept->size() == count)) &&
      ViewIfRun(out, rows.data(), count)) {
    return count;
  }
  // The positions in `rows` of the rows to gather.
  std::array<uint16_t, kMaxBatchRows> prefix_rows;
  uint32_t kept_count = kept ? kept->size() : count;
  const uint16_t* kept_rows;
  if (kept && !kept->prefix()) {
    kept_rows = kept->indices();
  } else {
    PERFETTO_VECTORIZE_LOOP_ONCE
    for (uint32_t i = 0; i < kept_count; ++i) {
      prefix_rows[i] = static_cast<uint16_t>(i);
    }
    kept_rows = prefix_rows.data();
  }
  // Look up each row's place once, rather than once per column. While every
  // row so far is in the dense run, a row is its own place and there's
  // nothing to look up.
  std::array<uint32_t, kMaxBatchRows> found;
  const uint32_t* places = rows.data();
  if (!places_.empty()) {
    for (uint32_t i = 0; i < kept_count; ++i) {
      found[kept_rows[i]] = PlaceOf(rows[kept_rows[i]]);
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
                 count, nullable_[stored], sequence_[stored], sparse_[stored]);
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

}  // namespace perfetto::trace_processor::core::exec
