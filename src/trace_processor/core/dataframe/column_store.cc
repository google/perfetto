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

#include "src/trace_processor/core/dataframe/column_store.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/variant.h"
#include "src/trace_processor/containers/null_term_string_view.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/duplicate_types.h"
#include "src/trace_processor/core/common/filter_value_cast.h"
#include "src/trace_processor/core/common/null_types.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/dataframe/types.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/core/util/ops.h"
#include "src/trace_processor/core/util/range.h"
#include "src/trace_processor/util/sort.h"
#include "src/trace_processor/util/sorted_search.h"

namespace perfetto::trace_processor::core::dataframe {
namespace {

Storage MakeEmptyStorage(StorageType type) {
  switch (type.index()) {
    case StorageType::GetTypeIndex<Id>():
      return Storage(Storage::Id{0});
    case StorageType::GetTypeIndex<Uint32>():
      return Storage(Storage::Uint32{});
    case StorageType::GetTypeIndex<Int32>():
      return Storage(Storage::Int32{});
    case StorageType::GetTypeIndex<Int64>():
      return Storage(Storage::Int64{});
    case StorageType::GetTypeIndex<Double>():
      return Storage(Storage::Double{});
    case StorageType::GetTypeIndex<String>():
      return Storage(Storage::String{});
    default:
      PERFETTO_FATAL("Invalid storage type");
  }
}

NullStorage MakeEmptyNullStorage(Nullability nullability) {
  return nullability.Is<NonNull>() ? NullStorage(NullStorage::NonNull{})
                                   : NullStorage(NullStorage::Nullable{});
}

uint32_t EstimateDistinctChunked(StorageType type,
                                 const FlexVector<GatherSource>& sources,
                                 uint32_t row_count,
                                 DuplicateState duplicate_state) {
  if (!duplicate_state.Is<HasDuplicates>()) {
    return 0;
  }
  base::FlatHashMapV2<int64_t, uint32_t> counts;
  base::Span<const GatherSource> span(sources.data(),
                                      sources.data() + sources.size());
  switch (type.index()) {
    case StorageType::GetTypeIndex<Uint32>():
      return core::ops::EstimateDistinctCount<uint32_t>(&counts, span,
                                                        row_count);
    case StorageType::GetTypeIndex<Int32>():
      return core::ops::EstimateDistinctCount<int32_t>(&counts, span,
                                                       row_count);
    case StorageType::GetTypeIndex<Int64>():
      return core::ops::EstimateDistinctCount<int64_t>(&counts, span,
                                                       row_count);
    case StorageType::GetTypeIndex<String>():
      return core::ops::EstimateDistinctCount<StringPool::Id>(&counts, span,
                                                              row_count);
    case StorageType::GetTypeIndex<Double>():
    case StorageType::GetTypeIndex<Id>():
      return 0;
    default:
      PERFETTO_FATAL("Invalid storage type");
  }
}

class IdColumnStore final : public ColumnStore {
 public:
  bool UsesScratch() const override { return false; }
  ColumnChunkRef ReadChunk(uint32_t chunk,
                           uint32_t offset,
                           uint32_t,
                           void*,
                           ChunkBits*) const override {
    return {nullptr, nullptr, (chunk << kChunkBits) + offset, false};
  }
  uint32_t ReadNonNull32(uint32_t row) const override { return row; }
  uint64_t ReadNonNull64(uint32_t) const override {
    PERFETTO_FATAL("Invalid width for Id column");
  }
  std::optional<uint32_t> ReadNullable32(uint32_t row) const override {
    return row;
  }
  std::optional<uint64_t> ReadNullable64(uint32_t) const override {
    PERFETTO_FATAL("Invalid width for Id column");
  }
  TailChunk BeginTailChunk(uint32_t) override { return {}; }
  void Clear() override {}
};

class ChunkedColumnStore final : public ColumnStore {
 public:
  ChunkedColumnStore(Storage storage,
                     NullStorage null_storage,
                     FlexVector<GatherSource> sources)
      : storage_(std::move(storage)),
        null_storage_(std::move(null_storage)),
        sources_(std::move(sources)),
        elem_size_(StorageWidth(storage_.type())),
        is_id_(storage_.type().Is<Id>()),
        is_nullable_(null_storage_.nullability().Is<Nullable>()) {}

  bool UsesScratch() const override { return false; }

  ColumnChunkRef ReadChunk(uint32_t chunk,
                           uint32_t offset,
                           uint32_t,
                           void*,
                           ChunkBits*) const override {
    const GatherSource& src = sources_[chunk];
    return ColumnChunkRef{src.data, src.validity,
                          src.data ? offset : src.start + offset, src.sparse};
  }

  uint32_t ReadNonNull32(uint32_t row) const override {
    const GatherSource& src = sources_[row >> kChunkBits];
    return src.data ? static_cast<const uint32_t*>(src.data)[row & kChunkMask]
                    : row;
  }

  uint64_t ReadNonNull64(uint32_t row) const override {
    const GatherSource& src = sources_[row >> kChunkBits];
    return static_cast<const uint64_t*>(src.data)[row & kChunkMask];
  }

  std::optional<uint32_t> ReadNullable32(uint32_t row) const override {
    return ReadNullableImpl<uint32_t>(row);
  }

  std::optional<uint64_t> ReadNullable64(uint32_t row) const override {
    return ReadNullableImpl<uint64_t>(row);
  }

  bool HasAnyNonNull() const override {
    const auto* present = null_storage_.MaybeGetNullBitVector();
    return !present || present->AnyBitSet();
  }

  TailChunk BeginTailChunk(uint32_t chunk) override {
    void* data = nullptr;
    storage_.VisitChunked([chunk, &data](auto& s) {
      s.StartDenseChunk(chunk);
      data = s.chunk_data(chunk);
    });
    ChunkBits* bv = nullptr;
    if (is_nullable_) {
      auto& bits = null_storage_.GetNullBitVector();
      bits.StartNewChunk();
      bv = &bits.chunk(chunk);
    }
    sources_.push_back({data, bv, data ? 0u : (chunk << kChunkBits), false});
    return TailChunk{data, bv};
  }

  void CommitTailChunk(uint32_t chunk, uint32_t len) override {
    if (!is_nullable_ || len != kChunkSize) {
      return;
    }
    const ChunkBits& bv = null_storage_.GetNullBitVector().chunk(chunk);
    if (bv.CountSetBits() < internal::ChunkedBits::kSparseThreshold) {
      storage_.VisitChunked(
          [chunk, &bv, len](auto& s) { s.CompactChunk(chunk, bv, len); });
      sources_[chunk].data = storage_.chunk_data(chunk);
      sources_[chunk].sparse = true;
    }
  }

  void SetCell(uint32_t row, const void* value) override {
    uint32_t chunk = row >> kChunkBits;
    uint32_t offset = row & kChunkMask;
    if (is_nullable_) {
      if (sources_[chunk].sparse) {
        const ChunkBits& bv = null_storage_.GetNullBitVector().chunk(chunk);
        storage_.VisitChunked(
            [chunk, &bv](auto& s) { s.ExpandChunk(chunk, bv, kChunkSize); });
        sources_[chunk].data = storage_.chunk_data(chunk);
        sources_[chunk].sparse = false;
      }
      if (value != nullptr) {
        null_storage_.GetNullBitVector().set(row);
        WriteValue(chunk, offset, value);
      } else {
        null_storage_.GetNullBitVector().clear(row);
      }
    } else {
      WriteValue(chunk, offset, value);
    }
  }

  void Clear() override {
    if (is_id_) {
      storage_.unchecked_get<Id>().size = 0;
    } else {
      storage_.VisitChunked([](auto& s) { s.clear(); });
    }
    if (is_nullable_) {
      null_storage_.GetNullBitVector().clear();
    }
    sources_.clear();
  }

  uint32_t Finalize(uint32_t row_count,
                    bool estimate_distinct,
                    DuplicateState duplicate_state) override {
    if (is_id_) {
      storage_.unchecked_get<Id>().size = row_count;
    }
    uint32_t tail_len =
        row_count > 0 ? (((row_count - 1) & kChunkMask) + 1) : 0;
    bool trim_tail = sources_.empty() || !sources_.back().sparse;
    storage_.VisitChunked([tail_len, trim_tail](auto& s) {
      s.shrink_to_fit(trim_tail ? tail_len : kChunkSize);
    });
    if (is_nullable_) {
      null_storage_.GetNullBitVector().shrink_to_fit();
    }
    if (!sources_.empty()) {
      auto last = static_cast<uint32_t>(sources_.size()) - 1;
      sources_[last].data = storage_.chunk_data(last);
    }
    return estimate_distinct
               ? EstimateDistinctChunked(storage_.type(), sources_, row_count,
                                         duplicate_state)
               : 0;
  }

 private:
  template <typename T>
  std::optional<T> ReadNullableImpl(uint32_t row) const {
    const GatherSource& src = sources_[row >> kChunkBits];
    uint32_t off = row & kChunkMask;
    if (src.validity && !src.validity->is_set(off)) {
      return std::nullopt;
    }
    if constexpr (sizeof(T) == sizeof(uint32_t)) {
      if (!src.data) {
        return row;
      }
    }
    uint32_t idx = src.sparse ? src.validity->CountSetBitsBefore(off) : off;
    return static_cast<const T*>(src.data)[idx];
  }

  void WriteValue(uint32_t chunk, uint32_t offset, const void* value) {
    auto* dst =
        static_cast<uint8_t*>(const_cast<void*>(storage_.chunk_data(chunk)));
    memcpy(dst + static_cast<size_t>(offset) * elem_size_, value, elem_size_);
  }

  Storage storage_;
  NullStorage null_storage_;
  FlexVector<GatherSource> sources_;
  uint32_t elem_size_;
  bool is_id_;
  bool is_nullable_;
};

}  // namespace

ColumnStore::~ColumnStore() = default;
bool ColumnStore::UsesScratch() const {
  return true;
}
bool ColumnStore::ChunkFirstValue(uint32_t, void*) const {
  return false;
}
bool ColumnStore::HasAnyNonNull() const {
  return true;
}
TailChunk ColumnStore::BeginTailChunk(uint32_t) {
  PERFETTO_FATAL("ColumnStore is read-only");
}
void ColumnStore::CommitTailChunk(uint32_t, uint32_t) {}
void ColumnStore::SetCell(uint32_t, const void*) {
  PERFETTO_FATAL("ColumnStore is read-only");
}
void ColumnStore::Clear() {
  PERFETTO_FATAL("ColumnStore is read-only");
}
uint32_t ColumnStore::Finalize(uint32_t, bool, DuplicateState) {
  return 0;
}

std::unique_ptr<ColumnStore> MakeChunkedColumnStore(StorageType type,
                                                    Nullability nullability) {
  if (type.Is<Id>() && nullability.Is<NonNull>()) {
    return std::make_unique<IdColumnStore>();
  }
  return std::make_unique<ChunkedColumnStore>(MakeEmptyStorage(type),
                                              MakeEmptyNullStorage(nullability),
                                              FlexVector<GatherSource>{});
}

std::unique_ptr<ColumnStore> MakeChunkedColumnStore(Storage storage,
                                                    NullStorage null_storage,
                                                    uint32_t row_count,
                                                    bool compact_sparse,
                                                    bool all_null_sparse) {
  if (storage.type().Is<Id>() && null_storage.nullability().Is<NonNull>()) {
    return std::make_unique<IdColumnStore>();
  }
  uint32_t chunk_count = (row_count + kChunkMask) >> kChunkBits;
  const auto* null_bv = null_storage.MaybeGetNullBitVector();
  if (compact_sparse && null_bv) {
    uint32_t full_chunks = row_count >> kChunkBits;
    for (uint32_t c = 0; c < full_chunks; ++c) {
      const ChunkBits& bv = null_bv->chunk(c);
      if (bv.CountSetBits() < internal::ChunkedBits::kSparseThreshold) {
        storage.VisitChunked(
            [c, &bv](auto& s) { s.CompactChunk(c, bv, kChunkSize); });
      }
    }
  }
  const void* const* chunks = storage.raw_chunks();
  FlexVector<GatherSource> sources;
  sources.resize(chunk_count);
  for (uint32_t ch = 0; ch < chunk_count; ++ch) {
    bool sparse = all_null_sparse;
    if (!sparse && compact_sparse && null_bv &&
        ch < (row_count >> kChunkBits)) {
      sparse = null_bv->chunk(ch).CountSetBits() <
               internal::ChunkedBits::kSparseThreshold;
    }
    sources[ch] = {chunks ? chunks[ch] : nullptr,
                   null_bv ? &null_bv->chunk(ch) : nullptr,
                   chunks ? 0u : (ch << kChunkBits), sparse};
  }
  return std::make_unique<ChunkedColumnStore>(
      std::move(storage), std::move(null_storage), std::move(sources));
}

namespace {

template <typename Fn>
auto DispatchNonIdType(StorageType type, Fn&& fn) {
  switch (type.index()) {
    case StorageType::GetTypeIndex<Uint32>():
      return fn(Uint32{});
    case StorageType::GetTypeIndex<Int32>():
      return fn(Int32{});
    case StorageType::GetTypeIndex<Int64>():
      return fn(Int64{});
    case StorageType::GetTypeIndex<Double>():
      return fn(Double{});
    case StorageType::GetTypeIndex<String>():
      return fn(String{});
    default:
      PERFETTO_FATAL("Unsupported storage type");
  }
}

template <typename Tag, typename Target>
int CompareDirect(typename Tag::cpp_type lhs,
                  const Target& rhs,
                  const StringPool* pool) {
  if constexpr (std::is_same_v<Tag, String>) {
    NullTermStringView a = pool->Get(lhs);
    return a < rhs ? -1 : (rhs < a ? 1 : 0);
  } else {
    base::ignore_result(pool);
    return lhs < rhs ? -1 : (rhs < lhs ? 1 : 0);
  }
}

template <typename Tag>
int CompareVal(typename Tag::cpp_type lhs,
               const filter::CastFilterValueResult::Value& rhs,
               const StringPool* pool) {
  if constexpr (std::is_same_v<Tag, String>) {
    return CompareDirect<Tag>(
        lhs, NullTermStringView(base::unchecked_get<const char*>(rhs)), pool);
  } else {
    return CompareDirect<Tag>(
        lhs, base::unchecked_get<typename Tag::cpp_type>(rhs), pool);
  }
}

// Gallops from `begin` within `[begin, end)` to find the first row where
// `pred(row)` is false (for short runs, O(log run_len)).
template <typename Pred>
uint32_t GallopRows(uint32_t begin, uint32_t end, Pred&& pred) {
  uint32_t lo = begin;
  uint32_t hi = end;
  for (uint32_t step = 1; lo < hi; step <<= 1) {
    if (!pred(lo)) {
      hi = lo;
      break;
    }
    lo = (lo + step > lo && lo + step < hi) ? lo + step : hi;
  }
  uint32_t b = begin;
  uint32_t e = hi;
  while (b < e) {
    uint32_t mid = b + ((e - b) >> 1);
    if (pred(mid)) {
      b = mid + 1;
    } else {
      e = mid;
    }
  }
  return b;
}

template <typename Tag>
uint32_t FindBound(const ColumnStore& store,
                   bool upper,
                   const filter::CastFilterValueResult::Value& target,
                   Range range,
                   const StringPool* pool) {
  using T = typename Tag::cpp_type;
  if (range.empty()) {
    return range.b;
  }
  uint32_t lo = range.b;
  uint32_t hi = range.e;
  if constexpr (!std::is_same_v<Tag, String>) {
    T probe{};
    uint32_t first_ch = range.b >> kChunkBits;
    uint32_t last_ch = (range.e - 1) >> kChunkBits;
    if (first_ch < last_ch && store.ChunkFirstValue(first_ch, &probe)) {
      int c = CompareVal<Tag>(probe, target, pool);
      if (upper ? (c > 0) : (c >= 0)) {
        return range.b;
      }
      uint32_t clo = first_ch;
      uint32_t chi = last_ch + 1;
      while (clo + 1 < chi) {
        uint32_t mid = clo + ((chi - clo) >> 1);
        T fv{};
        PERFETTO_CHECK(store.ChunkFirstValue(mid, &fv));
        int cmp = CompareVal<Tag>(fv, target, pool);
        if (upper ? (cmp <= 0) : (cmp < 0)) {
          clo = mid;
        } else {
          chi = mid;
        }
      }
      lo = std::max(range.b, clo << kChunkBits);
      hi = std::min(range.e, (clo + 1) << kChunkBits);
    }
  }
  while (lo < hi) {
    uint32_t mid = lo + ((hi - lo) >> 1);
    int cmp = CompareVal<Tag>(store.ReadNonNull<T>(mid), target, pool);
    if (upper ? (cmp <= 0) : (cmp < 0)) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return lo;
}

template <typename Tag>
Range SearchSortedTyped(const ColumnStore& store,
                        RangeOp op,
                        const filter::CastFilterValueResult::Value& value,
                        Range range,
                        const StringPool* pool) {
  using T = typename Tag::cpp_type;
  switch (op.index()) {
    case RangeOp::GetTypeIndex<Eq>(): {
      uint32_t b = FindBound<Tag>(store, /*upper=*/false, value, range, pool);
      if (b == range.e ||
          CompareVal<Tag>(store.ReadNonNull<T>(b), value, pool) != 0) {
        return {b, b};
      }
      uint32_t e = GallopRows(b, range.e, [&](uint32_t r) {
        return CompareVal<Tag>(store.ReadNonNull<T>(r), value, pool) == 0;
      });
      return {b, e};
    }
    case RangeOp::GetTypeIndex<Lt>():
      return {range.b,
              FindBound<Tag>(store, /*upper=*/false, value, range, pool)};
    case RangeOp::GetTypeIndex<Le>():
      return {range.b,
              FindBound<Tag>(store, /*upper=*/true, value, range, pool)};
    case RangeOp::GetTypeIndex<Gt>():
      return {FindBound<Tag>(store, /*upper=*/true, value, range, pool),
              range.e};
    case RangeOp::GetTypeIndex<Ge>():
      return {FindBound<Tag>(store, /*upper=*/false, value, range, pool),
              range.e};
    default:
      PERFETTO_FATAL("Unsupported search operator");
  }
}

template <typename Tag, typename Target>
base::Span<const uint32_t> IndexEqualRangeTyped(
    const ColumnStore& store,
    const Target& target,
    base::Span<const uint32_t> entries,
    const StringPool* pool) {
  using T = typename Tag::cpp_type;
  const uint32_t* lb = LowerBound</*kCheap=*/false>(
      entries.b, entries.e, target, [&](uint32_t row, const Target& tgt) {
        auto v = store.ReadNullable<T>(row);
        return !v.has_value() || CompareDirect<Tag>(*v, tgt, pool) < 0;
      });
  const uint32_t* ub = UpperBound</*kCheap=*/false>(
      lb, entries.e, target, [&](const Target& tgt, uint32_t row) {
        auto v = store.ReadNullable<T>(row);
        return v.has_value() && CompareDirect<Tag>(*v, tgt, pool) > 0;
      });
  return {lb, ub};
}

template <typename Tag>
uint32_t* SearchIndexInTyped(const ColumnStore& store,
                             const filter::CastFilterValueListResult& list,
                             base::Span<const uint32_t> entries,
                             uint32_t row_count,
                             uint32_t* out,
                             const StringPool* pool) {
  using T = typename Tag::cpp_type;
  using VL = StorageType::VariantTypeAtIndex<
      Tag, filter::CastFilterValueListResult::ValueList>;
  const auto& vl = base::unchecked_get<VL>(list.value_list);
  uint32_t* write = out;
  if (!vl.empty() &&
      vl.size() <= filter::kFilterInIndexedBinarySearchThreshold) {
    for (const auto& cmp_val : vl) {
      base::Span<const uint32_t> span;
      if constexpr (std::is_same_v<Tag, String>) {
        span =
            IndexEqualRangeTyped<Tag>(store, pool->Get(cmp_val), entries, pool);
      } else {
        span = IndexEqualRangeTyped<Tag>(store, cmp_val, entries, pool);
      }
      if (!span.empty()) {
        memcpy(write, span.b, span.size() * sizeof(uint32_t));
        write += span.size();
      }
    }
    SortByKey(out, write, [](uint32_t row) { return row; });
    return write;
  }
  using HM = StorageType::VariantTypeAtIndex<
      Tag, filter::CastFilterValueListResult::ValueHashMap>;
  const auto& hm = base::unchecked_get<HM>(list.hash_map);
  if (entries.size() == row_count) {
    for (uint32_t row = 0; row < row_count; ++row) {
      auto v = store.ReadNullable<T>(row);
      if (v.has_value() && hm.Find(*v) != nullptr) {
        *write++ = row;
      }
    }
    return write;
  }
  for (const uint32_t* it = entries.b; it != entries.e; ++it) {
    auto v = store.ReadNullable<T>(*it);
    if (v.has_value() && hm.Find(*v) != nullptr) {
      *write++ = *it;
    }
  }
  SortByKey(out, write, [](uint32_t row) { return row; });
  return write;
}

template <typename T>
void GatherColumnImpl(const ColumnStore& store,
                      base::Span<const uint32_t> rows,
                      void* dst_values,
                      ChunkBits* dst_validity) {
  auto count = static_cast<uint32_t>(rows.size());
  auto* dst = static_cast<T*>(dst_values);
  if (dst_validity) {
    dst_validity->FillBits(0, count, false);
    for (uint32_t i = 0; i < count; ++i) {
      if (auto v = store.ReadNullable<T>(rows.b[i]); v.has_value()) {
        dst[i] = *v;
        dst_validity->set(i);
      } else {
        dst[i] = 0;
      }
    }
  } else {
    for (uint32_t i = 0; i < count; ++i) {
      dst[i] = store.ReadNonNull<T>(rows.b[i]);
    }
  }
}

}  // namespace

Range ColumnStore::SearchSorted(
    StorageType type,
    RangeOp op,
    const filter::CastFilterValueResult::Value& value,
    Range range,
    const StringPool* pool) const {
  if (range.empty()) {
    return range;
  }
  if (type.Is<Id>()) {
    uint32_t id =
        std::holds_alternative<uint32_t>(value)
            ? base::unchecked_get<uint32_t>(value)
            : base::unchecked_get<filter::CastFilterValueResult::Id>(value)
                  .value;
    if (op.Is<Eq>()) {
      bool in_bounds = id >= range.b && id < range.e;
      return {id, id + in_bounds};
    }
    uint32_t bound = (op.Is<Le>() || op.Is<Gt>()) ? id + 1 : id;
    if (op.Is<Lt>() || op.Is<Le>()) {
      return {range.b, std::max(range.b, std::min(range.e, bound))};
    }
    uint32_t new_b = std::max(range.b, bound);
    return {new_b, std::max(new_b, range.e)};
  }
  return DispatchNonIdType(type, [&](auto tag) {
    return SearchSortedTyped<decltype(tag)>(*this, op, value, range, pool);
  });
}

void ColumnStore::SetIdSortedEqualRange(uint32_t val, Range* range) const {
  range->b = std::clamp(val, range->b, range->e);
  range->e = GallopRows(range->b, range->e,
                        [&](uint32_t r) { return ReadNonNull32(r) == val; });
}

base::Span<const uint32_t> ColumnStore::SearchIndexEqual(
    StorageType type,
    const filter::CastFilterValueResult::Value& value,
    base::Span<const uint32_t> entries,
    const StringPool* pool) const {
  return DispatchNonIdType(type, [&](auto tag) {
    using Tag = decltype(tag);
    if constexpr (std::is_same_v<Tag, String>) {
      return IndexEqualRangeTyped<Tag>(
          *this, NullTermStringView(base::unchecked_get<const char*>(value)),
          entries, pool);
    } else {
      return IndexEqualRangeTyped<Tag>(
          *this, base::unchecked_get<typename Tag::cpp_type>(value), entries,
          pool);
    }
  });
}

uint32_t* ColumnStore::SearchIndexIn(
    StorageType type,
    const filter::CastFilterValueListResult& list,
    base::Span<const uint32_t> entries,
    uint32_t row_count,
    uint32_t* out,
    const StringPool* pool) const {
  return DispatchNonIdType(type, [&](auto tag) {
    return SearchIndexInTyped<decltype(tag)>(*this, list, entries, row_count,
                                             out, pool);
  });
}

void ColumnStore::Gather(StorageType type,
                         base::Span<const uint32_t> rows,
                         void* dst_values,
                         ChunkBits* dst_validity) const {
  if (StorageWidth(type) == 4) {
    GatherColumnImpl<uint32_t>(*this, rows, dst_values, dst_validity);
  } else {
    GatherColumnImpl<uint64_t>(*this, rows, dst_values, dst_validity);
  }
}

}  // namespace perfetto::trace_processor::core::dataframe
