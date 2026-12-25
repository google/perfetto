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

#ifndef SRC_TRACE_PROCESSOR_CORE_DATAFRAME_TYPED_CURSOR_H_
#define SRC_TRACE_PROCESSOR_CORE_DATAFRAME_TYPED_CURSOR_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/status_or.h"
#include "perfetto/ext/base/variant.h"
#include "perfetto/public/compiler.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/null_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/common/value_fetcher.h"
#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/scannable.h"
#include "src/trace_processor/core/util/slab.h"
#include "src/trace_processor/perfetto_sql/pipeline/iterator.h"

namespace perfetto::trace_processor::core::dataframe {

// A read-only typed cursor over any core::exec::Scannable.
class TypedCursor {
 public:
  static constexpr uint32_t kInvalidCol = std::numeric_limits<uint32_t>::max();

  using FilterValue =
      std::variant<std::nullptr_t, int64_t, double, const char*>;

  // State for iterating over a list of filter values (used by In filters).
  // Points to caller-owned data; no allocation required.
  struct FilterValueListState {
    const FilterValue* data = nullptr;
    uint32_t size = 0;
    uint32_t current = 0;
  };

  struct Fetcher : ValueFetcher {
    using Type = size_t;
    static const Type kInt64 = base::variant_index<FilterValue, int64_t>();
    static const Type kDouble = base::variant_index<FilterValue, double>();
    static const Type kString = base::variant_index<FilterValue, const char*>();
    static const Type kNull =
        base::variant_index<FilterValue, std::nullptr_t>();
    int64_t GetInt64Value(uint32_t col) const {
      return base::unchecked_get<int64_t>(filter_values_[col]);
    }
    double GetDoubleValue(uint32_t col) const {
      return base::unchecked_get<double>(filter_values_[col]);
    }
    const char* GetStringValue(uint32_t col) const {
      return base::unchecked_get<const char*>(filter_values_[col]);
    }
    Type GetValueType(uint32_t col) const {
      return filter_values_[col].index();
    }
    bool IteratorInit(uint32_t col) {
      FilterValueListState& s = filter_value_list_states_[col];
      s.current = 0;
      if (s.size == 0) {
        return false;
      }
      filter_values_[col] = s.data[0];
      return true;
    }
    bool IteratorNext(uint32_t col) {
      FilterValueListState& s = filter_value_list_states_[col];
      ++s.current;
      if (s.current >= s.size) {
        return false;
      }
      filter_values_[col] = s.data[s.current];
      return true;
    }
    FilterValue* filter_values_;
    FilterValueListState* filter_value_list_states_;
  };

  // Read-only cursor over any Scannable. If `output_columns` is empty, all
  // columns of the table are projected.
  TypedCursor(const core::exec::Scannable* scannable,
              std::vector<FilterSpec> filter_specs,
              std::vector<SortSpec> sort_specs,
              std::vector<uint32_t> output_columns = {})
      : scannable_(scannable),
        output_columns_(std::move(output_columns)),
        filter_specs_(std::move(filter_specs)),
        sort_specs_(std::move(sort_specs)) {
    InitFilterState();
  }

  ~TypedCursor();

  TypedCursor(const TypedCursor&) = delete;
  TypedCursor& operator=(const TypedCursor&) = delete;

  TypedCursor(TypedCursor&&) = delete;
  TypedCursor& operator=(TypedCursor&&) = delete;

  // Sets the filter value at the given index for the current query plan.
  PERFETTO_ALWAYS_INLINE void SetFilterValueUnchecked(uint32_t index,
                                                      uint32_t value) {
    SetFilterValueInternal(index, int64_t(value));
  }
  PERFETTO_ALWAYS_INLINE void SetFilterValueUnchecked(uint32_t index,
                                                      int32_t value) {
    SetFilterValueInternal(index, int64_t(value));
  }
  PERFETTO_ALWAYS_INLINE void SetFilterValueUnchecked(uint32_t index,
                                                      int64_t value) {
    SetFilterValueInternal(index, value);
  }
  PERFETTO_ALWAYS_INLINE void SetFilterValueUnchecked(uint32_t index,
                                                      double value) {
    SetFilterValueInternal(index, value);
  }
  PERFETTO_ALWAYS_INLINE void SetFilterValueUnchecked(uint32_t index,
                                                      const char* value) {
    SetFilterValueInternal(index, value);
  }

  // Sets the filter value list at the given index for an In filter.
  // The caller must ensure that |values| remains valid until ExecuteUnchecked
  // completes. No copy is made.
  PERFETTO_ALWAYS_INLINE void SetFilterValueListUnchecked(
      uint32_t index,
      const FilterValue* values,
      uint32_t count) {
    filter_value_list_states_[index] = {values, count, 0};
  }

  // Executes the current query plan against the specified filter values and
  // populates the cursor with the results.
  void ExecuteUnchecked();

  // Returns the current row index (requires an Id column to be projected).
  PERFETTO_ALWAYS_INLINE uint32_t RowIndex() const {
    PERFETTO_DCHECK(id_batch_col_ != kInvalidCol);
    uint32_t row = kept_ ? kept_[index_] : index_;
    return ids_ ? ids_[row] : first_id_ + row;
  }

  // Advances the cursor to the next row of results.
  PERFETTO_ALWAYS_INLINE void Next() {
    if (PERFETTO_UNLIKELY(++index_ == size_)) {
      NextBatch();
    }
  }

  // Returns true if the cursor has reached the end of the result set.
  PERFETTO_ALWAYS_INLINE bool Eof() const { return index_ == size_; }

  // Resets the cursor to the initial state, freeing any cached plan state.
  void Reset();

  const core::exec::Scannable* scannable() const { return scannable_; }
  bool is_immutable() const { return scannable_->is_immutable(); }

  // Reads the cell for the current row and specified column.
  template <size_t C, typename D>
  PERFETTO_ALWAYS_INLINE auto GetCellUnchecked(const D&) const {
    using ColumnSpec = std::tuple_element_t<C, typename D::columns>;
    using T = typename ColumnSpec::type;
    using N = typename ColumnSpec::null_storage_type;
    uint32_t batch_col = col_to_batch_[C];
    PERFETTO_DCHECK(batch_col != kInvalidCol);
    uint32_t row = kept_ ? kept_[index_] : index_;
    return GetCellFromView<T, N>(batch_->column(batch_col), row);
  }

 private:
  template <typename T>
  static PERFETTO_ALWAYS_INLINE auto ReadViewValue(
      const core::exec::ColumnView& view,
      uint32_t row) {
    if constexpr (std::is_same_v<T, Id>) {
      return view.At<uint32_t>(row);
    } else if constexpr (std::is_same_v<T, Uint32>) {
      if (PERFETTO_LIKELY(view.type().Is<Uint32>() || view.type().Is<Id>())) {
        return view.At<uint32_t>(row);
      }
      PERFETTO_DCHECK(view.type().Is<Int64>());
      return static_cast<uint32_t>(view.At<int64_t>(row));
    } else if constexpr (std::is_same_v<T, Int32>) {
      if (PERFETTO_LIKELY(view.type().Is<Int32>())) {
        return view.At<int32_t>(row);
      }
      PERFETTO_DCHECK(view.type().Is<Int64>());
      return static_cast<int32_t>(view.At<int64_t>(row));
    } else if constexpr (std::is_same_v<T, Int64>) {
      if (PERFETTO_LIKELY(view.type().Is<Int64>())) {
        return view.At<int64_t>(row);
      }
      if (view.type().Is<Uint32>() || view.type().Is<Id>()) {
        return static_cast<int64_t>(view.At<uint32_t>(row));
      }
      PERFETTO_DCHECK(view.type().Is<Int32>());
      return static_cast<int64_t>(view.At<int32_t>(row));
    } else if constexpr (std::is_same_v<T, Double>) {
      PERFETTO_DCHECK(view.type().Is<Double>());
      return view.At<double>(row);
    } else if constexpr (std::is_same_v<T, String>) {
      PERFETTO_DCHECK(view.type().Is<String>());
      return view.At<StringPool::Id>(row);
    } else {
      static_assert(std::is_same_v<T, Id>, "Unsupported column storage type");
    }
  }

  template <typename T, typename N>
  static PERFETTO_ALWAYS_INLINE auto GetCellFromView(
      const core::exec::ColumnView& view,
      uint32_t row) {
    if constexpr (std::is_same_v<N, NonNull>) {
      auto result = ReadViewValue<T>(view, row);
      if constexpr (std::is_same_v<T, String>) {
        PERFETTO_DCHECK(!result.is_null());
      }
      return result;
    } else if constexpr (std::is_same_v<N, Nullable>) {
      using Ret = decltype(ReadViewValue<T>(view, row));
      if (!view.IsValid(row)) {
        return static_cast<std::optional<Ret>>(std::nullopt);
      }
      auto result = ReadViewValue<T>(view, row);
      if constexpr (std::is_same_v<T, String>) {
        if (result.is_null()) {
          return static_cast<std::optional<Ret>>(std::nullopt);
        }
      }
      return std::make_optional(result);
    } else {
      static_assert(std::is_same_v<N, NonNull>,
                    "Unsupported null storage type");
    }
  }

  void InitFilterState() {
    filter_values_ = core::Slab<FilterValue>::Alloc(filter_specs_.size());
    filter_value_list_states_ =
        core::Slab<FilterValueListState>::Alloc(filter_specs_.size());
    std::fill(filter_values_.begin(), filter_values_.end(), FilterValue{});
    std::fill(filter_value_list_states_.begin(),
              filter_value_list_states_.end(), FilterValueListState{});
    for (auto& spec : filter_specs_) {
      spec.value_index = spec.source_index;
    }
  }

  template <typename C>
  PERFETTO_ALWAYS_INLINE void SetFilterValueInternal(uint32_t index, C value) {
    filter_values_[index] = value;
  }

  PERFETTO_NO_INLINE void PrepareCursorInternal();
  PERFETTO_NO_INLINE void NextBatch();

  PERFETTO_ALWAYS_INLINE bool NeedsPrepareCursor() const {
    return PERFETTO_UNLIKELY(!batches_.has_value() ||
                             last_version_ != scannable_->version());
  }

  const core::exec::Scannable* scannable_ = nullptr;
  std::vector<uint32_t> output_columns_;

  core::Slab<FilterValue> filter_values_;
  core::Slab<FilterValueListState> filter_value_list_states_;
  std::vector<FilterSpec> filter_specs_;
  std::vector<SortSpec> sort_specs_;
  std::optional<pipeline::BatchIterator> batches_;
  pipeline::ParamBindings<Fetcher> params_;

  // The batch of results being read and the position in it. Row `i` of the
  // batch is row `kept_[i]` of its columns, or row `i` if `kept_` is null.
  // Its id is `ids_[row]`, or `first_id_ + row` if `ids_` is null.
  std::optional<pipeline::Batch> batch_;
  core::Slab<uint32_t> col_to_batch_;
  uint32_t id_batch_col_ = kInvalidCol;
  const uint16_t* kept_ = nullptr;
  const uint32_t* ids_ = nullptr;
  uint32_t first_id_ = 0;
  uint32_t index_ = 0;
  uint32_t size_ = 0;
  uint64_t last_version_ = std::numeric_limits<uint64_t>::max();
};

}  // namespace perfetto::trace_processor::core::dataframe

#endif  // SRC_TRACE_PROCESSOR_CORE_DATAFRAME_TYPED_CURSOR_H_
