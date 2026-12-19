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

#ifndef SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_OPERATIONS_WHERE_H_
#define SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_OPERATIONS_WHERE_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include "perfetto/base/status.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/param_value.h"
#include "src/trace_processor/perfetto_sql/pipeline/expression.h"
#include "src/trace_processor/perfetto_sql/pipeline/literal.h"
#include "src/trace_processor/perfetto_sql/pipeline/logical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/operation_registry.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_types.h"

namespace perfetto::trace_processor {
class StringPool;
}  // namespace perfetto::trace_processor

namespace perfetto::trace_processor::pipeline {

class Lowering;
class PlanNode;
struct BoundPlan;
struct LoweringContext;

// `|> WHERE condition`: predicates (see WherePredicate) first, then the rest.
class Where final : public PlanOperation {
 public:
  static const OperationRegistration kRegistration;

  // Adds a WHERE testing `conjuncts` above the root of `plan`.
  static void AddToPlan(LogicalPlan* plan, std::vector<Expr> conjuncts);

  // Removes the conjuncts `take` holds for, and returns them as a WHERE.
  Where Take(const std::function<bool(const Expr&)>& take);
  void Append(Where other);
  bool empty() const { return conjuncts_.empty(); }

 private:
  friend class Builder;
  // Test-only formatting; keep payload details out of the public interface.
  friend class LogicalPlanFormatter;

  // PlanOperation implementation. Dispatch goes through the base interface.
  std::optional<uint32_t> Prune(std::vector<bool>* needed) override;
  // Moves the predicates a scan directly below can answer into it, so it finds
  // the rows by searching its dataframe instead of testing every row. A WHERE
  // left with nothing to test is dropped.
  void Rewrite(BoundPlan*,
               PlanNodeId self,
               const LoweringContext&) const override;
  InputNeeds Needs(uint32_t input) const override;
  std::optional<uint32_t> MovesCondition(ColumnId) const override { return 0; }
  std::vector<ColumnId> RejectedNulls() const override;
  bool IsRowWise() const override { return true; }
  bool FiltersRows() const override { return true; }
  OutputProperties Derive(DeriveContext&) const override;
  void Lower(Lowering*, const PlanNode&) const override;
  void Serialize(PlanCodec&) override;

  const OperationRegistration& registration() const override;

  std::vector<Expr> conjuncts_;
};

}  // namespace perfetto::trace_processor::pipeline

#endif  // SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_OPERATIONS_WHERE_H_
