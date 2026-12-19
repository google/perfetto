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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_LIMIT_PER_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_LIMIT_PER_H_

#include <cstdint>
#include <optional>

#include "src/trace_processor/core/exec/group_table.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/util/flex_vector.h"

namespace perfetto::trace_processor::core::exec {

class Context;

// Limit for each group of rows equal in `columns`: drops the first `offset`
// rows of each group, then keeps up to `limit` of them. Rows are compared as
// in GroupTable, and the rows kept stay in order.
//
// Rows are dropped by narrowing the selection, so nothing is copied. Each
// group stores its key and a count of its rows seen, so memory grows with the
// number of groups, not the number of rows. There can be at most kMaxColumns
// columns.
class LimitPer final : public Transform {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }
  void DescribeColumns(StepColumns* out) const override {
    out->reads = FlexVector<uint32_t>::CopyOf(columns_);
  }

  static constexpr uint32_t kMaxColumns = 64;

  // No `limit` keeps every row of a group after the offset.
  LimitPer(FlexVector<uint32_t> columns,
           std::optional<uint32_t> limit,
           uint32_t offset);

  OperatorState* MakeState(Context& context) const override;
  bool Process(RowBatch&, OperatorState&) const override;

 private:
  friend class PipelineFormatter;

  struct State : OperatorState {
    explicit State(Context& c) : OperatorState(c) {}

    // Every group seen so far, with the number of its rows seen as payload.
    GroupTable& groups = NewForRun<GroupTable>();

    // Scratch for one call: the group of each row, and the positions of the
    // rows kept.
    FlexVector<uint32_t>& row_groups = NewScratch<FlexVector<uint32_t>>();
    FlexVector<uint32_t>& kept = NewScratch<FlexVector<uint32_t>>();
  };

  FlexVector<uint32_t> columns_;
  std::optional<uint32_t> limit_;
  uint32_t offset_;
};

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_LIMIT_PER_H_
