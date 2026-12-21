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

#include "src/trace_processor/core/common/row_estimate.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "perfetto/base/logging.h"
#include "src/trace_processor/core/common/duplicate_types.h"

namespace perfetto::trace_processor::core {

namespace {

// Rows surviving a scalar equality filter on a HasDuplicates column with
// `estimated_distinct` distinct values (0 = unknown). With a known count, a
// uniform column keeps ~1/estimated_distinct of the rows; otherwise fall back
// to the data-blind heuristic.
double EqualityFilterRows(double row_count, double estimated_distinct) {
  if (estimated_distinct > 0) {
    return row_count / estimated_distinct;
  }
  return row_count / (2 * log2(row_count));
}

}  // namespace

void RowModel::ApplyNonEqualityFilter() {
  if (estimated_ > 1) {
    estimated_ = std::max(1.0, std::floor(estimated_ / 2));
  }
}

void RowModel::ApplyEqualityFilter(DuplicateState duplicate_state,
                                   double estimated_distinct) {
  if (duplicate_state.Is<NoDuplicates>()) {
    ApplyOneRow();
    return;
  }
  ApplyInFilter(duplicate_state, estimated_distinct, 1);
}

void RowModel::ApplyInFilter(DuplicateState duplicate_state,
                             double estimated_distinct,
                             double values) {
  if (estimated_ <= 1) {
    return;
  }
  // Estimate against the pre-selective-filter row count and keep the most
  // selective result: correlated filters on one scan shouldn't compound.
  SetSelectiveBase();
  double per_value =
      duplicate_state.Is<NoDuplicates>()
          ? 1
          : EqualityFilterRows(*selective_base_, estimated_distinct);
  double rows = std::min(*selective_base_, std::floor(per_value * values));
  estimated_ = std::min(estimated_, std::max(1.0, rows));
}

void RowModel::ApplyOneRow() {
  estimated_ = std::min(1.0, estimated_);
  max_ = std::min(1.0, max_);
}

void RowModel::ApplyZeroRows() {
  estimated_ = 0;
  max_ = 0;
}

void RowModel::ApplyLimitOffset(double limit, double offset) {
  max_ = std::min(limit, std::max(0.0, max_ - offset));
  estimated_ = std::min(max_, std::max(1.0, estimated_ - offset));
}

void RowModel::SetSelectiveBase() {
  if (!selective_base_) {
    selective_base_ = estimated_;
  }
}

}  // namespace perfetto::trace_processor::core
