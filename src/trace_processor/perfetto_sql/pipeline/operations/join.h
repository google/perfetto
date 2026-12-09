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
#include <vector>

#include "src/trace_processor/core/exec/join.h"
#include "src/trace_processor/perfetto_sql/pipeline/logical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_types.h"

namespace perfetto::trace_processor::pipeline {

class Lowering;
class PlanNode;

// Joins each input row to every row of the build relation whose keys are
// equal to its own, column by column.
//
// The node has two children: the input, then the build relation.
class Join final : public PlanOperation {
 public:
  static const OperationRegistration kRegistration;

 private:
  friend class Builder;

  std::optional<uint32_t> Prune(std::vector<bool>* needed) override;
  // Not a LEFT JOIN's right side, whose NULLs a condition above must see.
  std::optional<uint32_t> MovesCondition(ColumnId column) const override;
  std::vector<std::vector<InputColumn>> CommonTypes() const override;
  OutputProperties Derive(DeriveContext&) const override;
  void Lower(Lowering*, const PlanNode&) const override;
  void Serialize(PlanCodec&) override;
  const OperationRegistration& registration() const override;

  core::exec::JoinSpec::Kind kind_ = core::exec::JoinSpec::Kind::kInner;
  // Each probe key is compared to the build key at the same index.
  std::vector<ColumnId> probe_keys_;
  std::vector<ColumnId> build_keys_;
  // The columns of the build relation to output, after the input's columns.
  std::vector<ColumnId> outputs_;
};

}  // namespace perfetto::trace_processor::pipeline

#endif  // SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_OPERATIONS_JOIN_H_
