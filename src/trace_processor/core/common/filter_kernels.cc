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

#include "src/trace_processor/core/common/filter_kernels.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <type_traits>
#include <variant>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/ext/base/regex.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/string_view.h"
#include "perfetto/ext/base/utils.h"
#include "perfetto/ext/base/variant.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/filter_value_cast.h"
#include "src/trace_processor/core/common/null_types.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/range.h"
#include "src/trace_processor/util/glob.h"
#include "src/trace_processor/util/sort.h"
#include "src/trace_processor/util/sorted_search.h"

namespace perfetto::trace_processor::core::filter {
namespace {

// Random-access iterator over a kChunkSize-chunked column, so the generic
// search routines in util/sorted_search.h work directly on chunked columns.
template <typename T>
struct ChunkedIter {
  const T* const* chunks;
  uint32_t i;

  const T& operator*() const { return chunks[i >> kChunkBits][i & kChunkMask]; }
  const T& operator[](size_t n) const {
    uint32_t idx = i + static_cast<uint32_t>(n);
    return chunks[idx >> kChunkBits][idx & kChunkMask];
  }
  ChunkedIter operator+(size_t n) const {
    return {chunks, i + static_cast<uint32_t>(n)};
  }
  ChunkedIter& operator+=(size_t n) {
    i += static_cast<uint32_t>(n);
    return *this;
  }
  ChunkedIter& operator++() {
    ++i;
    return *this;
  }
  ptrdiff_t operator-(ChunkedIter o) const {
    return static_cast<ptrdiff_t>(i) - static_cast<ptrdiff_t>(o.i);
  }
  bool operator==(ChunkedIter o) const { return i == o.i; }
  bool operator!=(ChunkedIter o) const { return i != o.i; }
};

template <typename DataType>
[[nodiscard]] uint32_t ChunkedEqualEnd(const DataType* const* chunks,
                                       uint32_t start,
                                       uint32_t range_end,
                                       const DataType& val) {
  return GallopingPartitionPoint(
             ChunkedIter<DataType>{chunks, start},
             ChunkedIter<DataType>{chunks, range_end},
             [val](const DataType& v) { return std::equal_to<>()(v, val); })
      .i;
}

template <typename N>
[[nodiscard]] PERFETTO_ALWAYS_INLINE uint32_t
ChunkedStorageIndex(uint32_t chunk, uint32_t off, const GatherSource* sources) {
  if constexpr (std::is_same_v<N, NonNull>) {
    base::ignore_result(chunk, sources);
    return off;
  } else {
    const GatherSource& s = sources[chunk];
    if (!s.validity->is_set(off)) {
      return std::numeric_limits<uint32_t>::max();
    }
    return s.sparse ? s.validity->CountSetBitsBefore(off) : off;
  }
}

template <typename T, typename N, typename Resolved>
PERFETTO_NO_INLINE std::pair<const uint32_t*, const uint32_t*> IndexEqualRange(
    const uint32_t* begin,
    const uint32_t* end,
    const Resolved& target,
    const GatherSource* sources,
    const StringPool* string_pool) {
  using DataType = typename T::cpp_type;
  auto* lb = LowerBound<kCheapCompare<T>>(
      begin, end, target, [&](uint32_t idx, const Resolved&) {
        uint32_t c = idx >> kChunkBits;
        uint32_t si = ChunkedStorageIndex<N>(c, idx & kChunkMask, sources);
        if (si == std::numeric_limits<uint32_t>::max())
          return true;
        const auto* data = static_cast<const DataType*>(sources[c].data);
        if constexpr (std::is_same_v<T, String>) {
          return string_pool->Get(data[si]) < target;
        } else {
          return data[si] < target;
        }
      });
  auto* ub = GallopingPartitionPoint(lb, end, [&](uint32_t idx) {
    uint32_t c = idx >> kChunkBits;
    uint32_t si = ChunkedStorageIndex<N>(c, idx & kChunkMask, sources);
    if (si == std::numeric_limits<uint32_t>::max())
      return false;
    const auto* data = static_cast<const DataType*>(sources[c].data);
    if constexpr (std::is_same_v<T, String>) {
      return !(target < string_pool->Get(data[si]));
    } else {
      return !(target < data[si]);
    }
  });
  return {lb, ub};
}

template <typename T, typename N>
[[nodiscard]] bool IndexedFilterInBinarySearch(
    const CastFilterValueListResult& cast_result,
    base::Span<const uint32_t> index,
    const GatherSource* sources,
    const StringPool* string_pool,
    base::Span<uint32_t>& dest) {
  using VL =
      StorageType::VariantTypeAtIndex<T, CastFilterValueListResult::ValueList>;
  const VL& vl = base::unchecked_get<VL>(cast_result.value_list);
  if (vl.empty() || vl.size() > kFilterInIndexedBinarySearchThreshold) {
    return false;
  }
  uint32_t* write = dest.b;
  for (const auto& cmp_val : vl) {
    std::pair<const uint32_t*, const uint32_t*> range;
    if constexpr (std::is_same_v<T, String>) {
      auto target = string_pool->Get(cmp_val);
      range =
          IndexEqualRange<T, N>(index.b, index.e, target, sources, string_pool);
    } else {
      range = IndexEqualRange<T, N>(index.b, index.e, cmp_val, sources,
                                    string_pool);
    }
    auto n = static_cast<size_t>(range.second - range.first);
    memcpy(write, range.first, n * sizeof(uint32_t));
    write += n;
  }
  dest.e = write;
  SortByKey(dest.b, dest.e, [](uint32_t row) { return row; });
  return true;
}

template <typename T, typename N>
void FilterInRangeScan(const CastFilterValueListResult& cast_result,
                       Range range,
                       const GatherSource* sources,
                       base::Span<uint32_t>& dest) {
  using HM =
      StorageType::VariantTypeAtIndex<T,
                                      CastFilterValueListResult::ValueHashMap>;
  const auto& hm = base::unchecked_get<HM>(cast_result.hash_map);
  uint32_t* write = dest.b;
  for (uint32_t i = range.b; i < range.e; ++i) {
    uint32_t c = i >> kChunkBits;
    uint32_t si = ChunkedStorageIndex<N>(c, i & kChunkMask, sources);
    if (si == std::numeric_limits<uint32_t>::max()) {
      continue;
    }
    if constexpr (std::is_same_v<T, Id>) {
      if (hm.Find(CastFilterValueResult::Id{i}) != nullptr) {
        *write++ = i;
      }
    } else {
      const auto* data =
          static_cast<const typename T::cpp_type*>(sources[c].data);
      if (hm.Find(data[si]) != nullptr) {
        *write++ = i;
      }
    }
  }
  dest.e = write;
}

template <typename DataType>
auto SortedLowerBoundComparator(const StringPool* string_pool) {
  if constexpr (std::is_same_v<DataType, StringPool::Id>) {
    return comparators::StringComparator<Lt>{string_pool};
  } else {
    base::ignore_result(string_pool);
    return std::less<>();
  }
}

template <typename DataType>
auto SortedUpperBoundComparator(const StringPool* string_pool) {
  if constexpr (std::is_same_v<DataType, StringPool::Id>) {
    return comparators::StringLessInvert{string_pool};
  } else {
    base::ignore_result(string_pool);
    return std::less<>();
  }
}

// The first row of `range` where `val` belongs: lower bound (`!kUpper`, first
// row >= val) or upper bound (`kUpper`, first row > val).
template <bool kUpper, typename DataType, typename ValueType>
[[nodiscard]] PERFETTO_NO_INLINE uint32_t
SortedBound(const DataType* const* chunks,
            ValueType val,
            const StringPool* string_pool,
            Range range) {
  ChunkedIter<DataType> first{chunks, range.b};
  ChunkedIter<DataType> last{chunks, range.e};
  if constexpr (kUpper) {
    return UpperBound<kCheapCompare<DataType>>(
               first, last, val,
               SortedUpperBoundComparator<DataType>(string_pool))
        .i;
  } else {
    return LowerBound<kCheapCompare<DataType>>(
               first, last, val,
               SortedLowerBoundComparator<DataType>(string_pool))
        .i;
  }
}

// Narrows `range` to the rows whose value equals `val`, in a column sorted
// ascending.
template <typename DataType, typename ValueType>
PERFETTO_NO_INLINE void SortedEqualRange(const DataType* const* chunks,
                                         ValueType val,
                                         const StringPool* string_pool,
                                         Range& range) {
  if (range.b >= range.e) {
    return;
  }
  DataType cmp_value;
  if constexpr (std::is_same_v<DataType, StringPool::Id>) {
    std::optional<StringPool::Id> id =
        string_pool->GetId(base::StringView(val));
    if (!id) {
      range.e = range.b;
      return;
    }
    cmp_value = *id;
  } else {
    cmp_value = val;
  }
  uint32_t eq_start =
      SortedBound</*kUpper=*/false>(chunks, val, string_pool, range);
  // Equal rows are usually few, so search from the first of them outwards.
  range.b = eq_start;
  range.e = ChunkedEqualEnd(chunks, eq_start, range.e, cmp_value);
}

Range SearchId(RangeOp op, uint32_t id, Range range) {
  switch (op.index()) {
    case RangeOp::GetTypeIndex<Eq>():
      IdEqualRange(id, range);
      return range;
    case RangeOp::GetTypeIndex<Lt>():
      IdBound(id, /*begin=*/false, range);
      return range;
    case RangeOp::GetTypeIndex<Le>():
      IdBound(id + 1, /*begin=*/false, range);
      return range;
    case RangeOp::GetTypeIndex<Gt>():
      IdBound(id + 1, /*begin=*/true, range);
      return range;
    case RangeOp::GetTypeIndex<Ge>():
      IdBound(id, /*begin=*/true, range);
      return range;
    default:
      PERFETTO_FATAL("Unsupported search operator");
  }
}

template <typename T>
Range SearchSortedOf(const SortedColumn& column,
                     RangeOp op,
                     const CastFilterValueResult::Value& value,
                     Range range) {
  using M = StorageType::VariantTypeAtIndex<T, CastFilterValueResult::Value>;
  const auto* const* chunks =
      reinterpret_cast<const typename T::cpp_type* const*>(column.chunks);
  M val = base::unchecked_get<M>(value);
  switch (op.index()) {
    case RangeOp::GetTypeIndex<Eq>():
      SortedEqualRange(chunks, val, column.pool, range);
      return range;
    case RangeOp::GetTypeIndex<Lt>():
      range.e = SortedBound<false>(chunks, val, column.pool, range);
      return range;
    case RangeOp::GetTypeIndex<Le>():
      range.e = SortedBound<true>(chunks, val, column.pool, range);
      return range;
    case RangeOp::GetTypeIndex<Gt>():
      range.b = SortedBound<true>(chunks, val, column.pool, range);
      return range;
    case RangeOp::GetTypeIndex<Ge>():
      range.b = SortedBound<false>(chunks, val, column.pool, range);
      return range;
    default:
      PERFETTO_FATAL("Unsupported search operator");
  }
}

template <typename T, typename N>
base::Span<const uint32_t> SearchIndexEqualOf(
    const IndexColumn& column,
    const CastFilterValueResult::Value& value,
    base::Span<const uint32_t> entries) {
  using M = StorageType::VariantTypeAtIndex<T, CastFilterValueResult::Value>;
  auto [b, e] =
      IndexEqualRange<T, N>(entries.b, entries.e, base::unchecked_get<M>(value),
                            column.sources, column.pool);
  return {b, e};
}

template <typename T>
base::Span<const uint32_t> SearchIndexEqualOf(
    const IndexColumn& column,
    const CastFilterValueResult::Value& value,
    base::Span<const uint32_t> entries) {
  switch (column.nullability.index()) {
    case Nullability::GetTypeIndex<NonNull>():
      return SearchIndexEqualOf<T, NonNull>(column, value, entries);
    case Nullability::GetTypeIndex<Nullable>():
      return SearchIndexEqualOf<T, Nullable>(column, value, entries);
    default:
      PERFETTO_FATAL("Unsupported nullability");
  }
}

template <typename T, typename N>
uint32_t* SearchIndexInOf(const IndexColumn& column,
                          const CastFilterValueListResult& list,
                          base::Span<const uint32_t> entries,
                          uint32_t row_count,
                          uint32_t* out) {
  base::Span<uint32_t> dest(out, out + entries.size());
  if (IndexedFilterInBinarySearch<T, N>(list, entries, column.sources,
                                        column.pool, dest)) {
    return dest.e;
  }
  if (entries.size() == row_count) {
    FilterInRangeScan<T, N>(list, Range{0, row_count}, column.sources, dest);
    return dest.e;
  }
  using HM =
      StorageType::VariantTypeAtIndex<T,
                                      CastFilterValueListResult::ValueHashMap>;
  const auto& hm = base::unchecked_get<HM>(list.hash_map);
  uint32_t* write = out;
  for (const uint32_t* it = entries.b; it != entries.e; ++it) {
    uint32_t c = *it >> kChunkBits;
    uint32_t si = ChunkedStorageIndex<N>(c, *it & kChunkMask, column.sources);
    if (si != std::numeric_limits<uint32_t>::max()) {
      const auto* data =
          static_cast<const typename T::cpp_type*>(column.sources[c].data);
      if (hm.Find(data[si]) != nullptr) {
        *write++ = *it;
      }
    }
  }
  SortByKey(out, write, [](uint32_t row) { return row; });
  return write;
}

template <typename T>
uint32_t* SearchIndexInOf(const IndexColumn& column,
                          const CastFilterValueListResult& list,
                          base::Span<const uint32_t> entries,
                          uint32_t row_count,
                          uint32_t* out) {
  switch (column.nullability.index()) {
    case Nullability::GetTypeIndex<NonNull>():
      return SearchIndexInOf<T, NonNull>(column, list, entries, row_count, out);
    case Nullability::GetTypeIndex<Nullable>():
      return SearchIndexInOf<T, Nullable>(column, list, entries, row_count,
                                          out);
    default:
      PERFETTO_FATAL("Unsupported nullability");
  }
}

}  // namespace

Range SearchSorted(const SortedColumn& column,
                   RangeOp op,
                   const CastFilterValueResult::Value& value,
                   Range range) {
  switch (column.type.index()) {
    case StorageType::GetTypeIndex<Id>():
      // The executor casts values for an id column as for a Uint32.
      return SearchId(
          op,
          std::holds_alternative<uint32_t>(value)
              ? base::unchecked_get<uint32_t>(value)
              : base::unchecked_get<CastFilterValueResult::Id>(value).value,
          range);
    case StorageType::GetTypeIndex<Uint32>():
      return SearchSortedOf<Uint32>(column, op, value, range);
    case StorageType::GetTypeIndex<Int32>():
      return SearchSortedOf<Int32>(column, op, value, range);
    case StorageType::GetTypeIndex<Int64>():
      return SearchSortedOf<Int64>(column, op, value, range);
    case StorageType::GetTypeIndex<Double>():
      return SearchSortedOf<Double>(column, op, value, range);
    case StorageType::GetTypeIndex<String>():
      return SearchSortedOf<String>(column, op, value, range);
    default:
      PERFETTO_FATAL("Unsupported storage type");
  }
}

base::Span<const uint32_t> SearchIndexEqual(
    const IndexColumn& column,
    const CastFilterValueResult::Value& value,
    base::Span<const uint32_t> entries) {
  switch (column.type.index()) {
    case StorageType::GetTypeIndex<Uint32>():
      return SearchIndexEqualOf<Uint32>(column, value, entries);
    case StorageType::GetTypeIndex<Int32>():
      return SearchIndexEqualOf<Int32>(column, value, entries);
    case StorageType::GetTypeIndex<Int64>():
      return SearchIndexEqualOf<Int64>(column, value, entries);
    case StorageType::GetTypeIndex<Double>():
      return SearchIndexEqualOf<Double>(column, value, entries);
    case StorageType::GetTypeIndex<String>():
      return SearchIndexEqualOf<String>(column, value, entries);
    default:
      PERFETTO_FATAL("Unsupported storage type");
  }
}

uint32_t* SearchIndexIn(const IndexColumn& column,
                        const CastFilterValueListResult& list,
                        base::Span<const uint32_t> entries,
                        uint32_t row_count,
                        uint32_t* out) {
  switch (column.type.index()) {
    case StorageType::GetTypeIndex<Uint32>():
      return SearchIndexInOf<Uint32>(column, list, entries, row_count, out);
    case StorageType::GetTypeIndex<Int32>():
      return SearchIndexInOf<Int32>(column, list, entries, row_count, out);
    case StorageType::GetTypeIndex<Int64>():
      return SearchIndexInOf<Int64>(column, list, entries, row_count, out);
    case StorageType::GetTypeIndex<Double>():
      return SearchIndexInOf<Double>(column, list, entries, row_count, out);
    case StorageType::GetTypeIndex<String>():
      return SearchIndexInOf<String>(column, list, entries, row_count, out);
    default:
      PERFETTO_FATAL("Unsupported storage type");
  }
}

namespace {

struct GlobComparator {
  bool operator()(StringPool::Id lhs, const util::GlobMatcher& m) const {
    return m.Matches(pool->Get(lhs));
  }
  const StringPool* pool;
};

struct BitVectorComparator {
  bool operator()(StringPool::Id lhs, const BitVector& m) const {
    return m.is_set(lhs.raw_id());
  }
};

struct RegexComparator {
  bool operator()(StringPool::Id lhs, const base::Regex& r) const {
    return r.PartialMatch(pool->Get(lhs));
  }
  const StringPool* pool;
};

}  // namespace

uint32_t MatchSmallStrings(const util::GlobMatcher& matcher,
                           const StringPool& pool,
                           BitVector* matches) {
  uint32_t ids = pool.MaxSmallStringId().raw_id() + 1;
  *matches = BitVector::CreateWithSize(ids);
  uint32_t below = 0;
  for (auto it = pool.CreateSmallStringIterator(); it; ++it) {
    uint32_t raw = it.StringId().raw_id();
    // Strings interned since `ids` was read are matched one at a time.
    if (raw >= ids) {
      break;
    }
    if (matcher.Matches(it.StringView())) {
      matches->set(raw);
    }
    below = raw + 1;
  }
  return below;
}

uint32_t* StringFilterGlob(const StringPool* string_pool,
                           const StringPool::Id* data,
                           const char* pattern,
                           const uint32_t* begin,
                           const uint32_t* end,
                           uint32_t* output) {
  auto matcher = util::GlobMatcher::FromPattern(pattern);

  // If glob pattern doesn't involve any special characters, use equality.
  if (matcher.IsEquality()) {
    std::optional<StringPool::Id> id =
        string_pool->GetId(base::StringView(pattern));
    if (!id) {
      return output;
    }
    const uint32_t* o_read = output;
    uint32_t* o_write = output;
    uint32_t id_raw = id->raw_id();
    for (const uint32_t* it = begin; it != end; ++it, ++o_read) {
      if (data[*it].raw_id() == id_raw) {
        *o_write++ = *o_read;
      }
    }
    return o_write;
  }

  // For very big string pools (or small ranges) or pools with large
  // strings run a standard glob function.
  if (size_t(end - begin) < string_pool->size() ||
      string_pool->HasLargeString()) {
    return Filter(data, begin, end, output, matcher,
                  GlobComparator{string_pool});
  }

  PERFETTO_DCHECK(!string_pool->HasLargeString());
  BitVector matches;
  MatchSmallStrings(matcher, *string_pool, &matches);

  return Filter(data, begin, end, output, matches, BitVectorComparator{});
}

uint32_t* StringFilterRegex(const StringPool* string_pool,
                            const StringPool::Id* data,
                            const base::Regex& regex,
                            const uint32_t* begin,
                            const uint32_t* end,
                            uint32_t* output) {
  return Filter(data, begin, end, output, regex, RegexComparator{string_pool});
}

void SetIdSortedEqualRange(const uint32_t* const* chunks,
                           uint32_t val,
                           Range& range) {
  uint32_t cur = std::clamp(val, range.b, range.e);
  range.b = cur;
  range.e = ChunkedEqualEnd(chunks, cur, range.e, val);
}

}  // namespace perfetto::trace_processor::core::filter
