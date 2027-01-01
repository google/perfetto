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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_INTERVAL_RESAMPLE_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_INTERVAL_RESAMPLE_H_

#include <cstdint>
#include <utility>

#include "src/trace_processor/core/exec/interval_lanes.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"

namespace perfetto::trace_processor::core::exec {

// For sorted, disjoint intervals, sum weight times duration per occupied
// period.
class IntervalResample final : public Operator {
 public:
  IntervalResample(IntervalLaneSpec lanes, uint32_t width, uint32_t weight)
      : lanes_(std::move(lanes)), width_(width), weight_(weight) {}

  static constexpr char kType = 0;
  const void* type() const override { return &kType; }
  void DescribeColumns(StepColumns* out) const override;
  OperatorState* MakeState(Context&) const override;
  OpResult Execute(const RowBatch&, RowBatch&, OperatorState&) const override;
  OpResult Finish(RowBatch&, OperatorState&) const override;

 private:
  friend class PipelineFormatter;
  struct State;

  IntervalLaneSpec lanes_;
  uint32_t width_;
  uint32_t weight_;
};

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_INTERVAL_RESAMPLE_H_
