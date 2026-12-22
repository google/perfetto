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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_INTERVALS_FROM_EVENTS_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_INTERVALS_FROM_EVENTS_H_

#include <cstdint>
#include <optional>
#include <utility>

#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"

namespace perfetto::trace_processor::core::exec {

struct IntervalsFromEventsSpec {
  // Flat Int64, sorted within each lane.
  uint32_t ts_column = 0;
  // Numbers each row's lane. Without one, all rows are in one lane.
  std::optional<uint32_t> group_column;
  // Flat Int64: where a lane's last event ends. Without one, it never ends.
  std::optional<uint32_t> close_column;
};

// Every input row with a dur to the next event in its lane. Each batch is held
// until the next row shows whether its last event is its lane's last.
class IntervalsFromEvents final : public Operator {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }
  void DescribeColumns(StepColumns* out) const override {
    out->keeps = StepColumns::Keeps::kAll;
    out->added = 1;
    out->reads.push_back(spec_.ts_column);
    if (spec_.group_column) {
      out->reads.push_back(*spec_.group_column);
    }
    if (spec_.close_column) {
      out->reads.push_back(*spec_.close_column);
    }
  }

  explicit IntervalsFromEvents(IntervalsFromEventsSpec spec)
      : spec_(std::move(spec)) {}

  OperatorState* MakeState(Context& context) const override;
  OpResult Execute(const RowBatch&, RowBatch&, OperatorState&) const override;
  OpResult Finish(RowBatch&, OperatorState&) const override;

 private:
  friend class PipelineFormatter;

  struct State;

  // The dur of the last event seen, as its lane's last.
  int64_t LastDur(const State&) const;

  // Outputs the batch held, with its dur column.
  void OutputHeld(RowBatch& out, State&) const;

  IntervalsFromEventsSpec spec_;
};

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_INTERVALS_FROM_EVENTS_H_
