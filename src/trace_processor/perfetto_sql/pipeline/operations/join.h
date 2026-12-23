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

#ifndef SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_OPERATIONS_JOIN_H_
#define SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_OPERATIONS_JOIN_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "src/trace_processor/core/exec/join.h"
#include "src/trace_processor/perfetto_sql/pipeline/join_planner.h"
#include "src/trace_processor/perfetto_sql/pipeline/join_regions.h"
#include "src/trace_processor/perfetto_sql/pipeline/logical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_types.h"

namespace perfetto::trace_processor::pipeline {

class Lowering;
class PlanNode;

// Joins each input row to every row of the right side whose keys are equal to
// its own, column by column.
//
// Children: the input, then the right side. See PlannedNode::build_input.
class Join final : public PlanOperation {
 public:
  static const OperationRegistration kRegistration;

  Join() = default;
  explicit Join(JoinDef def) : def_(std::move(def)) {}

 private:
  friend class Builder;

  std::optional<uint32_t> Prune(std::vector<bool>* needed) override;
  // Not a LEFT JOIN's right side, whose NULLs a condition above must see.
  std::optional<uint32_t> MovesCondition(ColumnId column) const override;
  std::vector<ColumnId> RejectedNulls() const override;
  void RejectNulls(ColumnId column) override;
  std::vector<std::vector<InputColumn>> CommonTypes() const override;
  void Rewrite(BoundPlan*,
               PlanNodeId self,
               const LoweringContext&) const override;
  OutputProperties Derive(DeriveContext&) const override;
  void Lower(Lowering*, const PlanNode&) const override;
  void Serialize(PlanCodec&) override;
  const OperationRegistration& registration() const override;

  void ChooseBuildInput(BoundPlan*, PlanNodeId self) const;
  bool TryPullFilterAbove(BoundPlan*,
                          PlanNodeId self,
                          const LoweringContext&) const;
  bool IsRightColumn(ColumnId column) const;
  // The columns of input `side` the join outputs, which building it stores.
  std::vector<ColumnId> Stored(const OutputProperties& input,
                               uint32_t side) const;
  std::optional<core::RowModel> Estimate(const OutputProperties& left,
                                         const OutputProperties& right) const;
  join_planner::JoinSide SideOf(const OutputProperties& input,
                                uint32_t side) const;

  JoinDef def_;
};

}  // namespace perfetto::trace_processor::pipeline

#endif  // SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_OPERATIONS_JOIN_H_
