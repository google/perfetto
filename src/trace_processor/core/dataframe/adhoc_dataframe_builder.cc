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

#include "src/trace_processor/core/dataframe/adhoc_dataframe_builder.h"

#include <algorithm>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/status_macros.h"
#include "perfetto/ext/base/status_or.h"
#include "perfetto/ext/base/variant.h"
#include "src/trace_processor/containers/null_term_string_view.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/core/dataframe/types.h"
#include "src/trace_processor/core/util/bit_vector.h"

namespace perfetto::trace_processor::core::dataframe {
namespace {

template <typename T>
bool IsRangeFullyRepresentableByType(int64_t min, int64_t max) {
  // The <= for max is intentional because we're checking representability
  // of min/max, not looping or similar.
  PERFETTO_DCHECK(min <= max);
  return min >= std::numeric_limits<T>::min() &&
         max <= std::numeric_limits<T>::max();
}

template <typename T>
PERFETTO_NO_INLINE internal::ChunkedStorage<T> DowncastFromInt64(
    const Storage::Int64& data,
    uint32_t row_count) {
  internal::ChunkedStorage<T> res;
  uint32_t remaining = row_count;
  for (uint32_t c = 0; c < data.chunk_count(); ++c) {
    uint32_t len = std::min(kChunkSize, remaining);
    res.ResizeChunk(c, len);
    const int64_t* src = data.chunk_data(c);
    T* dst = res.chunk_data(c);
    for (uint32_t i = 0; i < len; ++i) {
      PERFETTO_DCHECK(IsRangeFullyRepresentableByType<T>(src[i], src[i]));
      dst[i] = static_cast<T>(src[i]);
    }
    remaining -= len;
  }
  return res;
}

}  // namespace

AdhocDataframeBuilder::AdhocDataframeBuilder(std::vector<std::string> names,
                                             StringPool* pool,
                                             const Options& options)
    : string_pool_(pool),
      did_declare_types_(!options.types.empty()),
      emit_auto_id_(options.emit_auto_id),
      analyze_(options.analyze) {
  PERFETTO_DCHECK(options.types.empty() ||
                  options.types.size() == names.size());
  for (uint32_t i = 0; i < names.size(); ++i) {
    ColumnState state;
    if (!options.types.empty()) {
      switch (options.types[i]) {
        case ColumnType::kInt64:
          state.storage = Storage{Storage::Int64{}};
          break;
        case ColumnType::kDouble:
          state.storage = Storage{Storage::Double{}};
          break;
        case ColumnType::kString:
          state.storage = Storage{Storage::String{}};
          break;
      }
    }
    column_states_.emplace_back(std::move(state));
  }
  for (auto& name : names) {
    column_names_.emplace_back(std::move(name));
  }
}

void AdhocDataframeBuilder::AddPlaceholderValue(uint32_t col, uint32_t count) {
  auto& state = column_states_[col];
  if (state.storage) {
    if (state.storage->type().Is<Int64>()) {
      state.storage->unchecked_get<Int64>().Fill(state.row_count, 0, count);
    } else if (state.storage->type().Is<Double>()) {
      state.storage->unchecked_get<Double>().Fill(state.row_count, 0.0, count);
    } else if (state.storage->type().Is<String>()) {
      state.storage->unchecked_get<String>().Fill(
          state.row_count, StringPool::Id::Null(), count);
    }
  }
  state.row_count += count;
}

base::StatusOr<std::vector<AdhocDataframeBuilder::RawColumn>>
AdhocDataframeBuilder::BuildRaw() && {
  RETURN_IF_ERROR(current_status_);

  std::vector<RawColumn> raw_columns;
  raw_columns.reserve(column_states_.size());
  for (uint32_t i = 0; i < column_states_.size(); ++i) {
    auto& state = column_states_[i];
    RawColumn rc;
    rc.name = std::move(column_names_[i]);
    rc.storage = std::move(state.storage);
    if (state.null_overlay) {
      rc.null_bv = std::move(*state.null_overlay);
    }
    rc.row_count = state.row_count;
    raw_columns.push_back(std::move(rc));
  }
  return std::move(raw_columns);
}

base::StatusOr<Dataframe> AdhocDataframeBuilder::Build() && {
  uint64_t row_count = std::numeric_limits<uint64_t>::max();
  RETURN_IF_ERROR(current_status_);
  std::vector<std::shared_ptr<Column>> columns;
  for (uint32_t i = 0; i < column_names_.size(); ++i) {
    auto& state = column_states_[i];
    uint32_t current_row_count = state.row_count;
    NullStorage null_storage =
        state.null_overlay
            ? NullStorage{NullStorage::Nullable{std::move(*state.null_overlay)}}
            : NullStorage{NullStorage::NonNull{}};
    bool is_nullable = null_storage.nullability().Is<Nullable>();
    Nullability nullability = null_storage.nullability();
    std::shared_ptr<Column> col;
    if (!state.storage) {
      Storage::Uint32 empty;
      if (current_row_count > 0) {
        empty.ResizeChunk((current_row_count - 1) >> kChunkBits, 0);
      }
      col = std::make_shared<Column>(Column{
          StorageType{Uint32{}},
          nullability,
          Unsorted{},
          HasDuplicates{},
          SpecializedStorage{},
          0,
          0,
          MakeChunkedColumnStore(Storage{std::move(empty)},
                                 std::move(null_storage), current_row_count,
                                 /*compact_sparse=*/false,
                                 /*all_null_sparse=*/true),
      });
    } else if (!analyze_) {
      StorageType col_type = state.storage->type();
      col = std::make_shared<Column>(Column{
          col_type,
          nullability,
          Unsorted{},
          HasDuplicates{},
          SpecializedStorage{},
          0,
          0,
          MakeChunkedColumnStore(std::move(*state.storage),
                                 std::move(null_storage), current_row_count,
                                 /*compact_sparse=*/true,
                                 /*all_null_sparse=*/false),
      });
    } else if (state.storage->type().Is<Int64>()) {
      auto& data = state.storage->unchecked_get<Int64>();
      duplicate_bit_vector_.clear();

      IntegerColumnSummary summary;
      summary.is_id_sorted = current_row_count == 0 || data[0] == 0;
      summary.is_setid_sorted = current_row_count == 0 || data[0] == 0;
      summary.is_sorted = true;
      summary.min = current_row_count == 0 ? 0 : data[0];
      summary.max = current_row_count == 0 ? 0 : data[0];
      summary.has_duplicates = current_row_count == 0
                                   ? false
                                   : CheckDuplicate(data[0], current_row_count);
      summary.is_nullable = is_nullable;
      for (uint32_t j = 1; j < current_row_count; ++j) {
        int64_t v = data[j];
        summary.is_id_sorted = summary.is_id_sorted && (v == j);
        summary.is_setid_sorted =
            summary.is_setid_sorted && (v == data[j - 1] || v == j);
        summary.is_sorted = summary.is_sorted && data[j - 1] <= v;
        summary.min = std::min(summary.min, v);
        summary.max = std::max(summary.max, v);
        summary.has_duplicates =
            summary.has_duplicates || CheckDuplicate(v, current_row_count);
      }
      Storage integer =
          CreateIntegerStorage(std::move(data), current_row_count, summary);
      StorageType col_type = integer.type();
      SpecializedStorage specialized_storage =
          GetSpecializedStorage(integer, current_row_count, summary);
      col = std::make_shared<Column>(Column{
          col_type,
          nullability,
          GetIntegerSortStateFromProperties(summary),
          summary.is_nullable || summary.has_duplicates
              ? DuplicateState{HasDuplicates{}}
              : DuplicateState{NoDuplicates{}},
          std::move(specialized_storage),
          0,
          0,
          MakeChunkedColumnStore(std::move(integer), std::move(null_storage),
                                 current_row_count,
                                 /*compact_sparse=*/true,
                                 /*all_null_sparse=*/false),
      });
    } else if (state.storage->type().Is<Double>()) {
      auto& data = state.storage->unchecked_get<Double>();
      bool is_sorted = !is_nullable;
      for (uint32_t j = 1; is_sorted && j < current_row_count; ++j) {
        is_sorted = data[j - 1] <= data[j];
      }
      col = std::make_shared<Column>(Column{
          StorageType{Double{}},
          nullability,
          is_sorted ? SortState{Sorted{}} : SortState{Unsorted{}},
          HasDuplicates{},
          SpecializedStorage{},
          0,
          0,
          MakeChunkedColumnStore(std::move(*state.storage),
                                 std::move(null_storage), current_row_count,
                                 /*compact_sparse=*/true,
                                 /*all_null_sparse=*/false),
      });
    } else if (state.storage->type().Is<String>()) {
      auto& data = state.storage->unchecked_get<String>();
      bool is_sorted = !is_nullable;
      if (is_sorted && current_row_count > 0) {
        NullTermStringView prev = string_pool_->Get(data[0]);
        for (uint32_t j = 1; j < current_row_count; ++j) {
          NullTermStringView curr = string_pool_->Get(data[j]);
          is_sorted = is_sorted && prev <= curr;
          prev = curr;
        }
      }
      col = std::make_shared<Column>(Column{
          StorageType{String{}},
          nullability,
          is_sorted ? SortState{Sorted{}} : SortState{Unsorted{}},
          HasDuplicates{},
          SpecializedStorage{},
          0,
          0,
          MakeChunkedColumnStore(std::move(*state.storage),
                                 std::move(null_storage), current_row_count,
                                 /*compact_sparse=*/true,
                                 /*all_null_sparse=*/false),
      });
    } else {
      PERFETTO_FATAL("Unexpected storage type in column %u", i);
    }
    columns.emplace_back(std::move(col));
    if (row_count != std::numeric_limits<uint64_t>::max() &&
        current_row_count != row_count) {
      return base::ErrStatus(
          "Row count mismatch in column '%s'. Expected %" PRIu64 ", got %u.",
          column_names_[i].c_str(), row_count, current_row_count);
    }
    row_count = current_row_count;
  }
  if (row_count == std::numeric_limits<uint64_t>::max()) {
    row_count = 0;
  }
  // Create an implicit id column for acting as a primary key even if there
  // are no other id columns. Skipped when callers opt out (e.g. consumers
  // that supply their own primary key).
  if (emit_auto_id_) {
    column_names_.emplace_back(kAutoIdColumnName);
    columns.emplace_back(std::make_shared<Column>(Column{
        StorageType{Id{}},
        Nullability{NonNull{}},
        IdSorted{},
        NoDuplicates{},
        SpecializedStorage{},
        0,
        0,
        MakeChunkedColumnStore(
            Storage{Storage::Id{static_cast<uint32_t>(row_count)}},
            NullStorage::NonNull{}, static_cast<uint32_t>(row_count),
            /*compact_sparse=*/false, /*all_null_sparse=*/false),
    }));
  }
  Dataframe dataframe =
      Dataframe::FromColumns(std::move(column_names_), std::move(columns),
                             static_cast<uint32_t>(row_count), string_pool_);
  if (analyze_) {
    dataframe.Finalize();
  } else {
    dataframe.FinalizeWithoutStatistics();
  }
  return std::move(dataframe);
}

Storage AdhocDataframeBuilder::CreateIntegerStorage(
    Storage::Int64 data,
    uint32_t row_count,
    const IntegerColumnSummary& summary) {
  // TODO(lalitm): `!summary.is_nullable` is an unnecesarily strong condition
  // but we impose it as query planning assumes that id columns never have an
  // index added to them.
  if (summary.is_id_sorted && !summary.is_nullable) {
    return Storage{Storage::Id{row_count}};
  }
  if (IsRangeFullyRepresentableByType<uint32_t>(summary.min, summary.max)) {
    return Storage{DowncastFromInt64<uint32_t>(data, row_count)};
  }
  if (IsRangeFullyRepresentableByType<int32_t>(summary.min, summary.max)) {
    return Storage{DowncastFromInt64<int32_t>(data, row_count)};
  }
  return Storage{std::move(data)};
}

SortState AdhocDataframeBuilder::GetIntegerSortStateFromProperties(
    const IntegerColumnSummary& summary) {
  if (summary.is_nullable) {
    return SortState{Unsorted{}};
  }
  if (summary.is_id_sorted) {
    PERFETTO_DCHECK(summary.is_setid_sorted);
    PERFETTO_DCHECK(summary.is_sorted);
    return SortState{IdSorted{}};
  }
  if (summary.is_setid_sorted) {
    PERFETTO_DCHECK(summary.is_sorted);
    return SortState{SetIdSorted{}};
  }
  if (summary.is_sorted) {
    return SortState{Sorted{}};
  }
  return SortState{Unsorted{}};
}

SpecializedStorage AdhocDataframeBuilder::GetSpecializedStorage(
    const Storage& storage,
    uint32_t row_count,
    const IntegerColumnSummary& summary) {
  // If we're already sorted or setid_sorted, we don't need specialized
  // storage.
  if (summary.is_id_sorted || summary.is_setid_sorted) {
    return SpecializedStorage{};
  }

  // Check if we meet the hard conditions for small value eq.
  if (storage.type().Is<Uint32>() && summary.is_sorted &&
      !summary.is_nullable && !summary.has_duplicates) {
    const auto& vec = storage.unchecked_get<Uint32>();

    // For memory reasons, we only use small value eq if the ratio between
    // the maximum value and the number of values is "small enough".
    if (static_cast<uint32_t>(summary.max) < 16 * row_count) {
      return BuildSmallValueEq(vec, row_count);
    }
  }
  // Otherwise, we cannot use specialized storage.
  return SpecializedStorage{};
}

SpecializedStorage::SmallValueEq AdhocDataframeBuilder::BuildSmallValueEq(
    const Storage::Uint32& data,
    uint32_t row_count) {
  uint32_t max_val = row_count == 0 ? 0 : data[row_count - 1] + 1;
  SpecializedStorage::SmallValueEq offset_bv{
      core::BitVector::CreateWithSize(max_val, false),
      {},
  };
  for (uint32_t c = 0; c < data.chunk_count(); ++c) {
    const uint32_t* ptr = data.chunk_data(c);
    uint32_t len = std::min(kChunkSize, row_count - (c << kChunkBits));
    for (uint32_t i = 0; i < len; ++i) {
      offset_bv.bit_vector.set(ptr[i]);
    }
  }
  offset_bv.prefix_popcount = offset_bv.bit_vector.PrefixPopcount();
  return offset_bv;
}

void AdhocDataframeBuilder::EnsureNullOverlayExists(ColumnState& state) {
  state.null_overlay =
      internal::ChunkedBits::CreateWithSize(state.row_count, true);
}

const char* AdhocDataframeBuilder::ToString(
    const std::optional<Storage>& storage) {
  if (!storage) {
    return "NULL";
  }
  if (storage->type().Is<Int64>()) {
    return "LONG";
  }
  if (storage->type().Is<Double>()) {
    return "DOUBLE";
  }
  if (storage->type().Is<String>()) {
    return "STRING";
  }
  PERFETTO_FATAL("Unexpected storage type.");
}

}  // namespace perfetto::trace_processor::core::dataframe
