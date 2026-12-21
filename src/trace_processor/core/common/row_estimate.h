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

#ifndef SRC_TRACE_PROCESSOR_CORE_COMMON_ROW_ESTIMATE_H_
#define SRC_TRACE_PROCESSOR_CORE_COMMON_ROW_ESTIMATE_H_

#include <cstdint>
#include <optional>

#include "src/trace_processor/core/common/duplicate_types.h"

// How many rows a query is expected to produce as it filters them: the rules
// a planner uses to estimate, shared by everything which plans queries.
namespace perfetto::trace_processor::core {

// Values an IN list of unknown size matches, as SQLite's whereLoopAddBtree
// assumes.
inline constexpr double kAssumedInListSize = 25;

// The number of rows flowing into or out of an operation.
struct RowEstimate {
  // The most rows there can possibly be.
  uint32_t max = 0;

  // The number of rows the planner expects.
  uint32_t estimated = 0;

  bool operator==(const RowEstimate& o) const {
    return max == o.max && estimated == o.estimated;
  }
};

// Tracks how many rows are left as operations are applied. Counts are
// doubles, as a join can make more rows than a uint32_t holds.
class RowModel {
 public:
  explicit RowModel(double row_count)
      : max_(row_count), estimated_(row_count) {}
  RowModel(double max, double estimated) : max_(max), estimated_(estimated) {}

  RowEstimate rows() const {
    return {static_cast<uint32_t>(max_), static_cast<uint32_t>(estimated_)};
  }
  double max() const { return max_; }
  double estimated() const { return estimated_; }

  // Filters whose selectivity we cannot reason about keep half the rows.
  void ApplyNonEqualityFilter();
  void ApplyEqualityFilter(DuplicateState duplicate_state,
                           double estimated_distinct);
  // `values` is the length of the list, or kAssumedInListSize if not known.
  void ApplyInFilter(DuplicateState duplicate_state,
                     double estimated_distinct,
                     double values);
  void ApplyOneRow();
  void ApplyZeroRows();
  void ApplyLimitOffset(double limit, double offset);

  // Later selective filters no longer share a base with earlier ones.
  void ResetSelectiveBase() { selective_base_.reset(); }

 private:
  void SetSelectiveBase();

  double max_;
  double estimated_;

  // Row count before the first selective (equality/IN) filter was applied.
  // Used to avoid compounding the selectivity of multiple such filters: only
  // the most selective one determines the estimate.
  std::optional<double> selective_base_;
};

}  // namespace perfetto::trace_processor::core

#endif  // SRC_TRACE_PROCESSOR_CORE_COMMON_ROW_ESTIMATE_H_
