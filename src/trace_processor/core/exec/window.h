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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_WINDOW_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_WINDOW_H_

#include <cstdint>
#include <optional>
#include <utility>

#include "src/trace_processor/core/exec/aggregate_function.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/window_function.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"

namespace perfetto::trace_processor::core::exec {

struct WindowSpec {
  // Numbers each row's partition. Without one, all rows are one partition.
  std::optional<uint32_t> group_column;
  FlexVector<WindowCall> calls;
  // Computed over the rows of the partition up to and including those which tie
  // with each row on `order_columns`: over all of them without any.
  FlexVector<AggregateCall> aggregates;
  FlexVector<uint32_t> order_columns;
};

// Holds the rows of each partition, then outputs them with a column per call,
// then one per aggregate.
class Window final : public Operator {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }
  void DescribeColumns(StepColumns* out) const override;
  void SetUnreadColumns(BitVector unread) override {
    unread_ = std::move(unread);
  }

  explicit Window(WindowSpec spec);

  OperatorState* MakeState(Context& context) const override;
  OpResult Execute(const RowBatch&, RowBatch&, OperatorState&) const override;
  OpResult Finish(RowBatch&, OperatorState&) const override;

 private:
  friend class PipelineFormatter;
  struct State;

  // Adds rows of the partition held into the states of their ties.
  bool Aggregate(const RowBatch& part, State&) const;
  // Where aggregate `a`'s states are, one for each of `ties`.
  GroupStates States(State&, uint32_t a, uint32_t ties, bool nulls) const;
  // Readies the partition held, now it has all its rows, to be output.
  bool StartEmit(State&) const;
  // Outputs the next batch of the partition held. False once it is all out.
  bool Emit(RowBatch& out, State&) const;
  void EmitCalls(RowBatch& out, State&, uint32_t first) const;
  void EmitAggregates(RowBatch& out, State&, uint32_t first) const;

  WindowSpec spec_;
  // Each aggregate's offset in a tie's `stride_` words of state.
  FlexVector<uint32_t> offsets_;
  uint32_t stride_ = 0;
  BitVector unread_;
};

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_WINDOW_H_
