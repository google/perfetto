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

#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"

namespace perfetto::trace_processor::core::exec {

struct WindowCall {
  // The value `offset` rows after (kLead) or before (kLag) the row.
  enum class Function : uint8_t { kLead, kLag };
  Function function = Function::kLead;
  uint32_t column = 0;
  uint32_t offset = 1;
  // Of `column`'s type, read on the row itself when out of the partition.
  std::optional<uint32_t> default_column;
};

struct WindowSpec {
  // Numbers each row's partition. Without one, all rows are one partition.
  std::optional<uint32_t> group_column;
  FlexVector<WindowCall> calls;
};

// Holds the rows of each partition, then outputs them with a column per call.
class Window final : public Operator {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }
  void DescribeColumns(StepColumns* out) const override;
  void SetUnreadColumns(BitVector unread) override {
    unread_ = std::move(unread);
  }

  explicit Window(WindowSpec spec) : spec_(std::move(spec)) {}

  OperatorState* MakeState(Context& context) const override;
  OpResult Execute(const RowBatch&, RowBatch&, OperatorState&) const override;
  OpResult Finish(RowBatch&, OperatorState&) const override;

 private:
  friend class PipelineFormatter;
  struct State;

  // Outputs the next batch of the partition held. False once it is all out.
  bool Emit(RowBatch& out, State&) const;

  WindowSpec spec_;
  BitVector unread_;
};

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_WINDOW_H_
