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
#include <utility>
#include <variant>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/status_or.h"
#include "perfetto/ext/base/variant.h"
#include "perfetto/public/compiler.h"
#include "src/trace_processor/core/common/value_fetcher.h"
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/core/util/slab.h"
#include "src/trace_processor/perfetto_sql/pipeline/iterator.h"

namespace perfetto::trace_processor::core::dataframe {

class Dataframe;

// A typed cursor which allows typed access and mutation of dataframe cells
// while iterating over the rows of the dataframe.
class TypedCursor {
 public:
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

  TypedCursor(const Dataframe* dataframe,
              std::vector<FilterSpec> filter_specs,
              std::vector<SortSpec> sort_specs)
      : TypedCursor(dataframe,
                    std::move(filter_specs),
                    std::move(sort_specs),
                    false) {}

  TypedCursor(Dataframe* dataframe,
              std::vector<FilterSpec> filter_specs,
              std::vector<SortSpec> sort_specs)
      : TypedCursor(dataframe,
                    std::move(filter_specs),
                    std::move(sort_specs),
                    true) {}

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
  //
  // See `SetFilterValueUnchecked` for details on how to set the filter
  // values.
  void ExecuteUnchecked();

  // Returns the current row index.
  PERFETTO_ALWAYS_INLINE uint32_t RowIndex() const {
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

  // Resets the cursor to the initial state. This frees any resources the
  // cursor may have allocated and prepares it for a new query execution.
  void Reset();

  // Calls `Dataframe:GetCellUnchecked` for the current row and specified
  // column.
  template <size_t C, typename D>
  PERFETTO_ALWAYS_INLINE auto GetCellUnchecked(const D&) const {
    return dataframe_->GetCellUncheckedInternal<C, D>(RowIndex());
  }

  // Calls `Dataframe:SetCellUnchecked` for the current row, specified column
  // and the given `value`.
  template <size_t C, typename D>
  PERFETTO_ALWAYS_INLINE void SetCellUnchecked(
      const D&,
      const typename D::template column_spec<C>::mutate_type& value) {
    PERFETTO_DCHECK(mutable_);
    const_cast<Dataframe*>(dataframe_)
        ->SetCellUncheckedInternal<C, D>(RowIndex(), value);
  }

 private:
  TypedCursor(const Dataframe* dataframe,
              std::vector<FilterSpec> filter_specs,
              std::vector<SortSpec> sort_specs,
              bool mut)
      : dataframe_(dataframe),
        filter_specs_(std::move(filter_specs)),
        sort_specs_(std::move(sort_specs)),
        mutable_(mut),
        mutation_columns_(core::Slab<uint32_t>::Alloc(filter_specs_.size() +
                                                      sort_specs_.size())) {
    filter_values_ = core::Slab<FilterValue>::Alloc(filter_specs_.size());
    filter_value_list_states_ =
        core::Slab<FilterValueListState>::Alloc(filter_specs_.size());
    std::fill(filter_values_.begin(), filter_values_.end(), FilterValue{});
    std::fill(filter_value_list_states_.begin(),
              filter_value_list_states_.end(), FilterValueListState{});
    uint32_t i = 0;
    for (auto& spec : filter_specs_) {
      // Each filter compares with the value set at its `source_index`.
      spec.value_index = spec.source_index;
      mutation_columns_[i++] = spec.col;
    }
    for (const auto& spec : sort_specs_) {
      mutation_columns_[i++] = spec.col;
    }
  }

  template <typename C>
  PERFETTO_ALWAYS_INLINE void SetFilterValueInternal(uint32_t index, C value) {
    filter_values_[index] = value;
  }

  PERFETTO_NO_INLINE void PrepareCursorInternal();
  PERFETTO_NO_INLINE void NextBatch();

  bool NeedsPrepareCursor() const {
    if (PERFETTO_UNLIKELY(last_execution_generation_ !=
                          dataframe_->replacement_generation_)) {
      return true;
    }
    return PERFETTO_UNLIKELY(!prepared_finalized_ &&
                             last_execution_mutation_count_ != GetMutations());
  }

  uint64_t GetMutations() const {
    uint64_t mutations = dataframe_->non_column_mutations_;
    for (uint32_t col : mutation_columns_) {
      mutations += dataframe_->column_ptrs_[col]->mutations;
    }
    return mutations;
  }

  const Dataframe* dataframe_;
  core::Slab<FilterValue> filter_values_;
  core::Slab<FilterValueListState> filter_value_list_states_;
  std::vector<FilterSpec> filter_specs_;
  std::vector<SortSpec> sort_specs_;
  bool mutable_;
  bool prepared_finalized_ = false;
  std::optional<pipeline::BatchIterator> batches_;
  pipeline::ParamBindings<Fetcher> params_;
  // The batch of results being read and the position in it. Row `i` of the
  // batch is row `kept_[i]` of its columns, or row `i` if `kept_` is null.
  // Its id is `ids_[row]`, or `first_id_ + row` if `ids_` is null.
  std::optional<pipeline::Batch> batch_;
  const uint16_t* kept_ = nullptr;
  const uint32_t* ids_ = nullptr;
  uint32_t first_id_ = 0;
  uint32_t index_ = 0;
  uint32_t size_ = 0;

  core::Slab<uint32_t> mutation_columns_;
  uint64_t last_execution_generation_ = std::numeric_limits<uint64_t>::max();
  uint64_t last_execution_mutation_count_ =
      std::numeric_limits<uint64_t>::max();
};

}  // namespace perfetto::trace_processor::core::dataframe

#endif  // SRC_TRACE_PROCESSOR_CORE_DATAFRAME_TYPED_CURSOR_H_
