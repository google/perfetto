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

#include "src/trace_processor/core/exec/index_scan.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <utility>
#include <variant>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/variant.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/filter_kernels.h"
#include "src/trace_processor/core/common/filter_value_cast.h"
#include "src/trace_processor/core/common/null_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/dataframe/types.h"
#include "src/trace_processor/core/exec/context.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/param_value.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/core/util/range.h"
#include "src/trace_processor/core/util/slab.h"

namespace perfetto::trace_processor::core::exec {
namespace {

bool StoresNoValueForNulls(const dataframe::Column& column) {
  return IsSparse(column.null_storage.nullability());
}

}  // namespace

IndexScan::IndexScan(FlexVector<const dataframe::Column*> columns,
                     const dataframe::Index& index,
                     FlexVector<Equality> equalities,
                     FlexVector<SortedSearches::Search> searches,
                     const StringPool* pool)
    : columns_(std::move(columns)),
      permutation_(index.permutation_vector().get()),
      equalities_(std::move(equalities)),
      searches_(std::move(searches), pool),
      pool_(pool),
      whole_key_(equalities_.size() == index.columns().size()) {
  PERFETTO_CHECK(equalities_.size() <= index.columns().size());
  for (uint32_t i = 0; i < equalities_.size(); ++i) {
    PERFETTO_CHECK(!equalities_[i].column->storage.type().Is<Id>());
    PERFETTO_CHECK(!equalities_[i].in || i + 1 == equalities_.size());
  }
}

OperatorState* IndexScan::MakeState(Context& context) const {
  auto state = context.NewState<State>();
  state->reader.Init(columns_, context);
  for (uint32_t i = 0; i < equalities_.size(); ++i) {
    const dataframe::Column& column = *equalities_[i].column;
    const BitVector* nulls = column.null_storage.MaybeGetNullBitVector();
    // Built here rather than lazily in Find(), which runs far more often.
    const uint32_t* popcount = nullptr;
    if (StoresNoValueForNulls(column)) {
      popcount =
          state->NewForState<Slab<uint32_t>>(nulls->PrefixPopcount()).data();
    }
    state->columns.push_back(
        {column.storage.type(), column.null_storage.nullability(),
         column.storage.untyped_data(), nulls, popcount, pool_});
  }
  return state;
}

void IndexScan::Rewind(OperatorState& state) const {
  state.Cast<State>().searched = false;
}

base::Span<const uint32_t> IndexScan::Find(State& s,
                                           bool* rows_outlive_run) const {
  *rows_outlive_run = true;
  base::Span<const uint32_t> entries(
      permutation_->data(), permutation_->data() + permutation_->size());
  const ParamValue* values = s.context().params().b;
  bool one_key = whole_key_;
  for (uint32_t i = 0; i < equalities_.size() && !entries.empty(); ++i) {
    const Equality& eq = equalities_[i];
    PERFETTO_DCHECK(eq.param < s.context().params().size());
    const ParamValue& cast = values[eq.param];
    if (cast.validity == filter::CastFilterValueResult::kNoneMatch) {
      entries.e = entries.b;
      break;
    }
    if (cast.validity == filter::CastFilterValueResult::kAllMatch) {
      one_key = false;
      continue;
    }
    const filter::IndexColumn& column = s.columns[i];
    if (eq.in) {
      s.in_list.resize(entries.size());
      uint32_t* end = filter::SearchIndexIn(
          column, cast.list(), entries,
          static_cast<uint32_t>(permutation_->size()), s.in_list.data());
      entries = base::Span<const uint32_t>(s.in_list.data(), end);
      *rows_outlive_run = false;
      // The rows are now in increasing order, as those of one key are.
      one_key = true;
    } else if (column.type.Is<String>()) {
      // String = values are cast to an interned id.
      entries =
          filter::SearchIndexEqual(column,
                                   filter::CastFilterValueResult::Value(
                                       pool_->Get(cast.string_id).c_str()),
                                   entries);
    } else {
      entries = filter::SearchIndexEqual(column, cast.value, entries);
    }
  }
  if (searches_.empty() || entries.empty()) {
    return base::Span<const uint32_t>(entries.b, entries.e);
  }
  if (one_key) {
    // The entries are rows in order, so only the rows between the first and
    // the last need searching.
    Range range =
        searches_.Find(s.context(), {*entries.b, *(entries.e - 1) + 1});
    const uint32_t* b = std::lower_bound(entries.b, entries.e, range.b);
    const uint32_t* e = std::lower_bound(b, entries.e, range.e);
    return base::Span<const uint32_t>(b, e);
  }
  auto rows = static_cast<uint32_t>(permutation_->size());
  Range range = searches_.Find(s.context(), {0, rows});
  *rows_outlive_run = false;
  s.in_range.resize(entries.size());
  uint32_t* end =
      filter::CopySpanIntersectingRange(entries, range, s.in_range.data());
  return base::Span<const uint32_t>(s.in_range.data(), end);
}

bool IndexScan::GetData(RowBatch& out, OperatorState& state) const {
  State& s = state.Cast<State>();
  if (PERFETTO_UNLIKELY(!s.searched)) {
    bool rows_outlive_run;
    base::Span<const uint32_t> rows = Find(s, &rows_outlive_run);
    s.reader.Start(rows, rows_outlive_run);
    s.searched = true;
  }
  return s.reader.Read(out);
}

}  // namespace perfetto::trace_processor::core::exec
