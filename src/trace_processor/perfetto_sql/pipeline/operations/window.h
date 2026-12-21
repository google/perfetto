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

#ifndef SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_OPERATIONS_WINDOW_H_
#define SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_OPERATIONS_WINDOW_H_

#include <cstdint>
#include <optional>
#include <vector>

#include "src/trace_processor/core/exec/functions.h"
#include "src/trace_processor/perfetto_sql/pipeline/aggregate.h"
#include "src/trace_processor/perfetto_sql/pipeline/literal.h"
#include "src/trace_processor/perfetto_sql/pipeline/logical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_types.h"

namespace perfetto::trace_processor::pipeline {

class Lowering;
class PlanNode;

// Each row with a value read from the rows of its partition, sorted by order_.
class Window final : public PlanOperation {
 public:
  static const OperationRegistration kRegistration;

 private:
  friend class Builder;

  std::optional<uint32_t> Prune(std::vector<bool>* needed) override;
  InputNeeds Needs(uint32_t input) const override;
  std::vector<std::vector<InputColumn>> CommonTypes() const override;
  OutputProperties Derive(DeriveContext&) const override;
  void Lower(Lowering*, const PlanNode&) const override;
  void Serialize(PlanCodec&) override;
  const OperationRegistration& registration() const override;

  std::vector<ColumnId> partition_;
  std::vector<SortKey> order_;
  // Its columns are the plan's. The default is read on the row itself where the
  // row read is outside the partition.
  core::exec::WindowCall call_;
  // The constant argument given, which its function is bound to once planned.
  std::optional<Literal> constant_;
  ColumnId value_ = 0;
};

class Lowering;
class PlanNode;

// Each row with aggregates of the rows of its partition, up to and including
// those which tie with it on order_: of all of them without an order_.
class WindowAggregate final : public PlanOperation {
 public:
  static const OperationRegistration kRegistration;

 private:
  friend class Builder;

  std::optional<uint32_t> Prune(std::vector<bool>* needed) override;
  InputNeeds Needs(uint32_t input) const override;
  OutputProperties Derive(DeriveContext&) const override;
  void Lower(Lowering*, const PlanNode&) const override;
  void Serialize(PlanCodec&) override;
  const OperationRegistration& registration() const override;

  std::vector<ColumnId> partition_;
  std::vector<SortKey> order_;
  std::vector<Aggregate> aggregates_;
};

}  // namespace perfetto::trace_processor::pipeline

#endif  // SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_OPERATIONS_WINDOW_H_
