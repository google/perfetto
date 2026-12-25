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

#include "src/trace_processor/core/dataframe/types.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <optional>
#include <utility>
#include <vector>

#include "perfetto/base/bits.h"
#include "perfetto/base/logging.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/string_view.h"
#include "perfetto/ext/base/variant.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/filter_kernels.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/memory/memory_budget.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/range.h"
#include "src/trace_processor/core/util/slab.h"
#include "src/trace_processor/util/sort.h"
#include "src/trace_processor/util/sorted_search.h"

namespace perfetto::trace_processor::core::dataframe {

namespace internal {

template <typename T>
base::AlignedUniquePtr<T[]> AllocChunk(uint32_t len) {
  size_t bytes = static_cast<size_t>(len) * sizeof(T);
  size_t align = core::internal::SlabAlignment(bytes, alignof(T));
  return base::AlignedUniquePtr<T[]>(
      static_cast<T*>(base::AlignedAlloc(align, bytes)));
}

template <typename T>
void ChunkedStorage<T>::StartDenseChunk(uint32_t chunk) {
  if (chunk < chunks_.size() && chunks_[chunk]) {
    return;
  }
  if (chunk >= chunks_.size()) {
    chunks_.resize(chunk + 1);
  }
  chunks_[chunk] = AllocChunk<T>(kChunkSize);
}

template <typename T>
void ChunkedStorage<T>::Fill(uint32_t start_row, T value, uint32_t count) {
  uint32_t row = start_row;
  while (count > 0) {
    uint32_t offset = row & kChunkMask;
    if (offset == 0) {
      StartDenseChunk(row >> kChunkBits);
    }
    uint32_t n = std::min(count, kChunkSize - offset);
    std::fill_n(chunks_[row >> kChunkBits].get() + offset, n, value);
    row += n;
    count -= n;
  }
}

template <typename T>
void ChunkedStorage<T>::CompactChunk(uint32_t chunk,
                                     const ChunkBits& bv,
                                     uint32_t len) {
  T* data = chunks_[chunk].get();
  uint32_t write = 0;
  const uint64_t* words = bv.data();
  uint32_t num_words = (len + 63) >> 6;
  for (uint32_t w = 0; w < num_words; ++w) {
    uint64_t word = words[w];
    uint32_t base = w << 6;
    while (word != 0) {
      data[write++] = data[base + base::CountTrailZeros64(word)];
      word &= word - 1;
    }
  }
  TrimChunk(chunk, write);
}

template <typename T>
void ChunkedStorage<T>::ExpandChunk(uint32_t chunk,
                                    const ChunkBits& bv,
                                    uint32_t len) {
  auto dense = AllocChunk<T>(len);
  T* dst = dense.get();
  const T* src = chunks_[chunk].get();
  uint32_t read = 0;
  for (uint32_t i = 0; i < len; ++i) {
    dst[i] = bv.is_set(i) ? src[read++] : T{};
  }
  chunks_[chunk] = std::move(dense);
}

template <typename T>
void ChunkedStorage<T>::ResizeChunk(uint32_t chunk, uint32_t len) {
  while (chunks_.size() <= chunk) {
    chunks_.emplace_back();
  }
  if (len == 0) {
    chunks_[chunk].reset();
  } else {
    chunks_[chunk] = AllocChunk<T>(len);
  }
}

template <typename T>
T* ChunkedStorage<T>::AllocChunkForReload(uint32_t chunk, uint32_t len) {
  ResizeChunk(chunk, len);
  return chunks_[chunk].get();
}

template <typename T>
void ChunkedStorage<T>::shrink_to_fit(uint32_t tail_len) {
  if (!chunks_.empty() && tail_len < kChunkSize && chunks_.back()) {
    TrimChunk(static_cast<uint32_t>(chunks_.size()) - 1, tail_len);
  }
  chunks_.shrink_to_fit();
}

template <typename T>
void ChunkedStorage<T>::clear() {
  if (!chunks_.empty() && chunks_[0]) {
    chunks_.resize(1);
  } else {
    chunks_.clear();
  }
}

template <typename T>
void ChunkedStorage<T>::TrimChunk(uint32_t c, uint32_t len) {
  if (len == 0) {
    chunks_[c].reset();
  } else {
    auto trimmed = AllocChunk<T>(len);
    memcpy(trimmed.get(), chunks_[c].get(), len * sizeof(T));
    chunks_[c] = std::move(trimmed);
  }
}

template class ChunkedStorage<uint32_t>;
template class ChunkedStorage<int32_t>;
template class ChunkedStorage<int64_t>;
template class ChunkedStorage<double>;
template class ChunkedStorage<StringPool::Id>;

ChunkedBits ChunkedBits::CreateWithSize(uint32_t total, bool value) {
  ChunkedBits out;
  for (uint32_t off = 0; off < total; off += kChunkSize) {
    uint32_t len = std::min(kChunkSize, total - off);
    out.AppendChunk(ChunkBits::CreateWithSize(len, value));
  }
  return out;
}

void ChunkedBits::AppendChunk(const ChunkBits& bv) {
  chunks_.push_back(std::make_unique<ChunkBits>(bv));
}

void ChunkedBits::StartNewChunk() {
  chunks_.push_back(std::make_unique<ChunkBits>());
}

void ChunkedBits::Fill(uint32_t start_row, bool bit, uint32_t count) {
  uint32_t row = start_row;
  while (count > 0) {
    uint32_t offset = row & kChunkMask;
    if (offset == 0) {
      StartNewChunk();
    }
    uint32_t n = std::min(count, kChunkSize - offset);
    if (bit) {
      chunks_[row >> kChunkBits]->FillBits(offset, n, true);
    }
    row += n;
    count -= n;
  }
}

bool ChunkedBits::AnyBitSet() const {
  for (const auto& c : chunks_) {
    if (c && c->AnyBitSet()) {
      return true;
    }
  }
  return false;
}

uint64_t ChunkedBits::CountSetBits() const {
  uint64_t total = 0;
  for (const auto& c : chunks_) {
    if (c) {
      total += c->CountSetBits();
    }
  }
  return total;
}

void ChunkedBits::shrink_to_fit() {
  chunks_.shrink_to_fit();
}

void ChunkedBits::clear() {
  chunks_.clear();
}

}  // namespace internal

struct ColumnSpillState final : public core::Spillable {
  static constexpr uint32_t kInvalidChunk =
      std::numeric_limits<uint32_t>::max();

  // Per-chunk first/last values stored in raw bits for sorted columns so
  // coarse binary search across spilled chunks does zero disk I/O.
  struct ChunkBounds {
    uint64_t min_bits = 0;
    uint64_t max_bits = 0;
  };

  ColumnSpillState(Column* column_in, core::MemoryBudget* budget_in)
      : column(column_in),
        budget(budget_in),
        owner_id(budget_in->AllocateOwnerId()) {}

  ~ColumnSpillState() override;

  void Clear() {
    uint64_t resident = 0;
    for (uint32_t b : resident_chunk_bytes) {
      resident += b;
    }
    if (resident > 0) {
      budget->RemoveBytes(resident);
    }
    budget->UnregisterOwner(this, owner_id);
    resident_chunk_bytes.clear();
    spilled_frames.clear();
    chunk_bounds.clear();
    spilled_chunk_count = 0;
    pinned_chunk = kInvalidChunk;
    evicted_pinned = false;
  }

  static uint64_t ReadRawBits(const uint8_t* ptr, uint32_t elem_size) {
    uint64_t bits = 0;
    memcpy(&bits, ptr, elem_size);
    return bits;
  }

  bool Evict(uint32_t chunk) override {
    if (chunk >= column->sources.size() || column->sources[chunk].spilled ||
        chunk >= resident_chunk_bytes.size() ||
        resident_chunk_bytes[chunk] == 0) {
      return false;
    }
    if (chunk == pinned_chunk) {
      evicted_pinned = true;
      return false;
    }
    bool nullable = column->null_storage.nullability().Is<Nullable>();
    uint32_t total_bytes = resident_chunk_bytes[chunk];
    uint32_t validity_bytes = nullable ? sizeof(ChunkBits) : 0u;
    PERFETTO_DCHECK(total_bytes >= validity_bytes);
    uint32_t value_bytes = total_bytes - validity_bytes;

    base::Span<const uint8_t> header;
    if (nullable) {
      const auto* bits = reinterpret_cast<const uint8_t*>(
          &column->null_storage.GetNullBitVector().chunk(chunk));
      header = base::Span<const uint8_t>(bits, bits + validity_bytes);
    }
    base::Span<const uint8_t> payload;
    if (value_bytes > 0) {
      const auto* vals =
          static_cast<const uint8_t*>(column->storage.chunk_data(chunk));
      PERFETTO_DCHECK(vals != nullptr);
      payload = base::Span<const uint8_t>(vals, vals + value_bytes);
    }

    // Record per-chunk first/last bounds in O(1) for sorted non-null columns
    // before freeing the chunk's memory.
    ChunkBounds bounds{};
    bool save_bounds = !nullable && value_bytes > 0 &&
                       (column->sort_state.Is<Sorted>() ||
                        column->sort_state.Is<SetIdSorted>());
    if (save_bounds) {
      uint32_t elem_size = column->ElementSize();
      uint32_t elem_count = value_bytes / elem_size;
      bounds.min_bits = ReadRawBits(payload.b, elem_size);
      bounds.max_bits = ReadRawBits(
          payload.b + static_cast<size_t>(elem_count - 1) * elem_size,
          elem_size);
    }

    std::optional<core::SpillFrame> frame = budget->WriteFrame(header, payload);
    if (!frame.has_value()) {
      return false;
    }

    column->storage.VisitChunked([chunk](auto& s) { s.FreeChunk(chunk); });
    if (nullable) {
      column->null_storage.GetNullBitVector().FreeChunk(chunk);
    }
    column->sources[chunk].data = nullptr;
    column->sources[chunk].validity = nullptr;
    column->sources[chunk].spilled = true;

    if (spilled_frames.size() <= chunk) {
      spilled_frames.push_back_multiple(
          core::SpillFrame{}, column->sources.size() - spilled_frames.size());
    }
    spilled_frames[chunk] = *frame;
    if (save_bounds) {
      if (chunk_bounds.size() <= chunk) {
        chunk_bounds.push_back_multiple(
            ChunkBounds{}, column->sources.size() - chunk_bounds.size());
      }
      chunk_bounds[chunk] = bounds;
    }
    ++spilled_chunk_count;
    resident_chunk_bytes[chunk] = 0;
    budget->RemoveBytes(total_bytes);
    return true;
  }

  Column* column;
  core::MemoryBudget* budget;
  uint32_t owner_id;
  uint32_t spilled_chunk_count = 0;
  uint32_t pinned_chunk = kInvalidChunk;
  bool evicted_pinned = false;
  FlexVector<core::SpillFrame> spilled_frames = {};
  FlexVector<ChunkBounds> chunk_bounds = {};
  FlexVector<uint32_t> resident_chunk_bytes = {};
};

ColumnSpillState::~ColumnSpillState() {
  Clear();
}

Column::Column(Storage storage_in,
               NullStorage null_storage_in,
               SortState sort_state_in,
               DuplicateState duplicate_state_in,
               SpecializedStorage specialized_storage_in)
    : storage(std::move(storage_in)),
      null_storage(std::move(null_storage_in)),
      sort_state(sort_state_in),
      duplicate_state(duplicate_state_in),
      specialized_storage(std::move(specialized_storage_in)) {}

Column::~Column() = default;

void Column::AttachMemoryBudget(core::MemoryBudget* budget) {
  if (!budget || storage.type().Is<core::Id>()) {
    return;
  }
  spill = std::make_unique<ColumnSpillState>(this, budget);
}

bool Column::HasSpilledChunks() const {
  return PERFETTO_UNLIKELY(spill && spill->spilled_chunk_count > 0);
}

uint32_t Column::ElementSize() const {
  switch (storage.type().index()) {
    case StorageType::GetTypeIndex<core::Id>():
      return 0;
    case StorageType::GetTypeIndex<core::Uint32>():
    case StorageType::GetTypeIndex<core::Int32>():
    case StorageType::GetTypeIndex<core::String>():
      return sizeof(uint32_t);
    case StorageType::GetTypeIndex<core::Int64>():
    case StorageType::GetTypeIndex<core::Double>():
      return sizeof(uint64_t);
    default:
      PERFETTO_FATAL("Invalid storage type");
  }
}

void Column::TrackCompletedChunk(uint32_t chunk, uint32_t rows_in_chunk) {
  if (!spill || rows_in_chunk == 0) {
    return;
  }
  if (chunk < spill->resident_chunk_bytes.size() &&
      spill->resident_chunk_bytes[chunk] > 0) {
    return;
  }
  if (sources[chunk].spilled) {
    return;
  }
  bool nullable = null_storage.nullability().Is<Nullable>();
  uint32_t elem_count = rows_in_chunk;
  if (sources[chunk].sparse) {
    elem_count = null_storage.GetNullBitVector().chunk(chunk).CountSetBits();
  }
  uint32_t total_bytes =
      elem_count * ElementSize() + (nullable ? sizeof(ChunkBits) : 0u);
  if (spill->resident_chunk_bytes.size() <= chunk) {
    spill->resident_chunk_bytes.push_back_multiple(
        0u, chunk + 1 - spill->resident_chunk_bytes.size());
  }
  spill->resident_chunk_bytes[chunk] = total_bytes;
  spill->budget->TrackSpillable(spill.get(), chunk, total_bytes,
                                core::MemoryBudget::EvictMode::kImmediate);
}

void Column::OnSparseExpandedForWrite(uint32_t chunk, uint32_t len) {
  if (!spill || chunk >= spill->resident_chunk_bytes.size() ||
      spill->resident_chunk_bytes[chunk] == 0) {
    return;
  }
  uint32_t new_bytes = len * ElementSize() + sizeof(ChunkBits);
  uint32_t old_bytes = spill->resident_chunk_bytes[chunk];
  spill->resident_chunk_bytes[chunk] = new_bytes;
  if (new_bytes > old_bytes) {
    spill->pinned_chunk = chunk;
    spill->evicted_pinned = false;
    spill->budget->AddBytes(new_bytes - old_bytes);
    spill->pinned_chunk = ColumnSpillState::kInvalidChunk;
    if (spill->evicted_pinned) {
      spill->evicted_pinned = false;
      spill->budget->TrackSpillable(spill.get(), chunk, 0,
                                    core::MemoryBudget::EvictMode::kDeferred);
    }
  } else if (old_bytes > new_bytes) {
    spill->budget->RemoveBytes(old_bytes - new_bytes);
  }
}

void Column::ClearSpillState() {
  if (spill) {
    spill->Clear();
  }
}

bool Column::AnyNonNull() const {
  const auto* bv = null_storage.MaybeGetNullBitVector();
  if (!bv) {
    return !sources.empty();
  }
  if (!HasSpilledChunks()) {
    return bv->AnyBitSet();
  }
  if (bv->AnyBitSet()) {
    return true;
  }
  for (uint32_t c = 0; c < sources.size(); ++c) {
    if (sources[c].spilled) {
      GatherSource s = LoadSpilledChunk(c);
      if (s.validity->AnyBitSet()) {
        return true;
      }
    }
  }
  return false;
}

GatherSource Column::LoadSpilledChunk(uint32_t chunk) const {
  PERFETTO_DCHECK(spill && sources[chunk].spilled);
  const core::SpillFrame& frame = spill->spilled_frames[chunk];
  const uint8_t* raw =
      spill->budget->GetOrLoadCached(spill->owner_id, chunk, frame);
  PERFETTO_CHECK(raw != nullptr);
  bool nullable = null_storage.nullability().Is<Nullable>();
  const ChunkBits* validity =
      nullable ? reinterpret_cast<const ChunkBits*>(raw) : nullptr;
  const uint8_t* values = raw + (nullable ? sizeof(ChunkBits) : 0u);
  bool has_values = frame.raw_size > (nullable ? sizeof(ChunkBits) : 0u);
  return GatherSource{has_values ? values : nullptr, validity, 0u,
                      sources[chunk].sparse, false};
}

void Column::ReloadChunkInPlace(uint32_t chunk) {
  PERFETTO_DCHECK(spill && sources[chunk].spilled);
  core::SpillFrame frame = spill->spilled_frames[chunk];
  spill->budget->ReserveForReload(frame.raw_size);

  bool nullable = null_storage.nullability().Is<Nullable>();
  uint32_t elem_size = ElementSize();
  if (!nullable) {
    uint32_t elem_count = frame.raw_size / elem_size;
    uint8_t* dst = nullptr;
    storage.VisitChunked([chunk, elem_count, &dst](auto& s) {
      dst =
          reinterpret_cast<uint8_t*>(s.AllocChunkForReload(chunk, elem_count));
    });
    PERFETTO_CHECK(spill->budget->ReadFrame(frame, dst));
  } else {
    std::vector<uint8_t> raw(frame.raw_size);
    PERFETTO_CHECK(spill->budget->ReadFrame(frame, raw.data()));
    ChunkBits& bv = null_storage.GetNullBitVector().AllocChunkForReload(chunk);
    memcpy(&bv, raw.data(), sizeof(ChunkBits));
    uint32_t value_bytes = frame.raw_size - sizeof(ChunkBits);
    uint32_t elem_count = value_bytes / elem_size;
    if (elem_count > 0) {
      storage.VisitChunked([chunk, elem_count, value_bytes, &raw](auto& s) {
        auto* dst = s.AllocChunkForReload(chunk, elem_count);
        memcpy(dst, raw.data() + sizeof(ChunkBits), value_bytes);
      });
    }
  }

  sources[chunk].data = storage.chunk_data(chunk);
  sources[chunk].validity =
      nullable ? &null_storage.GetNullBitVector().chunk(chunk) : nullptr;
  sources[chunk].spilled = false;
  spill->spilled_frames[chunk] = core::SpillFrame{};
  --spill->spilled_chunk_count;
  spill->budget->InvalidateCache(spill->owner_id, chunk);
  if (spill->resident_chunk_bytes.size() <= chunk) {
    spill->resident_chunk_bytes.push_back_multiple(
        0u, chunk + 1 - spill->resident_chunk_bytes.size());
  }
  spill->resident_chunk_bytes[chunk] = frame.raw_size;
  spill->budget->TrackSpillable(spill.get(), chunk, frame.raw_size,
                                core::MemoryBudget::EvictMode::kDeferred);
}

namespace {

template <typename DataType>
DataType DecodeBoundsBits(uint64_t bits) {
  DataType v{};
  memcpy(&v, &bits, sizeof(DataType));
  return v;
}

// Returns the last value in chunk `c` of a sorted non-null column without
// reading from disk if `c` is spilled.
template <typename DataType>
PERFETTO_ALWAYS_INLINE DataType SortedChunkMax(const Column& col,
                                               uint32_t chunk,
                                               uint32_t chunk_end_row) {
  const GatherSource& s = col.sources[chunk];
  if (PERFETTO_UNLIKELY(s.spilled)) {
    return DecodeBoundsBits<DataType>(col.spill->chunk_bounds[chunk].max_bits);
  }
  uint32_t last_off = (chunk_end_row - 1) & kChunkMask;
  return static_cast<const DataType*>(s.data)[last_off];
}

// Two-level sorted lower_bound (`!kUpper`) or upper_bound (`kUpper`):
// 1. Coarse binary search across chunk maxes (zero disk I/O for spilled
// chunks).
// 2. Per-chunk filter::ChunkSortedBound on the single boundary chunk.
template <bool kUpper, typename DataType, typename ValueType>
PERFETTO_NO_INLINE uint32_t SortedBoundImpl(const Column& col,
                                            ValueType val,
                                            const StringPool* pool,
                                            Range range) {
  if (range.b >= range.e) {
    return range.b;
  }
  uint32_t first_c = range.b >> kChunkBits;
  uint32_t last_c = (range.e - 1) >> kChunkBits;
  auto cmp_lt = filter::SortedLowerBoundComparator<DataType>(pool);
  auto cmp_gt = filter::SortedUpperBoundComparator<DataType>(pool);

  // Find the first chunk c in [first_c, last_c] whose max could satisfy
  // `>= val` (!kUpper) or `> val` (kUpper).
  uint32_t lo = first_c;
  uint32_t hi = last_c + 1;
  while (lo < hi) {
    uint32_t mid = lo + ((hi - lo) >> 1);
    uint32_t chunk_end = std::min(range.e, (mid + 1) << kChunkBits);
    DataType mx = SortedChunkMax<DataType>(col, mid, chunk_end);
    bool skip = kUpper ? !cmp_gt(val, mx) : cmp_lt(mx, val);
    if (skip) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  if (lo > last_c) {
    return range.e;
  }
  uint32_t chunk_base = lo << kChunkBits;
  uint32_t b_off = std::max(range.b, chunk_base) - chunk_base;
  uint32_t e_off = std::min(range.e, chunk_base + kChunkSize) - chunk_base;
  if (PERFETTO_UNLIKELY(col.sources[lo].spilled) && b_off == 0) {
    DataType mn =
        DecodeBoundsBits<DataType>(col.spill->chunk_bounds[lo].min_bits);
    bool before_all = kUpper ? cmp_gt(val, mn) : !cmp_lt(mn, val);
    if (before_all) {
      return chunk_base;
    }
  }
  GatherSource s = col.ResolveChunk(lo);
  uint32_t off = filter::ChunkSortedBound<kUpper>(
      static_cast<const DataType*>(s.data), b_off, e_off, val, pool);
  return chunk_base + off;
}

// Advances from `start` to the first row in `[start, range_end)` whose value
// differs from `val`, skipping whole chunks via chunk maxes with zero disk I/O.
template <typename DataType>
uint32_t SortedEqualEndImpl(const Column& col,
                            uint32_t start,
                            uint32_t range_end,
                            const DataType& val) {
  if (start >= range_end) {
    return start;
  }
  uint32_t c = start >> kChunkBits;
  uint32_t last_c = (range_end - 1) >> kChunkBits;
  uint32_t off = start & kChunkMask;
  while (c < last_c) {
    uint32_t chunk_end = (c + 1) << kChunkBits;
    DataType mx = SortedChunkMax<DataType>(col, c, chunk_end);
    if (!std::equal_to<>{}(mx, val)) {
      if (PERFETTO_UNLIKELY(col.sources[c].spilled) && off == 0) {
        DataType mn =
            DecodeBoundsBits<DataType>(col.spill->chunk_bounds[c].min_bits);
        if (!std::equal_to<>{}(mn, val)) {
          return c << kChunkBits;
        }
      }
      GatherSource s = col.ResolveChunk(c);
      return (c << kChunkBits) +
             filter::ChunkEqualEnd(static_cast<const DataType*>(s.data), off,
                                   kChunkSize, val);
    }
    ++c;
    off = 0;
  }
  uint32_t chunk_base = c << kChunkBits;
  if (PERFETTO_UNLIKELY(col.sources[c].spilled) && off == 0) {
    DataType mn =
        DecodeBoundsBits<DataType>(col.spill->chunk_bounds[c].min_bits);
    if (!std::equal_to<>{}(mn, val)) {
      return chunk_base;
    }
  }
  uint32_t e_off = range_end - chunk_base;
  GatherSource s = col.ResolveChunk(c);
  return chunk_base +
         filter::ChunkEqualEnd(static_cast<const DataType*>(s.data), off, e_off,
                               val);
}

template <typename T>
Range SearchSortedTyped(const Column& col,
                        RangeOp op,
                        const filter::CastFilterValueResult::Value& value,
                        const StringPool* pool,
                        Range range) {
  using DataType = typename T::cpp_type;
  using M =
      StorageType::VariantTypeAtIndex<T, filter::CastFilterValueResult::Value>;
  M val = base::unchecked_get<M>(value);
  switch (op.index()) {
    case RangeOp::GetTypeIndex<Eq>(): {
      if (range.b >= range.e) {
        return range;
      }
      DataType cmp_value;
      if constexpr (std::is_same_v<DataType, StringPool::Id>) {
        std::optional<StringPool::Id> id = pool->GetId(base::StringView(val));
        if (!id) {
          return {range.b, range.b};
        }
        cmp_value = *id;
      } else {
        cmp_value = val;
      }
      uint32_t eq_start =
          SortedBoundImpl<false, DataType>(col, val, pool, range);
      uint32_t eq_end = SortedEqualEndImpl(col, eq_start, range.e, cmp_value);
      return {eq_start, eq_end};
    }
    case RangeOp::GetTypeIndex<Lt>():
      return {range.b, SortedBoundImpl<false, DataType>(col, val, pool, range)};
    case RangeOp::GetTypeIndex<Le>():
      return {range.b, SortedBoundImpl<true, DataType>(col, val, pool, range)};
    case RangeOp::GetTypeIndex<Gt>():
      return {SortedBoundImpl<true, DataType>(col, val, pool, range), range.e};
    case RangeOp::GetTypeIndex<Ge>():
      return {SortedBoundImpl<false, DataType>(col, val, pool, range), range.e};
    default:
      PERFETTO_FATAL("Unsupported range op");
  }
}

template <typename T, typename N>
PERFETTO_ALWAYS_INLINE bool ReadIndexCell(const Column& col,
                                          uint32_t row,
                                          typename T::cpp_type* out) {
  uint32_t c = row >> kChunkBits;
  uint32_t off = row & kChunkMask;
  GatherSource s = col.ResolveChunk(c);
  uint32_t si = off;
  if constexpr (!std::is_same_v<N, NonNull>) {
    if (!s.validity->is_set(off)) {
      return false;
    }
    if (s.sparse) {
      si = s.validity->CountSetBitsBefore(off);
    }
  }
  *out = static_cast<const typename T::cpp_type*>(s.data)[si];
  return true;
}

template <typename T, typename N, typename Resolved>
PERFETTO_NO_INLINE std::pair<const uint32_t*, const uint32_t*>
IndexEqualRangeImpl(const Column& col,
                    const uint32_t* begin,
                    const uint32_t* end,
                    const Resolved& target,
                    const StringPool* pool) {
  using DataType = typename T::cpp_type;
  auto* lb = LowerBound<filter::kCheapCompare<T>>(
      begin, end, target, [&](uint32_t row, const Resolved&) {
        DataType v;
        if (!ReadIndexCell<T, N>(col, row, &v)) {
          return true;
        }
        if constexpr (std::is_same_v<T, String>) {
          return pool->Get(v) < target;
        } else {
          return v < target;
        }
      });
  auto* ub = GallopingPartitionPoint(lb, end, [&](uint32_t row) {
    DataType v;
    if (!ReadIndexCell<T, N>(col, row, &v)) {
      return false;
    }
    if constexpr (std::is_same_v<T, String>) {
      return !(target < pool->Get(v));
    } else {
      return !(target < v);
    }
  });
  return {lb, ub};
}

template <typename T, typename N>
base::Span<const uint32_t> SearchIndexEqualTyped(
    const Column& col,
    const filter::CastFilterValueResult::Value& value,
    const StringPool* pool,
    base::Span<const uint32_t> entries) {
  using M =
      StorageType::VariantTypeAtIndex<T, filter::CastFilterValueResult::Value>;
  auto [b, e] = IndexEqualRangeImpl<T, N>(col, entries.b, entries.e,
                                          base::unchecked_get<M>(value), pool);
  return {b, e};
}

template <typename T>
base::Span<const uint32_t> SearchIndexEqualDispatch(
    const Column& col,
    const filter::CastFilterValueResult::Value& value,
    const StringPool* pool,
    base::Span<const uint32_t> entries) {
  if (col.null_storage.nullability().Is<NonNull>()) {
    return SearchIndexEqualTyped<T, NonNull>(col, value, pool, entries);
  }
  return SearchIndexEqualTyped<T, Nullable>(col, value, pool, entries);
}

template <typename T, typename N>
uint32_t* SearchIndexInTyped(const Column& col,
                             const filter::CastFilterValueListResult& list,
                             const StringPool* pool,
                             base::Span<const uint32_t> entries,
                             uint32_t row_count,
                             uint32_t* out) {
  using VL = StorageType::VariantTypeAtIndex<
      T, filter::CastFilterValueListResult::ValueList>;
  const VL& vl = base::unchecked_get<VL>(list.value_list);
  if (!vl.empty() &&
      vl.size() <= filter::kFilterInIndexedBinarySearchThreshold) {
    uint32_t* write = out;
    for (const auto& cmp_val : vl) {
      std::pair<const uint32_t*, const uint32_t*> range;
      if constexpr (std::is_same_v<T, String>) {
        range = IndexEqualRangeImpl<T, N>(col, entries.b, entries.e,
                                          pool->Get(cmp_val), pool);
      } else {
        range =
            IndexEqualRangeImpl<T, N>(col, entries.b, entries.e, cmp_val, pool);
      }
      auto n = static_cast<size_t>(range.second - range.first);
      memcpy(write, range.first, n * sizeof(uint32_t));
      write += n;
    }
    SortByKey(out, write, [](uint32_t row) { return row; });
    return write;
  }
  using HM = StorageType::VariantTypeAtIndex<
      T, filter::CastFilterValueListResult::ValueHashMap>;
  const auto& hm = base::unchecked_get<HM>(list.hash_map);
  uint32_t* write = out;
  if (entries.size() == row_count) {
    for (uint32_t r = 0; r < row_count; ++r) {
      typename T::cpp_type v;
      if (ReadIndexCell<T, N>(col, r, &v) && hm.Find(v) != nullptr) {
        *write++ = r;
      }
    }
    return write;
  }
  for (const uint32_t* it = entries.b; it != entries.e; ++it) {
    typename T::cpp_type v;
    if (ReadIndexCell<T, N>(col, *it, &v) && hm.Find(v) != nullptr) {
      *write++ = *it;
    }
  }
  SortByKey(out, write, [](uint32_t row) { return row; });
  return write;
}

template <typename T>
uint32_t* SearchIndexInDispatch(const Column& col,
                                const filter::CastFilterValueListResult& list,
                                const StringPool* pool,
                                base::Span<const uint32_t> entries,
                                uint32_t row_count,
                                uint32_t* out) {
  if (col.null_storage.nullability().Is<NonNull>()) {
    return SearchIndexInTyped<T, NonNull>(col, list, pool, entries, row_count,
                                          out);
  }
  return SearchIndexInTyped<T, Nullable>(col, list, pool, entries, row_count,
                                         out);
}

}  // namespace

Range Column::SearchSorted(RangeOp op,
                           const filter::CastFilterValueResult::Value& value,
                           const StringPool* pool,
                           Range range) const {
  switch (storage.type().index()) {
    case StorageType::GetTypeIndex<core::Id>(): {
      uint32_t id =
          std::holds_alternative<uint32_t>(value)
              ? base::unchecked_get<uint32_t>(value)
              : base::unchecked_get<filter::CastFilterValueResult::Id>(value)
                    .value;
      switch (op.index()) {
        case RangeOp::GetTypeIndex<Eq>():
          filter::IdEqualRange(id, range);
          return range;
        case RangeOp::GetTypeIndex<Lt>():
          filter::IdBound(id, /*begin=*/false, range);
          return range;
        case RangeOp::GetTypeIndex<Le>():
          filter::IdBound(id + 1, /*begin=*/false, range);
          return range;
        case RangeOp::GetTypeIndex<Gt>():
          filter::IdBound(id + 1, /*begin=*/true, range);
          return range;
        case RangeOp::GetTypeIndex<Ge>():
          filter::IdBound(id, /*begin=*/true, range);
          return range;
        default:
          PERFETTO_FATAL("Unsupported search operator");
      }
    }
    case StorageType::GetTypeIndex<core::Uint32>():
      return SearchSortedTyped<core::Uint32>(*this, op, value, pool, range);
    case StorageType::GetTypeIndex<core::Int32>():
      return SearchSortedTyped<core::Int32>(*this, op, value, pool, range);
    case StorageType::GetTypeIndex<core::Int64>():
      return SearchSortedTyped<core::Int64>(*this, op, value, pool, range);
    case StorageType::GetTypeIndex<core::Double>():
      return SearchSortedTyped<core::Double>(*this, op, value, pool, range);
    case StorageType::GetTypeIndex<core::String>():
      return SearchSortedTyped<core::String>(*this, op, value, pool, range);
    default:
      PERFETTO_FATAL("Unsupported storage type");
  }
}

void Column::SetIdSortedEqualRange(uint32_t val, Range& range) const {
  uint32_t cur = std::clamp(val, range.b, range.e);
  range.b = cur;
  range.e = SortedEqualEndImpl<uint32_t>(*this, cur, range.e, val);
}

base::Span<const uint32_t> Column::SearchIndexEqual(
    const filter::CastFilterValueResult::Value& value,
    const StringPool* pool,
    base::Span<const uint32_t> entries) const {
  switch (storage.type().index()) {
    case StorageType::GetTypeIndex<core::Uint32>():
      return SearchIndexEqualDispatch<core::Uint32>(*this, value, pool,
                                                    entries);
    case StorageType::GetTypeIndex<core::Int32>():
      return SearchIndexEqualDispatch<core::Int32>(*this, value, pool, entries);
    case StorageType::GetTypeIndex<core::Int64>():
      return SearchIndexEqualDispatch<core::Int64>(*this, value, pool, entries);
    case StorageType::GetTypeIndex<core::Double>():
      return SearchIndexEqualDispatch<core::Double>(*this, value, pool,
                                                    entries);
    case StorageType::GetTypeIndex<core::String>():
      return SearchIndexEqualDispatch<core::String>(*this, value, pool,
                                                    entries);
    default:
      PERFETTO_FATAL("Unsupported storage type");
  }
}

uint32_t* Column::SearchIndexIn(const filter::CastFilterValueListResult& list,
                                const StringPool* pool,
                                base::Span<const uint32_t> entries,
                                uint32_t row_count,
                                uint32_t* out) const {
  switch (storage.type().index()) {
    case StorageType::GetTypeIndex<core::Uint32>():
      return SearchIndexInDispatch<core::Uint32>(*this, list, pool, entries,
                                                 row_count, out);
    case StorageType::GetTypeIndex<core::Int32>():
      return SearchIndexInDispatch<core::Int32>(*this, list, pool, entries,
                                                row_count, out);
    case StorageType::GetTypeIndex<core::Int64>():
      return SearchIndexInDispatch<core::Int64>(*this, list, pool, entries,
                                                row_count, out);
    case StorageType::GetTypeIndex<core::Double>():
      return SearchIndexInDispatch<core::Double>(*this, list, pool, entries,
                                                 row_count, out);
    case StorageType::GetTypeIndex<core::String>():
      return SearchIndexInDispatch<core::String>(*this, list, pool, entries,
                                                 row_count, out);
    default:
      PERFETTO_FATAL("Unsupported storage type");
  }
}

void Column::InitSources(uint32_t row_count) {
  uint32_t chunk_count = (row_count + kChunkMask) >> kChunkBits;
  const auto* null_bv = null_storage.MaybeGetNullBitVector();
  const void* const* chunks = storage.raw_chunks();
  sources.resize(chunk_count);
  for (uint32_t ch = 0; ch < chunk_count; ++ch) {
    sources[ch] = {chunks ? chunks[ch] : nullptr,
                   null_bv ? &null_bv->chunk(ch) : nullptr,
                   chunks ? 0u : (ch << kChunkBits), false};
  }
}

void Column::CompactChunkIfSparse(uint32_t chunk, uint32_t len) {
  if (!null_storage.nullability().Is<Nullable>() || len != kChunkSize) {
    return;
  }
  const ChunkBits& bv = null_storage.GetNullBitVector().chunk(chunk);
  if (bv.CountSetBits() < internal::ChunkedBits::kSparseThreshold) {
    storage.VisitChunked([&](auto& s) { s.CompactChunk(chunk, bv, len); });
    sources[chunk].data = storage.chunk_data(chunk);
    sources[chunk].sparse = true;
  }
}

void Column::CompactSparseChunks(uint32_t row_count) {
  uint32_t full_chunks = row_count >> kChunkBits;
  for (uint32_t c = 0; c < full_chunks; ++c) {
    CompactChunkIfSparse(c, kChunkSize);
  }
}

bool Column::HasSparseChunks() const {
  for (const GatherSource& s : sources) {
    if (s.sparse) {
      return true;
    }
  }
  return false;
}

const void* const* Storage::raw_chunks() const {
  switch (type_.index()) {
    case StorageType::GetTypeIndex<core::Id>():
      return nullptr;
    case StorageType::GetTypeIndex<core::Uint32>():
      return base::unchecked_get<Storage::Uint32>(data_).raw_chunks();
    case StorageType::GetTypeIndex<core::Int32>():
      return base::unchecked_get<Storage::Int32>(data_).raw_chunks();
    case StorageType::GetTypeIndex<core::Int64>():
      return base::unchecked_get<Storage::Int64>(data_).raw_chunks();
    case StorageType::GetTypeIndex<core::Double>():
      return base::unchecked_get<Storage::Double>(data_).raw_chunks();
    case StorageType::GetTypeIndex<core::String>():
      return base::unchecked_get<Storage::String>(data_).raw_chunks();
    default:
      PERFETTO_FATAL("Should not reach here");
  }
}

uint32_t Storage::chunk_count() const {
  switch (type_.index()) {
    case StorageType::GetTypeIndex<core::Id>():
      return (base::unchecked_get<Storage::Id>(data_).size + kChunkSize - 1) >>
             kChunkBits;
    case StorageType::GetTypeIndex<core::Uint32>():
      return base::unchecked_get<Storage::Uint32>(data_).chunk_count();
    case StorageType::GetTypeIndex<core::Int32>():
      return base::unchecked_get<Storage::Int32>(data_).chunk_count();
    case StorageType::GetTypeIndex<core::Int64>():
      return base::unchecked_get<Storage::Int64>(data_).chunk_count();
    case StorageType::GetTypeIndex<core::Double>():
      return base::unchecked_get<Storage::Double>(data_).chunk_count();
    case StorageType::GetTypeIndex<core::String>():
      return base::unchecked_get<Storage::String>(data_).chunk_count();
    default:
      PERFETTO_FATAL("Should not reach here");
  }
}

}  // namespace perfetto::trace_processor::core::dataframe
