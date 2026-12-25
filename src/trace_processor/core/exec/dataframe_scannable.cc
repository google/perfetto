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

#include "src/trace_processor/core/exec/dataframe_scannable.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <utility>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/ext/base/murmur_hash.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/core/common/duplicate_types.h"
#include "src/trace_processor/core/common/null_types.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/common/row_estimate.h"
#include "src/trace_processor/core/common/sort_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/dataframe/types.h"
#include "src/trace_processor/core/exec/dataframe_scan.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/scannable.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/core/util/object_arena.h"

namespace perfetto::trace_processor::core::exec {
namespace {

std::optional<SortedScan::Search::Kind> SortedSearchKind(
    const dataframe::Column& column,
    Op op) {
  auto non_null_op = op.TryDowncast<NonNullOp>();
  if (!non_null_op || !non_null_op->TryDowncast<RangeOp>()) {
    return std::nullopt;
  }
  if (!column.null_storage.nullability().Is<NonNull>() ||
      column.sort_state.Is<Unsorted>()) {
    return std::nullopt;
  }
  if (column.storage.type().Is<Uint32>() &&
      column.sort_state.Is<SetIdSorted>() && non_null_op->Is<Eq>()) {
    return SortedScan::Search::SetIdEq{};
  }
  if (column.specialized_storage
          .Is<dataframe::SpecializedStorage::SmallValueEq>() &&
      non_null_op->Is<Eq>()) {
    return SortedScan::Search::SmallValueEq{};
  }
  return SortedScan::Search::BinarySearch{};
}

SearchStepKind StepKindForSorted(const dataframe::Column& column,
                                 SortedScan::Search::Kind kind) {
  if (kind.Is<SortedScan::Search::SetIdEq>() ||
      kind.Is<SortedScan::Search::SmallValueEq>() ||
      column.storage.type().Is<Id>()) {
    return SearchStepKind::kDirect;
  }
  return SearchStepKind::kBinarySearch;
}

const dataframe::Index& FindMatchingIndex(const dataframe::Dataframe& df,
                                          base::Span<const uint32_t> eq_cols) {
  for (const dataframe::Index& idx : df.indexes()) {
    if (idx.columns().size() < eq_cols.size()) {
      continue;
    }
    bool match = true;
    for (uint32_t i = 0; i < eq_cols.size(); ++i) {
      if (idx.columns()[i] != eq_cols[i]) {
        match = false;
        break;
      }
    }
    if (match) {
      return idx;
    }
  }
  PERFETTO_FATAL("No matching Dataframe index for SearchPlan");
}

// Holds column shared_ptrs so the lowered Source outlives Dataframe mutations.
struct KeptDataframeColumns {
  FlexVector<std::shared_ptr<const dataframe::Column>> columns;
};

}  // namespace

ScannableColumn DataframeScannable::column_info(uint32_t col) const {
  const dataframe::Column& column = dataframe_->column(col);
  uint32_t rows = dataframe_->row_count();
  const auto* bv = column.null_storage.MaybeGetNullBitVector();
  bool all_null = rows == 0 || (bv && !bv->AnyBitSet());
  return ScannableColumn{
      column.storage.type(),     column.null_storage.nullability(),
      column.sort_state,         column.duplicate_state,
      column.estimated_distinct, all_null,
  };
}

uint64_t DataframeScannable::version() const {
  if (PERFETTO_LIKELY(dataframe_->finalized())) {
    return (dataframe_->replacement_generation() << 1) | 1ULL;
  }
  base::MurmurHashCombiner hasher;
  hasher = base::MurmurHashCombiner::Combine(
      hasher, dataframe_->replacement_generation(),
      dataframe_->non_column_mutations());
  for (uint32_t i = 0; i < dataframe_->column_count(); ++i) {
    hasher = base::MurmurHashCombiner::Combine(hasher,
                                               dataframe_->column(i).mutations);
  }
  return hasher.digest() << 1;
}

std::optional<SearchPlan> DataframeScannable::PlanSearch(
    base::Span<const SearchCondition> conditions) const {
  if (conditions.empty()) {
    return std::nullopt;
  }
  SearchPlan plan;
  FlexVector<uint8_t> used;
  used.resize(conditions.size());
  for (uint32_t i = 0; i < conditions.size(); ++i) {
    used[i] = 0;
  }
  RowModel rows(dataframe_->row_count());
  for (uint32_t i = 0; i < conditions.size(); ++i) {
    const dataframe::Column& col = dataframe_->column(conditions[i].table_col);
    std::optional<SortedScan::Search::Kind> kind =
        SortedSearchKind(col, conditions[i].op);
    if (!kind) {
      continue;
    }
    plan.steps.push_back(
        SearchPlan::Step{i, StepKindForSorted(col, *kind), false});
    used[i] = 1;
    if (conditions[i].op.Is<Eq>()) {
      rows.ApplyEqualityFilter(col.duplicate_state, col.estimated_distinct);
    }
  }

  const auto& indexes = dataframe_->indexes();
  if (!indexes.empty() && rows.rows().max > 1) {
    FlexVector<uint32_t> best_specs;
    for (const dataframe::Index& idx : indexes) {
      FlexVector<uint32_t> matched;
      for (uint32_t col : idx.columns()) {
        bool found = false;
        for (uint32_t i = 0; i < conditions.size(); ++i) {
          if (used[i] || conditions[i].table_col != col ||
              dataframe_->column(col).storage.type().Is<Id>()) {
            continue;
          }
          if (conditions[i].op.Is<Eq>() ||
              (conditions[i].op.Is<In>() && matched.empty())) {
            matched.push_back(i);
            found = true;
            break;
          }
        }
        if (!found || conditions[matched.back()].op.Is<In>()) {
          break;
        }
      }
      if (matched.size() > best_specs.size()) {
        best_specs = std::move(matched);
      }
    }
    if (!best_specs.empty()) {
      plan.preserves_order = false;
      for (uint32_t cond_idx : best_specs) {
        plan.steps.push_back(
            SearchPlan::Step{cond_idx, SearchStepKind::kBinarySearch, false});
      }
      return plan;
    }
  }

  return plan.steps.empty() ? std::nullopt
                            : std::make_optional(std::move(plan));
}

Source* DataframeScannable::MakeSource(ObjectArena* arena,
                                       const ScanSpec& spec) const {
  // Allocated in `arena` before the Source so the Source is destroyed first.
  auto* kept = arena->New<KeptDataframeColumns>();
  kept->columns.reserve(spec.columns.size() + spec.conditions.size());
  auto keep_col = [&](uint32_t col) -> const dataframe::Column* {
    std::shared_ptr<const dataframe::Column> ptr =
        dataframe_->shared_column(col);
    const dataframe::Column* raw = ptr.get();
    kept->columns.push_back(std::move(ptr));
    return raw;
  };

  FlexVector<const dataframe::Column*> projected;
  projected.reserve(spec.columns.size());
  for (uint32_t col : spec.columns) {
    projected.push_back(keep_col(col));
  }

  if (spec.conditions.empty()) {
    return arena->New<DataframeScan>(std::move(projected),
                                     dataframe_->row_count(), spec.direction);
  }

  FlexVector<SortedScan::Search> searches;
  FlexVector<IndexScan::Equality> equalities;
  FlexVector<uint32_t> eq_cols;
  for (const BoundSearchCondition& cond : spec.conditions) {
    const dataframe::Column* col = keep_col(cond.table_col);
    std::optional<SortedScan::Search::Kind> kind =
        SortedSearchKind(*col, cond.op);
    if (kind && equalities.empty()) {
      searches.push_back(SortedScan::Search{col, *kind, cond.op, cond.param});
    } else {
      equalities.push_back(
          IndexScan::Equality{col, cond.param, cond.op.Is<In>()});
      eq_cols.push_back(cond.table_col);
    }
  }
  if (!equalities.empty()) {
    PERFETTO_DCHECK(spec.direction.Is<Forwards>());
    return arena->New<IndexScan>(
        std::move(projected),
        FindMatchingIndex(*dataframe_,
                          base::Span<const uint32_t>(
                              eq_cols.data(), eq_cols.data() + eq_cols.size()))
            .Copy(),
        std::move(equalities), std::move(searches), dataframe_->string_pool());
  }
  return arena->New<SortedScan>(std::move(projected), dataframe_->row_count(),
                                std::move(searches), dataframe_->string_pool(),
                                spec.direction);
}

}  // namespace perfetto::trace_processor::core::exec
