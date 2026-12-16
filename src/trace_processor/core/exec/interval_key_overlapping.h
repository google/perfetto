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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_INTERVAL_KEY_OVERLAPPING_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_INTERVAL_KEY_OVERLAPPING_H_

#include "src/trace_processor/core/exec/interval_lanes.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"

namespace perfetto::trace_processor::core::exec {

// Numbers each interval by the unbroken span of time it is part of: two
// intervals of a lane get the same number when they overlap or abut, directly
// or through others. Numbers are dense and given out in row order.
//
// The input must be grouped by the lane's keys and ordered by ts within each
// group. Input columns are preserved and one Int64 column is appended: the
// span's number, null for a row without a ts or dur.
class IntervalKeyOverlapping final : public Transform {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }
  void DescribeColumns(StepColumns* out) const override {
    DescribeLaneReads(lanes_, out);
    out->added = 1;
  }

  explicit IntervalKeyOverlapping(IntervalLaneSpec);

  OperatorState* MakeState(Context& context) const override;
  bool Process(RowBatch&, OperatorState&) const override;

 private:
  friend class PipelineFormatter;

  IntervalLaneSpec lanes_;
};

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_INTERVAL_KEY_OVERLAPPING_H_
