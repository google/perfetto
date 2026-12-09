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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_FILTER_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_FILTER_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/exec/context.h"
#include "src/trace_processor/core/exec/expression.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/selection.h"
#include "src/trace_processor/core/util/flex_vector.h"

namespace perfetto::trace_processor::core::exec {

// Keeps the rows of each batch which pass every condition, then every
// program, by narrowing its selection.
//
// A condition compares a column with a run's param, cast for it, exactly as a
// dataframe's filter does.
//
// A program is an integer condition, such as an OR, true unless it is zero.
class Filter final : public Transform {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }
  void DescribeColumns(StepColumns* out) const override;

  struct Condition {
    uint32_t column = 0;
    Op op{Eq{}};
    // The param compared with. Unused by IS [NOT] NULL.
    uint32_t param = 0;
  };

  // `pool` holds the strings of the columns and programs, and must outlive
  // the filter.
  Filter(FlexVector<Condition> conditions,
         const StringPool* pool,
         std::vector<ExprProgram> programs = {});

  OperatorState* MakeState(Context& context) const override;
  bool Process(RowBatch& batch, OperatorState& state) const override;

 private:
  friend class PipelineFormatter;

  struct State : OperatorState {
    explicit State(Context& context) : OperatorState(context) {}
    // The batch rows still kept, increasing.
    std::array<uint32_t, kMaxBatchRows>& rows =
        NewForState<std::array<uint32_t, kMaxBatchRows>>();
    // By batch row, the values of a sparse column or a sequence at the rows
    // kept.
    std::array<uint64_t, kMaxBatchRows>& sparse_values =
        NewForState<std::array<uint64_t, kMaxBatchRows>>();
    // By program, what computes it.
    std::vector<ExprEvaluator*>& evaluators =
        NewForState<std::vector<ExprEvaluator*>>();
  };

  void KeepConditions(RowBatch& batch, State& state) const;
  bool KeepPrograms(RowBatch& batch, State& state) const;

  FlexVector<Condition> conditions_;
  std::vector<ExprProgram> programs_;
  const StringPool* pool_;
};

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_FILTER_H_
