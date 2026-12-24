/*
 * Copyright (C) 2025 The Android Open Source Project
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

#include "src/trace_processor/core/dataframe/dataframe.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_macros.h"
#include "perfetto/ext/base/status_or.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/core/dataframe/types.h"
#include "src/trace_processor/core/util/ops.h"

namespace perfetto::trace_processor::core::dataframe {
namespace {

// Estimates the distinct-value count of a finalized column, or 0 if unknown.
// Only computed for HasDuplicates columns: unique columns select at most one
// row regardless, and the planner already handles them exactly.
uint32_t EstimateDistinct(base::FlatHashMapV2<int64_t, uint32_t>& counts,
                          const Column& c) {
  if (!c.duplicate_state.Is<HasDuplicates>()) {
    return 0;
  }
  switch (c.storage.type().index()) {
    case StorageType::GetTypeIndex<Uint32>(): {
      const auto& v = c.storage.unchecked_get<Uint32>();
      return core::ops::EstimateDistinctCount(&counts, v.typed_chunks(),
                                              v.chunk_sizes(), v.chunk_count(),
                                              v.size());
    }
    case StorageType::GetTypeIndex<Int32>(): {
      const auto& v = c.storage.unchecked_get<Int32>();
      return core::ops::EstimateDistinctCount(&counts, v.typed_chunks(),
                                              v.chunk_sizes(), v.chunk_count(),
                                              v.size());
    }
    case StorageType::GetTypeIndex<Int64>(): {
      const auto& v = c.storage.unchecked_get<Int64>();
      return core::ops::EstimateDistinctCount(&counts, v.typed_chunks(),
                                              v.chunk_sizes(), v.chunk_count(),
                                              v.size());
    }
    case StorageType::GetTypeIndex<String>(): {
      const auto& v = c.storage.unchecked_get<String>();
      return core::ops::EstimateDistinctCount(&counts, v.typed_chunks(),
                                              v.chunk_sizes(), v.chunk_count(),
                                              v.size());
    }
    case StorageType::GetTypeIndex<Double>():
    case StorageType::GetTypeIndex<Id>():
      return 0;
    default:
      PERFETTO_FATAL("Invalid storage type");
  }
}

}  // namespace

// static
std::vector<std::shared_ptr<Column>> Dataframe::CreateColumns(
    base::Span<const ColumnSpec> specs) {
  return CreateColumnVector(specs.data(), static_cast<uint32_t>(specs.size()));
}

// static
Dataframe Dataframe::FromColumns(std::vector<std::string> column_names,
                                 std::vector<std::shared_ptr<Column>> columns,
                                 uint32_t row_count,
                                 StringPool* string_pool) {
  return Dataframe(/*finalized=*/false, std::move(column_names),
                   std::move(columns), row_count, string_pool);
}

Dataframe::Dataframe(StringPool* string_pool,
                     uint32_t column_count,
                     const char* const* column_names,
                     const ColumnSpec* column_specs)
    : Dataframe(
          false,
          std::vector<std::string>(column_names, column_names + column_count),
          CreateColumnVector(column_specs, column_count),
          0,
          string_pool) {}

Dataframe::Dataframe(bool finalized,
                     std::vector<std::string> column_names,
                     std::vector<std::shared_ptr<Column>> columns,
                     uint32_t row_count,
                     StringPool* string_pool)
    : column_names_(std::move(column_names)),
      columns_(std::move(columns)),
      row_count_(row_count),
      string_pool_(string_pool) {
  column_ptrs_.reserve(columns_.size());
  for (const auto& col : columns_) {
    column_ptrs_.emplace_back(col.get());
  }
  if (finalized) {
    Finalize();
  }
}

Dataframe& Dataframe::operator=(Dataframe&& other) noexcept {
  if (this == &other) {
    return *this;
  }
  const uint64_t previous_mutations = mutations();
  column_names_ = std::move(other.column_names_);
  columns_ = std::move(other.columns_);
  column_ptrs_ = std::move(other.column_ptrs_);
  indexes_ = std::move(other.indexes_);
  row_count_ = other.row_count_;
  string_pool_ = other.string_pool_;
  non_column_mutations_ = previous_mutations + 1;
  finalized_ = other.finalized_;
  ++replacement_generation_;
  return *this;
}

Dataframe& Dataframe::operator=(const Dataframe& other) {
  if (this != &other) {
    *this = Dataframe(other);
  }
  return *this;
}

void Dataframe::Clear() {
  PERFETTO_DCHECK(!finalized_);
  for (const auto& c : columns_) {
    switch (c->storage.type().index()) {
      case StorageType::GetTypeIndex<Uint32>():
        c->storage.unchecked_get<Uint32>().clear();
        break;
      case StorageType::GetTypeIndex<Int32>():
        c->storage.unchecked_get<Int32>().clear();
        break;
      case StorageType::GetTypeIndex<Int64>():
        c->storage.unchecked_get<Int64>().clear();
        break;
      case StorageType::GetTypeIndex<Double>():
        c->storage.unchecked_get<Double>().clear();
        break;
      case StorageType::GetTypeIndex<String>():
        c->storage.unchecked_get<String>().clear();
        break;
      case StorageType::GetTypeIndex<Id>():
        c->storage.unchecked_get<Id>().size = 0;
        break;
      default:
        PERFETTO_FATAL("Invalid storage type");
    }
    if (c->null_storage.nullability().Is<Nullable>()) {
      c->null_storage.unchecked_get<Nullable>().bit_vector.clear();
    }
  }
  row_count_ = 0;
  row_capacity_ = 0;
  ++non_column_mutations_;
}

Dataframe Dataframe::AddIndex(Index index) const {
  PERFETTO_CHECK(finalized_);
  Dataframe result(*this);
  result.indexes_.emplace_back(std::move(index));
  ++result.non_column_mutations_;
  return result;
}

Dataframe Dataframe::RemoveIndexAt(uint32_t pos) const {
  PERFETTO_CHECK(finalized_);
  Dataframe result(*this);
  result.indexes_.erase(result.indexes_.begin() +
                        static_cast<std::ptrdiff_t>(pos));
  ++result.non_column_mutations_;
  return result;
}

namespace {

template <typename Fn>
void VisitChunkedStorage(Storage& storage, Fn&& fn) {
  switch (storage.type().index()) {
    case StorageType::GetTypeIndex<Uint32>():
      fn(storage.unchecked_get<Uint32>());
      break;
    case StorageType::GetTypeIndex<Int32>():
      fn(storage.unchecked_get<Int32>());
      break;
    case StorageType::GetTypeIndex<Int64>():
      fn(storage.unchecked_get<Int64>());
      break;
    case StorageType::GetTypeIndex<Double>():
      fn(storage.unchecked_get<Double>());
      break;
    case StorageType::GetTypeIndex<String>():
      fn(storage.unchecked_get<String>());
      break;
    case StorageType::GetTypeIndex<Id>():
      break;
    default:
      PERFETTO_FATAL("Invalid storage type");
  }
}

}  // namespace

void Dataframe::GrowRowCapacity() {
  uint32_t chunk = row_count_ >> kChunkBits;
  uint32_t offset = row_count_ & kChunkMask;
  if (offset == 0) {
    // Compact the just-finished full chunk for nullable columns when it is
    // sparse enough (< 50% non-null) for compaction to save meaningful memory.
    if (row_count_ > 0) {
      uint32_t prev_chunk = chunk - 1;
      for (const auto& c : columns_) {
        if (!c->null_storage.nullability().Is<Nullable>()) {
          continue;
        }
        auto& nulls = c->null_storage.unchecked_get<Nullable>();
        const BitVector& prev_bv = nulls.bit_vector.chunk(prev_chunk);
        if (prev_bv.CountSetBits() < internal::ChunkedBits::kSparseThreshold) {
          VisitChunkedStorage(c->storage, [&](auto& s) {
            s.CompactChunk(prev_chunk, prev_bv);
          });
          nulls.bit_vector.set_chunk_sparse(prev_chunk, true);
        }
      }
    }
    uint32_t cap = row_count_ == 0 ? 16u : kChunkSize;
    for (const auto& c : columns_) {
      VisitChunkedStorage(c->storage, [](auto& s) { s.StartDenseChunk(); });
      if (c->null_storage.nullability().Is<Nullable>()) {
        c->null_storage.unchecked_get<Nullable>().bit_vector.StartNewChunk();
      }
    }
    row_capacity_ = row_count_ + cap;
    return;
  }

  // Growing chunk 0 in place (16 -> 32 -> 64 -> 128 -> 256 -> 512 -> 1024 ->
  // 2048).
  uint32_t new_cap = std::min(kChunkSize, row_capacity_ * 2);
  for (const auto& c : columns_) {
    VisitChunkedStorage(c->storage,
                        [&](auto& s) { s.GrowFirstChunkTo(offset, new_cap); });
    if (c->null_storage.nullability().Is<Nullable>()) {
      c->null_storage.unchecked_get<Nullable>().bit_vector.GrowFirstChunkTo(
          offset, new_cap);
    }
  }
  row_capacity_ = new_cap;
}

void Dataframe::Finalize() {
  FinalizeColumns(/*estimate_distinct=*/true);
}

void Dataframe::FinalizeWithoutStatistics() {
  FinalizeColumns(/*estimate_distinct=*/false);
}

void Dataframe::FinalizeColumns(bool estimate_distinct) {
  if (finalized_) {
    return;
  }
  row_capacity_ = 0;
  finalized_ = true;
  // Reused across columns; Clear() keeps its capacity so it allocates at most
  // once for the whole dataframe.
  base::FlatHashMapV2<int64_t, uint32_t> distinct_counts;
  uint32_t tail_len =
      row_count_ > 0 ? (((row_count_ - 1) & kChunkMask) + 1) : 0;
  for (const auto& c : columns_) {
    VisitChunkedStorage(c->storage,
                        [tail_len](auto& s) { s.shrink_to_fit(tail_len); });
    if (c->null_storage.nullability().Is<Nullable>()) {
      c->null_storage.unchecked_get<Nullable>().bit_vector.shrink_to_fit();
    }
    if (estimate_distinct) {
      c->estimated_distinct = EstimateDistinct(distinct_counts, *c);
    }
  }
  // Bump the mutation counter so that any cursors with cached pointers
  // know to refresh them: shrink_to_fit() may have reallocated the internal
  // storage.
  ++non_column_mutations_;
}

dataframe::Dataframe Dataframe::CopyFinalized() const {
  PERFETTO_CHECK(finalized_);
  return *this;
}

DataframeSpec Dataframe::CreateSpec() const {
  DataframeSpec spec{column_names_, {}};
  spec.column_specs.reserve(columns_.size());
  for (const auto& c : columns_) {
    spec.column_specs.push_back({c->storage.type(),
                                 c->null_storage.nullability(), c->sort_state,
                                 c->duplicate_state});
  }
  return spec;
}

std::vector<std::shared_ptr<Column>> Dataframe::CreateColumnVector(
    const ColumnSpec* column_specs,
    uint32_t column_count) {
  auto make_storage = [](const ColumnSpec& spec) {
    switch (spec.type.index()) {
      case StorageType::GetTypeIndex<Id>():
        return Storage(Storage::Id{});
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
  };
  auto make_null_storage = [](const ColumnSpec& spec) {
    return spec.nullability.Is<NonNull>()
               ? NullStorage(NullStorage::NonNull{})
               : NullStorage(NullStorage::Nullable{});
  };
  std::vector<std::shared_ptr<Column>> columns;
  columns.reserve(column_count);
  for (uint32_t i = 0; i < column_count; ++i) {
    columns.emplace_back(std::make_shared<Column>(Column{
        make_storage(column_specs[i]),
        make_null_storage(column_specs[i]),
        column_specs[i].sort_state,
        column_specs[i].duplicate_state,
    }));
  }
  return columns;
}

}  // namespace perfetto::trace_processor::core::dataframe
