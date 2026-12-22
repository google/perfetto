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

#ifndef SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_OPERATIONS_LIMIT_PER_H_
#define SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_OPERATIONS_LIMIT_PER_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "perfetto/base/status.h"
#include "src/trace_processor/perfetto_sql/pipeline/logical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/operation_registry.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_types.h"

namespace perfetto::trace_processor::pipeline {

class Lowering;
class PlanNode;

// `|> LIMIT count [OFFSET skipped] PER columns`. For each group of rows equal
// in `columns`, skips its first `skipped` rows, then keeps up to `count` of
// them. Rows kept stay in the order they arrive. As in LIMIT, a negative
// count keeps every row and a negative offset skips none.
class LimitPer final : public PlanOperation {
 public:
  static const OperationRegistration kRegistration;

 private:
  friend class Builder;
  // Test-only formatting; keep payload details out of the public interface.
  friend class LogicalPlanFormatter;

  // PlanOperation implementation. Dispatch goes through the base interface.
  std::optional<uint32_t> Prune(std::vector<bool>* needed) override;
  std::optional<uint32_t> MovesCondition(ColumnId column) const override;
  OutputProperties Derive(DeriveContext&) const override;
  void Lower(Lowering*, const PlanNode&) const override;
  void Serialize(PlanCodec&) override;

  const OperationRegistration& registration() const override;

  std::vector<ColumnId> columns_;
  int64_t count_ = -1;
  int64_t offset_ = 0;
};

}  // namespace perfetto::trace_processor::pipeline

#endif  // SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_OPERATIONS_LIMIT_PER_H_
