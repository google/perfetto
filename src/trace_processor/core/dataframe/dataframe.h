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

#ifndef SRC_TRACE_PROCESSOR_CORE_DATAFRAME_DATAFRAME_H_
#define SRC_TRACE_PROCESSOR_CORE_DATAFRAME_DATAFRAME_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_or.h"
#include "perfetto/public/compiler.h"
#include "src/trace_processor/containers/null_term_string_view.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/core/dataframe/types.h"
#include "src/trace_processor/core/util/bit_vector.h"

namespace perfetto::trace_processor::util {
class TraceBlobViewReader;
}  // namespace perfetto::trace_processor::util

namespace perfetto::trace_processor::core::dataframe {

// Callback for receiving cell values from Dataframe::GetCell.
struct CellCallback {
  void OnCell(int64_t);
  void OnCell(double);
  void OnCell(NullTermStringView);
  void OnCell(std::nullptr_t);
  void OnCell(uint32_t);
  void OnCell(int32_t);
};

// Dataframe is a columnar data structure for efficient querying and filtering
// of tabular data. It provides:
//
// - Type-specialized storage and filtering optimized for common trace data
//   patterns
// - Memory-efficient storage with support for specialized column types
//
// A finalized Dataframe is safe for concurrent reads from multiple threads as
// long as each thread uses its own cursor: TypedCursor and exec scans touch no
// shared mutable state. Mutating operations (Insert*, SetCell*, Clear,
// Finalize) are not thread-safe and must not race with reads.
class Dataframe {
 public:
  // Constructs a Dataframe with the specified column names and types.
  Dataframe(StringPool* string_pool,
            uint32_t column_count,
            const char* const* column_names,
            const ColumnSpec* column_specs,
            core::MemoryBudget* memory_budget = nullptr);

  // Creates a dataframe from a typed spec object.
  //
  // The spec specifies the column names and types of the dataframe.
  template <typename S>
  static Dataframe CreateFromTypedSpec(
      const S& spec,
      StringPool* pool,
      core::MemoryBudget* memory_budget = nullptr) {
    static_assert(S::kColumnCount > 0,
                  "Dataframe must have at least one column type");
    return Dataframe(pool, S::kColumnCount, spec.column_names.data(),
                     spec.column_specs.data(), memory_budget);
  }

  // Creates empty columns matching `specs`, for builders/deserializers.
  static std::vector<std::shared_ptr<Column>> CreateColumns(
      base::Span<const ColumnSpec> specs);

  // Constructs an unfinalized Dataframe from pre-populated `columns`.
  static Dataframe FromColumns(std::vector<std::string> column_names,
                               std::vector<std::shared_ptr<Column>> columns,
                               uint32_t row_count,
                               StringPool* string_pool);

  // Movable
  Dataframe(Dataframe&&) = default;
  // Assignment invalidates any current cursor iteration. Typed cursors can
  // start a new query after a replacement with the same schema.
  Dataframe& operator=(Dataframe&&) noexcept;

  // Adds a new row to the dataframe with the specified values.
  //
  // Note: This function does not check the types of the values against the
  // column types. It is the caller's responsibility to ensure that the types
  // match. If the types do not match, the behavior is undefined.
  //
  // Generally, this function is only safe to call if the dataframe was
  // constructed using the public Dataframe constructor and not in other ways.
  //
  // Note: this function cannot be called on a finalized dataframe.
  //       See `Finalize()` for more details.
  template <typename D, typename... Args>
  PERFETTO_ALWAYS_INLINE void InsertUnchecked(const D&, Args... ts) {
    static_assert(
        std::is_convertible_v<std::tuple<Args...>, typename D::mutate_types>,
        "Insert types do not match the column types");
    PERFETTO_DCHECK(!finalized_);
    InsertUncheckedInternal<D>(std::make_index_sequence<sizeof...(Args)>(),
                               ts...);
  }

  // The indexes added to the dataframe (see AddIndex).
  const std::vector<Index>& indexes() const { return indexes_; }

  // Given a typed spec, a column index and a row index, returns the value
  // stored in the dataframe at that position.
  //
  // Note: This function does not check the column type is compatible with the
  // specified spec. It is the caller's responsibility to ensure that the type
  // matches.
  //
  // Generally, this function is only safe to call if the dataframe was
  // constructed using the public Dataframe constructor and not in other ways.
  template <size_t column, typename D>
  PERFETTO_ALWAYS_INLINE auto GetCellUnchecked(const D&, uint32_t row) const {
    return GetCellUncheckedInternal<column, D>(row);
  }

  // Given a typed spec, a column index and a row index, returns the value
  // stored in the dataframe at that position.
  //
  // Note: This function does not check the column type is compatible with the
  // specified spec. It is the caller's responsibility to ensure that the type
  // matches.
  //
  // Generally, this function is only safe to call if the dataframe was
  // constructed using the public Dataframe constructor and not in other ways.
  //
  // Note: this function cannot be called on a finalized dataframe.
  //       See `Finalize()` for more details.
  template <size_t column, typename D>
  PERFETTO_ALWAYS_INLINE void SetCellUnchecked(
      const D&,
      uint32_t row,
      const typename D::template column_spec<column>::mutate_type& value) {
    SetCellUncheckedInternal<column, D>(row, value);
  }

  // Clears the dataframe, removing all rows and resetting the state.
  void Clear();

  // Returns a new dataframe identical to this one but with `index` appended
  // to its list of indexes.
  //
  // The original dataframe is unchanged. The returned dataframe shares
  // column storage and existing indexes with the original (via shared_ptr),
  // so the operation is cheap regardless of dataframe size.
  //
  // Note: indexes can only be added to a finalized dataframe; calling this
  // on a non-finalized dataframe will fail.
  [[nodiscard]] Dataframe AddIndex(Index index) const;

  // Returns a new dataframe identical to this one but with the index at
  // `pos` removed.
  //
  // The original dataframe is unchanged. The returned dataframe shares
  // column storage and remaining indexes with the original (via shared_ptr),
  // so the operation is cheap regardless of dataframe size.
  //
  // Note: indexes can only be removed from a finalized dataframe; calling
  // this on a non-finalized dataframe will fail.
  [[nodiscard]] Dataframe RemoveIndexAt(uint32_t pos) const;

  // Marks the dataframe as "finalized": a finalized dataframe cannot have any
  // more rows added to it (note this is different from being immutable as
  // indexes can be freely added and removed).
  //
  // If the dataframe is already finalized, this function does nothing.
  void Finalize();

  // As Finalize, but without estimating how many distinct values each column
  // holds, which only query planning uses. Cheaper, for a dataframe which is
  // only ever scanned.
  void FinalizeWithoutStatistics();

  // Makes a copy of the dataframe which has been finalized. Unfinalized
  // dataframes *cannot* be copied, so this function will assert if not
  // finalized.
  //
  // This is a shallow copy, meaning that the contents of columns and indexes
  // are not duplicated, but the dataframe itself is a new instance.
  dataframe::Dataframe CopyFinalized() const;

  // Creates a spec object for this dataframe.
  DataframeSpec CreateSpec() const;

  // Returns whether the dataframe has been finalized.
  bool finalized() const { return finalized_; }

  // Holds the strings of the dataframe's string columns.
  StringPool* string_pool() const { return string_pool_; }

  // Returns the column names of the dataframe.
  const std::vector<std::string>& column_names() const { return column_names_; }

  // Returns `column`'s values and which rows hold one, for reading them
  // without going through a cursor.
  const Column& column(uint32_t column) const { return *column_ptrs_[column]; }

  // Returns `column` with shared ownership, for readers that must outlive
  // the dataframe. On an unfinalized dataframe, callers must not read the
  // returned column across mutations to the dataframe.
  std::shared_ptr<const Column> shared_column(uint32_t column) const {
    return columns_[column];
  }
  // Returns the type of the values in `column`.
  StorageType column_type(uint32_t column) const {
    return column_ptrs_[column]->storage.type();
  }

  // Returns the number of rows in the dataframe.
  uint32_t row_count() const { return row_count_; }

  // Returns the number of columns in the dataframe.
  uint32_t column_count() const {
    return static_cast<uint32_t>(column_ptrs_.size());
  }

  // Returns a mutation stamp for cache invalidation. This includes structural
  // and column changes and advances when the contents are replaced. It is not
  // an exact operation count.
  uint64_t mutations() const {
    uint64_t total = non_column_mutations_;
    for (const auto& col : columns_) {
      total += col->mutations;
    }
    return total;
  }

  // Gets the value of a cell at the specified row and column, calling the
  // appropriate callback method with the value.
  //
  // This method performs runtime type dispatch and is suitable for use cases
  // where the column type is not known at compile time.
  template <typename CellCallbackImpl>
  void GetCell(uint32_t row, uint32_t col, CellCallbackImpl& callback) const {
    static_assert(std::is_base_of_v<CellCallback, CellCallbackImpl>,
                  "CellCallbackImpl must be a subclass of CellCallback");
    PERFETTO_DCHECK(row < row_count_);
    PERFETTO_DCHECK(col < column_ptrs_.size());

    const Column& column = *column_ptrs_[col];
    const Nullability nullability = column.null_storage.nullability();
    uint32_t chunk = row >> kChunkBits;
    uint32_t offset = row & kChunkMask;
    GatherSource src = column.ResolveChunk(chunk);

    // Handle nullability and compute storage index within `chunk`.
    uint32_t storage_idx;
    if (nullability.Is<NonNull>()) {
      storage_idx = offset;
    } else {
      if (!src.validity->is_set(offset)) {
        callback.OnCell(nullptr);
        return;
      }
      storage_idx = PERFETTO_UNLIKELY(src.sparse)
                        ? src.validity->CountSetBitsBefore(offset)
                        : offset;
    }
    const void* chunk_ptr = src.data;
    // Dispatch based on storage type.
    switch (column.storage.type().index()) {
      case StorageType::GetTypeIndex<Id>():
        callback.OnCell(row);
        break;
      case StorageType::GetTypeIndex<Uint32>():
        callback.OnCell(static_cast<const uint32_t*>(chunk_ptr)[storage_idx]);
        break;
      case StorageType::GetTypeIndex<Int32>():
        callback.OnCell(static_cast<const int32_t*>(chunk_ptr)[storage_idx]);
        break;
      case StorageType::GetTypeIndex<Int64>():
        callback.OnCell(static_cast<const int64_t*>(chunk_ptr)[storage_idx]);
        break;
      case StorageType::GetTypeIndex<Double>():
        callback.OnCell(static_cast<const double*>(chunk_ptr)[storage_idx]);
        break;
      case StorageType::GetTypeIndex<String>(): {
        // See kStringNullLegacy in InsertUncheckedColumn.
        auto id = static_cast<const StringPool::Id*>(chunk_ptr)[storage_idx];
        PERFETTO_DCHECK(!id.is_null());
        callback.OnCell(string_pool_->Get(id));
        break;
      }
      default:
        PERFETTO_FATAL("Invalid storage type");
    }
  }

  // Returns the non-column mutation count (row count, index, or replacement
  // changes).
  uint64_t non_column_mutations() const { return non_column_mutations_; }

  // Incremented each time this dataframe is move-assigned from another.
  uint64_t replacement_generation() const { return replacement_generation_; }

  // Returns the nullability of a column at the specified index.
  //
  // DO NOT USE: this function only exists for legacy reasons and should not
  // be used in new code.
  Nullability GetNullabilityLegacy(uint32_t column) const {
    return columns_[column]->null_storage.nullability();
  }

  // Sets the value of a column at the specified row to the given value.
  //
  // DO NOT USE: this function only exists for legacy reasons and should not
  // be used in new code. Use `SetCellUnchecked` instead.
  template <typename T, typename N, typename M>
  void SetCellUncheckedLegacy(uint32_t col, uint32_t row, M value) {
    SetCellUncheckedInternal<T, N, M>(row, *column_ptrs_[col], value);
  }

  // Give a column name, returns the index of the column in the
  // dataframe, or std::nullopt if the column does not exist.
  //
  // DO NOT USE: this function only exists for legacy reasons and should not
  // be used in new code.
  std::optional<uint32_t> IndexOfColumnLegacy(std::string_view name) const {
    for (uint32_t i = 0; i < column_names_.size(); ++i) {
      if (column_names_[i] == name) {
        return i;
      }
    }
    return std::nullopt;
  }

 private:
  Dataframe(bool finalized,
            std::vector<std::string> column_names,
            std::vector<std::shared_ptr<Column>> columns,
            uint32_t row_count,
            StringPool* string_pool);

  // Finalize, estimating distinct counts only if `estimate_distinct`.
  void FinalizeColumns(bool estimate_distinct);

  // Grows all columns in lockstep when `row_count_ == row_capacity_` (starting
  // a new kChunkSize chunk at chunk boundaries, compacting the finished chunk
  // for sparse columns, or doubling chunk 0).
  PERFETTO_NO_INLINE void GrowRowCapacity();

  template <typename D, typename... Args, size_t... Is>
  PERFETTO_ALWAYS_INLINE void InsertUncheckedInternal(
      std::index_sequence<Is...>,
      Args... ts) {
    PERFETTO_DCHECK(column_ptrs_.size() == sizeof...(ts));
    if (PERFETTO_UNLIKELY(row_count_ == row_capacity_)) {
      GrowRowCapacity();
    }
    uint32_t offset = row_count_ & kChunkMask;
    (InsertUncheckedColumn<
         typename std::tuple_element_t<Is, typename D::columns>, Is>(offset,
                                                                     ts),
     ...);
    ++row_count_;
    ++non_column_mutations_;
  }

  template <typename D, size_t I>
  PERFETTO_ALWAYS_INLINE void InsertUncheckedColumn(
      uint32_t offset,
      typename D::non_null_mutate_type t) {
    static_assert(std::is_same_v<typename D::null_storage_type, NonNull>);
    using type = typename D::type;
    if constexpr (std::is_same_v<type, String>) {
      PERFETTO_DCHECK(!t.is_null());
    }
    auto& storage = columns_[I]->storage;
    if constexpr (std::is_same_v<type, Id>) {
      base::ignore_result(t);
      storage.unchecked_get<type>().size++;
    } else {
      storage.unchecked_get<type>().PushDenseUnchecked(offset, t);
    }
  }

  // String Null Handling (kStringNullLegacy)
  // =========================================
  // For legacy reasons, trace processor has two ways to represent null strings:
  // 1. std::nullopt (the standard way for nullable columns)
  // 2. StringPool::Id::Null() (a special sentinel value)
  //
  // Ideally, we would totally remove 2) but too much of trace processor now
  // depends on having access to it, so we must handle both representations.
  //
  // The dataframe normalizes these on write and validates on read:
  // - Insert/Set: StringPool::Id::Null() is silently converted to a true null
  //   for nullable columns. For NonNull columns, passing StringPool::Id::Null()
  //   triggers a DCHECK.
  // - Get: DCHECKs that values read from storage are never
  //   StringPool::Id::Null() (since we should have converted them on write).
  //
  // This ensures internal consistency while maintaining compatibility with code
  // that uses StringPool::Id::Null() to represent nulls.
  template <typename D, size_t I>
  PERFETTO_ALWAYS_INLINE void InsertUncheckedColumn(
      uint32_t offset,
      std::optional<typename D::non_null_mutate_type> t) {
    using type = typename D::type;
    static_assert(std::is_same_v<typename D::null_storage_type, Nullable>);

    auto& nulls = columns_[I]->null_storage.unchecked_get<Nullable>();
    auto& storage = columns_[I]->storage;

    // See kStringNullLegacy above.
    bool has_value = t.has_value();
    if constexpr (std::is_same_v<type, String>) {
      has_value = has_value && !t->is_null();
    }

    if constexpr (std::is_same_v<type, Id>) {
      storage.unchecked_get<type>().size++;
    } else {
      // Nullable columns append densely into the active tail chunk; full chunks
      // with < 50% non-null rows are compacted when the next chunk starts.
      storage.unchecked_get<type>().PushDenseUnchecked(
          offset, has_value ? *t : typename type::cpp_type{});
    }

    nulls.bit_vector.SetBackUnchecked(offset, has_value);
  }

  template <size_t column, typename D>
  PERFETTO_ALWAYS_INLINE auto GetCellUncheckedInternal(uint32_t row) const {
    using ColumnSpec = std::tuple_element_t<column, typename D::columns>;
    using type = typename ColumnSpec::type;
    using null_storage_type = typename ColumnSpec::null_storage_type;
    return GetCellUncheckedInternal<type, null_storage_type>(
        row, *column_ptrs_[column]);
  }

  template <size_t column, typename D>
  PERFETTO_ALWAYS_INLINE auto SetCellUncheckedInternal(
      uint32_t row,
      const typename D::template column_spec<column>::mutate_type& value) {
    using ColumnSpec = typename D::template column_spec<column>;
    using type = typename ColumnSpec::type;
    using null_storage_type = typename ColumnSpec::null_storage_type;
    using mutate_type = typename D::template column_spec<column>::mutate_type;

    // Changing the value of an Id column is not supported.
    static_assert(!std::is_same_v<type, Id>, "Cannot call set on Id column");
    SetCellUncheckedInternal<type, null_storage_type, mutate_type>(
        row, *column_ptrs_[column], value);
  }

  template <typename T, typename N>
  PERFETTO_ALWAYS_INLINE auto GetCellUncheckedInternal(
      uint32_t row,
      const Column& col) const {
    const auto& storage = col.storage.unchecked_get<T>();
    const auto& nulls = col.null_storage.unchecked_get<N>();
    // See kStringNullLegacy above.
    if constexpr (std::is_same_v<N, NonNull>) {
      if constexpr (std::is_same_v<T, Id>) {
        return row;
      } else {
        uint32_t chunk = row >> kChunkBits;
        uint32_t offset = row & kChunkMask;
        const auto* ptr = storage.chunk_data(chunk);
        auto result =
            PERFETTO_UNLIKELY(!ptr)
                ? col.GetSpilledCellNonNull<typename T::cpp_type>(chunk, offset)
                : ptr[offset];
        if constexpr (std::is_same_v<T, String>) {
          PERFETTO_DCHECK(!result.is_null());
        }
        return result;
      }
    } else if constexpr (std::is_same_v<N, Nullable>) {
      using Ret = decltype(GetCellUncheckedFromStorage(storage, {}));
      uint32_t chunk = row >> kChunkBits;
      uint32_t offset = row & kChunkMask;
      const ChunkBits* bv = nulls.bit_vector.chunk_or_null(chunk);
      if (PERFETTO_UNLIKELY(!bv)) {
        if constexpr (std::is_same_v<T, Id>) {
          PERFETTO_FATAL("Id columns are never spilled");
        } else {
          auto res =
              col.GetSpilledCellNullable<typename T::cpp_type>(chunk, offset);
          if constexpr (std::is_same_v<T, String>) {
            PERFETTO_DCHECK(!res.has_value() || !res->is_null());
          }
          return res;
        }
      }
      if (!bv->is_set(offset)) {
        return static_cast<std::optional<Ret>>(std::nullopt);
      }
      uint32_t index = PERFETTO_UNLIKELY(col.sources[chunk].sparse)
                           ? bv->CountSetBitsBefore(offset)
                           : offset;
      auto result = GetCellUncheckedFromChunk(storage, chunk, index);
      if constexpr (std::is_same_v<T, String>) {
        PERFETTO_DCHECK(!result.is_null());
      }
      return std::make_optional(result);
    } else {
      static_assert(std::is_same_v<N, NonNull>,
                    "Unsupported null storage type");
    }
  }

  // Slow path for SetCellUncheckedInternal when mutating a compacted sparse
  // chunk: promotes just that chunk back to dense storage for O(1) writes.
  template <typename T>
  static PERFETTO_NO_INLINE void ExpandSparseChunkForWrite(Column& col,
                                                           uint32_t chunk,
                                                           uint32_t len) {
    auto& storage = col.storage.unchecked_get<T>();
    auto& nulls = col.null_storage.unchecked_get<Nullable>();
    storage.ExpandChunk(chunk, nulls.bit_vector.chunk(chunk), len);
    col.sources[chunk].data = storage.chunk_data(chunk);
    col.sources[chunk].sparse = false;
    col.OnSparseExpandedForWrite(chunk, len);
  }

  template <typename T, typename N, typename M>
  PERFETTO_ALWAYS_INLINE void SetCellUncheckedInternal(uint32_t row,
                                                       Column& col,
                                                       const M& value) {
    PERFETTO_DCHECK(!finalized_);

    // Make sure to increment the mutation count. This is important to let
    // others know that the column has been modified.
    ++col.mutations;

    auto& storage = col.storage.unchecked_get<T>();
    auto& nulls = col.null_storage.unchecked_get<N>();
    // See kStringNullLegacy above.
    if constexpr (std::is_same_v<N, NonNull>) {
      if constexpr (std::is_same_v<T, String>) {
        PERFETTO_DCHECK(!value.is_null());
      }
      uint32_t chunk = row >> kChunkBits;
      uint32_t offset = row & kChunkMask;
      auto* ptr = storage.chunk_data(chunk);
      if (PERFETTO_UNLIKELY(!ptr)) {
        col.ReloadChunkInPlace(chunk);
        ptr = storage.chunk_data(chunk);
      }
      ptr[offset] = value;
    } else if constexpr (std::is_same_v<N, Nullable>) {
      uint32_t chunk = row >> kChunkBits;
      uint32_t offset = row & kChunkMask;
      bool has_value = value.has_value();
      if constexpr (std::is_same_v<T, String>) {
        has_value = has_value && !value->is_null();
      }
      if (PERFETTO_UNLIKELY(!nulls.bit_vector.chunk_or_null(chunk))) {
        col.ReloadChunkInPlace(chunk);
      }
      if (PERFETTO_UNLIKELY(col.sources[chunk].sparse)) {
        uint32_t len = std::min(kChunkSize, row_count_ - (chunk << kChunkBits));
        ExpandSparseChunkForWrite<T>(col, chunk, len);
      }
      if (has_value) {
        nulls.bit_vector.set(row);
        storage.at(chunk, offset) = *value;
      } else {
        nulls.bit_vector.clear(row);
      }
    } else {
      static_assert(std::is_same_v<N, NonNull>,
                    "Unsupported null storage type");
    }
  }

  template <typename C>
  PERFETTO_ALWAYS_INLINE auto GetCellUncheckedFromStorage(const C& column,
                                                          uint32_t row) const {
    if constexpr (std::is_same_v<C, Storage::Id>) {
      return row;
    } else {
      return column[row];
    }
  }

  template <typename C>
  PERFETTO_ALWAYS_INLINE auto GetCellUncheckedFromChunk(const C& column,
                                                        uint32_t chunk,
                                                        uint32_t offset) const {
    if constexpr (std::is_same_v<C, Storage::Id>) {
      return (chunk << kChunkBits) + offset;
    } else {
      return column.at(chunk, offset);
    }
  }

  static std::vector<std::shared_ptr<Column>> CreateColumnVector(
      const ColumnSpec*,
      uint32_t,
      core::MemoryBudget* = nullptr);

  // Private copy constructor for special methods.
  Dataframe(const Dataframe&) = default;
  Dataframe& operator=(const Dataframe&);

  // The names of all columns.
  std::vector<std::string> column_names_;

  // Internal storage for columns in the dataframe.
  // Should have same size as `column_names_`.
  std::vector<std::shared_ptr<Column>> columns_;

  // Simple pointers to the columns for consumption by the cursor.
  // Should have same size as `column_names_`.
  std::vector<Column*> column_ptrs_;

  // List of indexes associated with the dataframe.
  std::vector<Index> indexes_;

  // Number of rows in the dataframe.
  uint32_t row_count_ = 0;

  // Row capacity guaranteed across all dense columns and null bitvectors.
  uint32_t row_capacity_ = 0;

  // String pool for efficient string storage and interning.
  StringPool* string_pool_;

  // Base of the mutation stamp for structural changes. Replacement advances
  // it past the old total, so caches cannot mistake a different dataframe
  // payload with the same column mutation counts for an unchanged one.
  uint64_t non_column_mutations_ = 0;

  // Belongs to this dataframe object, not its columns: replacing the payload
  // invalidates cached cursor state even if column mutation counts match.
  uint64_t replacement_generation_ = 0;

  // Whether the dataframe is "finalized". See `Finalize()`.
  bool finalized_ = false;
};

}  // namespace perfetto::trace_processor::core::dataframe

namespace perfetto::trace_processor {

// Namespace alias for ergonomics.
namespace dataframe = core::dataframe;

}  // namespace perfetto::trace_processor

#endif  // SRC_TRACE_PROCESSOR_CORE_DATAFRAME_DATAFRAME_H_
