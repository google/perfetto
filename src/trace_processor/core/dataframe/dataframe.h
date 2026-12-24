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
#include <cstring>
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
  // Constructs a Dataframe with the specified column names and types. If
  // `store_factory` is provided, it is invoked once per column to create a
  // custom ColumnStore.
  Dataframe(StringPool* string_pool,
            uint32_t column_count,
            const char* const* column_names,
            const ColumnSpec* column_specs,
            const ColumnStoreFactory& store_factory = {});

  // Creates a dataframe from a typed spec object.
  //
  // The spec specifies the column names and types of the dataframe.
  template <typename S>
  static Dataframe CreateFromTypedSpec(
      const S& spec,
      StringPool* pool,
      const ColumnStoreFactory& store_factory = {}) {
    static_assert(S::kColumnCount > 0,
                  "Dataframe must have at least one column type");
    return Dataframe(pool, S::kColumnCount, spec.column_names.data(),
                     spec.column_specs.data(), store_factory);
  }

  // Creates empty columns matching `specs`, for builders/deserializers.
  static std::vector<std::shared_ptr<Column>> CreateColumns(
      base::Span<const ColumnSpec> specs);

  // Constructs an unfinalized Dataframe from pre-populated `columns`.
  static Dataframe FromColumns(std::vector<std::string> column_names,
                               std::vector<std::shared_ptr<Column>> columns,
                               uint32_t row_count,
                               StringPool* string_pool);

  // Constructs a finalized Dataframe backed by custom ColumnStore instances
  // (one per column, matching `spec`).
  static Dataframe FromColumnStores(
      const DataframeSpec& spec,
      std::vector<std::unique_ptr<ColumnStore>> stores,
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
    return column_ptrs_[column]->type;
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
    auto emit = [&](auto opt) {
      if (opt.has_value()) {
        callback.OnCell(*opt);
      } else {
        callback.OnCell(nullptr);
      }
    };
    switch (column.type.index()) {
      case StorageType::GetTypeIndex<Id>():
        if (column.nullability.Is<NonNull>()) {
          callback.OnCell(row);
        } else {
          emit(column.store->ReadNullable<uint32_t>(row));
        }
        break;
      case StorageType::GetTypeIndex<Uint32>():
        emit(column.store->ReadNullable<uint32_t>(row));
        break;
      case StorageType::GetTypeIndex<Int32>():
        emit(column.store->ReadNullable<int32_t>(row));
        break;
      case StorageType::GetTypeIndex<Int64>():
        emit(column.store->ReadNullable<int64_t>(row));
        break;
      case StorageType::GetTypeIndex<Double>():
        emit(column.store->ReadNullable<double>(row));
        break;
      case StorageType::GetTypeIndex<String>(): {
        if (auto id = column.store->ReadNullable<StringPool::Id>(row);
            id.has_value()) {
          PERFETTO_DCHECK(!id->is_null());
          callback.OnCell(string_pool_->Get(*id));
        } else {
          callback.OnCell(nullptr);
        }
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
    return columns_[column]->nullability;
  }

  // Sets the value of a column at the specified row to the given value.
  //
  // DO NOT USE: this function only exists for legacy reasons and should not
  // be used in new code. Use `SetCellUnchecked` instead.
  template <typename T, typename N, typename M>
  void SetCellUncheckedLegacy(uint32_t col, uint32_t row, M value) {
    SetCellUncheckedInternal<T, N, M>(row, col, value);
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
    if constexpr (std::is_same_v<type, Id>) {
      base::ignore_result(t);
    } else {
      static_cast<typename type::cpp_type*>(tails_[I].data)[offset] = t;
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

    const TailChunk& tail = tails_[I];
    // See kStringNullLegacy above.
    bool has_value = t.has_value();
    if constexpr (std::is_same_v<type, String>) {
      has_value = has_value && !t->is_null();
    }
    if constexpr (!std::is_same_v<type, Id>) {
      static_cast<typename type::cpp_type*>(tail.data)[offset] =
          has_value ? *t : typename type::cpp_type{};
    }
    tail.validity->set_if(offset, has_value);
  }

  template <size_t column, typename D>
  PERFETTO_ALWAYS_INLINE auto GetCellUncheckedInternal(uint32_t row) const {
    using ColumnSpec = std::tuple_element_t<column, typename D::columns>;
    using type = typename ColumnSpec::type;
    using null_storage_type = typename ColumnSpec::null_storage_type;
    return GetCellUncheckedInternal<type, null_storage_type>(row, column);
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
    SetCellUncheckedInternal<type, null_storage_type, mutate_type>(row, column,
                                                                   value);
  }

  template <typename T, typename N>
  PERFETTO_ALWAYS_INLINE auto GetCellUncheckedInternal(uint32_t row,
                                                       uint32_t col_idx) const {
    if constexpr (std::is_same_v<N, NonNull> && std::is_same_v<T, Id>) {
      return row;
    } else {
      using Val = std::conditional_t<std::is_same_v<T, Id>, uint32_t,
                                     typename T::cpp_type>;
      uint32_t chunk = row >> kChunkBits;
      uint32_t offset = row & kChunkMask;
      bool in_tail =
          row_capacity_ > 0 && chunk == ((row_capacity_ - 1) >> kChunkBits);
      if constexpr (std::is_same_v<N, NonNull>) {
        Val result = PERFETTO_LIKELY(in_tail)
                         ? static_cast<const Val*>(tails_[col_idx].data)[offset]
                         : column_ptrs_[col_idx]->store->ReadNonNull<Val>(row);
        if constexpr (std::is_same_v<T, String>) {
          PERFETTO_DCHECK(!result.is_null());
        }
        return result;
      } else if constexpr (std::is_same_v<N, Nullable>) {
        std::optional<Val> result;
        if (PERFETTO_LIKELY(in_tail)) {
          const TailChunk& tail = tails_[col_idx];
          if (tail.validity->is_set(offset)) {
            if constexpr (std::is_same_v<T, Id>) {
              result = row;
            } else {
              result = static_cast<const Val*>(tail.data)[offset];
            }
          }
        } else {
          result = column_ptrs_[col_idx]->store->ReadNullable<Val>(row);
        }
        if constexpr (std::is_same_v<T, String>) {
          PERFETTO_DCHECK(!result.has_value() || !result->is_null());
        }
        return result;
      } else {
        static_assert(std::is_same_v<N, NonNull>,
                      "Unsupported null storage type");
      }
    }
  }

  template <typename T, typename N, typename M>
  PERFETTO_ALWAYS_INLINE void SetCellUncheckedInternal(uint32_t row,
                                                       uint32_t col_idx,
                                                       const M& value) {
    PERFETTO_DCHECK(!finalized_);
    Column& col = *column_ptrs_[col_idx];
    ++col.mutations;

    uint32_t chunk = row >> kChunkBits;
    uint32_t offset = row & kChunkMask;
    bool in_tail =
        row_capacity_ > 0 && chunk == ((row_capacity_ - 1) >> kChunkBits);
    // See kStringNullLegacy above.
    if constexpr (std::is_same_v<N, NonNull>) {
      if constexpr (std::is_same_v<T, String>) {
        PERFETTO_DCHECK(!value.is_null());
      }
      if (PERFETTO_LIKELY(in_tail)) {
        static_cast<typename T::cpp_type*>(tails_[col_idx].data)[offset] =
            value;
      } else {
        col.store->SetCell(row, &value);
      }
    } else if constexpr (std::is_same_v<N, Nullable>) {
      bool has_value = value.has_value();
      if constexpr (std::is_same_v<T, String>) {
        has_value = has_value && !value->is_null();
      }
      if (PERFETTO_LIKELY(in_tail)) {
        const TailChunk& tail = tails_[col_idx];
        if (has_value) {
          tail.validity->set(offset);
          static_cast<typename T::cpp_type*>(tail.data)[offset] = *value;
        } else {
          tail.validity->clear(offset);
        }
      } else {
        col.store->SetCell(row, has_value ? &*value : nullptr);
      }
    } else {
      static_assert(std::is_same_v<N, NonNull>,
                    "Unsupported null storage type");
    }
  }

  static std::vector<std::shared_ptr<Column>>
  CreateColumnVector(const ColumnSpec*, uint32_t, const ColumnStoreFactory*);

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

  // Flat per-column pointers into the active 2048-row write tail (populated
  // while non-finalized with `row_capacity_ > 0`, cleared on Finalize/Clear).
  std::vector<TailChunk> tails_;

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
