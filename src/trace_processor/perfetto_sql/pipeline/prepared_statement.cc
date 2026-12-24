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

#include "src/trace_processor/perfetto_sql/pipeline/prepared_statement.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/status_macros.h"
#include "perfetto/ext/base/status_or.h"
#include "perfetto/ext/base/string_utils.h"
#include "src/trace_processor/perfetto_sql/pipeline/logical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/operation_registry.h"
#include "src/trace_processor/perfetto_sql/pipeline/output_properties.h"
#include "src/trace_processor/perfetto_sql/pipeline/physical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/pipeline_sql.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_serialization.h"

namespace perfetto::trace_processor::pipeline {
namespace {

base::StatusOr<BoundPlan> BindAndPlan(LogicalPlan plan,
                                      bool require_table_stamp,
                                      const ExecutionContext& ctx,
                                      const LoweringContext& lowering) {
  PERFETTO_CHECK(ctx.pool != nullptr);
  if (require_table_stamp && !ctx.plan_key) {
    return base::ErrStatus(
        "Pipeline: stamped statement requires a PlanKey for execution");
  }
  const PlanKey* key = require_table_stamp ? ctx.plan_key : nullptr;
  ASSIGN_OR_RETURN(BoundPlan bound, BindPlan(std::move(plan), ctx.catalog, key,
                                             ctx.args, ctx.pool));
  RETURN_IF_ERROR(RunBoundPasses(&bound, lowering));
  return std::move(bound);
}

base::StatusOr<std::unique_ptr<PhysicalPlan>> BindAndLower(
    LogicalPlan plan,
    bool require_table_stamp,
    const ExecutionContext& ctx,
    LoweringContext::SparseOutputs sparse_outputs,
    LoweringContext::SortedOutputs sorted_outputs) {
  LoweringContext lowering;
  lowering.pool = ctx.pool;
  lowering.sparse_outputs = sparse_outputs;
  lowering.sorted_outputs = sorted_outputs;
  ASSIGN_OR_RETURN(
      BoundPlan bound,
      BindAndPlan(std::move(plan), require_table_stamp, ctx, lowering));
  std::unique_ptr<PhysicalPlan> physical = Lower(&bound, lowering);
  RETURN_IF_ERROR(bound.status);
  return std::move(physical);
}

}  // namespace

PreparedStatement::PreparedStatement(std::unique_ptr<LogicalPlan> plan,
                                     bool require_table_stamp)
    : plan_(std::move(plan)), require_table_stamp_(require_table_stamp) {}

PreparedStatement::PreparedStatement(PreparedStatement&&) noexcept = default;
PreparedStatement& PreparedStatement::operator=(PreparedStatement&&) noexcept =
    default;
PreparedStatement::~PreparedStatement() = default;

std::string PreparedStatement::Serialize() const {
  return SerializePlan(*plan_);
}

PreparedStatement PreparedStatement::Deserialize(std::string_view bytes) {
  return PreparedStatement(
      std::make_unique<LogicalPlan>(DeserializePlanUnstamped(bytes)),
      /*require_table_stamp=*/false);
}

std::string PreparedStatement::Serialize(const PlanKey& key) const {
  return SerializePlan(*plan_, &key);
}

base::StatusOr<PreparedStatement> PreparedStatement::Deserialize(
    std::string_view bytes,
    const PlanKey& key) {
  ASSIGN_OR_RETURN(LogicalPlan plan, DeserializePlanBytes(bytes, key));
  return PreparedStatement(std::make_unique<LogicalPlan>(std::move(plan)),
                           /*require_table_stamp=*/true);
}

base::StatusOr<BatchIterator> PreparedStatement::Execute(
    const ExecutionContext& ctx) const& {
  ASSIGN_OR_RETURN(std::unique_ptr<PhysicalPlan> physical,
                   BindAndLower(ClonePlan(*plan_), require_table_stamp_, ctx,
                                LoweringContext::ExpandSparse{},
                                LoweringContext::CopySorted{}));
  return BatchIterator(std::move(physical));
}

base::StatusOr<BatchIterator> PreparedStatement::Execute(
    const ExecutionContext& ctx) && {
  ASSIGN_OR_RETURN(std::unique_ptr<PhysicalPlan> physical,
                   BindAndLower(std::move(*plan_), require_table_stamp_, ctx,
                                LoweringContext::ExpandSparse{},
                                LoweringContext::CopySorted{}));
  return BatchIterator(std::move(physical));
}

base::StatusOr<RowIterator> PreparedStatement::ExecuteRows(
    const ExecutionContext& ctx) const& {
  ASSIGN_OR_RETURN(std::unique_ptr<PhysicalPlan> physical,
                   BindAndLower(ClonePlan(*plan_), require_table_stamp_, ctx,
                                LoweringContext::LendSparse{},
                                LoweringContext::SortedInPlace{}));
  return RowIterator(std::move(physical));
}

base::StatusOr<RowIterator> PreparedStatement::ExecuteRows(
    const ExecutionContext& ctx) && {
  ASSIGN_OR_RETURN(std::unique_ptr<PhysicalPlan> physical,
                   BindAndLower(std::move(*plan_), require_table_stamp_, ctx,
                                LoweringContext::LendSparse{},
                                LoweringContext::SortedInPlace{}));
  return RowIterator(std::move(physical));
}

base::StatusOr<StatementEstimate> PreparedStatement::Estimate(
    const ExecutionContext& ctx) && {
  LoweringContext lowering;
  lowering.pool = ctx.pool;
  ASSIGN_OR_RETURN(
      BoundPlan bound,
      BindAndPlan(std::move(*plan_), require_table_stamp_, ctx, lowering));
  const OutputProperties& root = bound.planned[bound.plan.root()].output;
  return StatementEstimate{root.estimate, root.ReturnCost()};
}

uint32_t PreparedStatement::column_count() const {
  return static_cast<uint32_t>(plan_->output().size());
}

const std::string& PreparedStatement::column_name(uint32_t index) const {
  return plan_->names().text(plan_->output()[index].name);
}

bool PreparedStatement::HasSqlSources() const {
  for (const PlanNode& node : plan_->nodes()) {
    if (node.operation().HasSqlSource()) {
      return true;
    }
  }
  return false;
}

base::StatusOr<std::string> PreparedStatement::ToSqliteSql(
    const PlanKey& key) && {
  LogicalPlan plan = std::move(*plan_);
  if (plan.output().size() > kMaxPipelineColumns) {
    return base::ErrStatus("A pipeline can output at most %u columns, not %zu",
                           kMaxPipelineColumns, plan.output().size());
  }
  std::vector<std::string> columns;
  for (uint32_t i = 0; i < plan.output().size(); ++i) {
    columns.push_back(
        "c" + std::to_string(i) + " AS " +
        QuoteIdentifier(plan.names().text(plan.output()[i].name)));
  }
  PlanWithDataframeArgs moved = MoveSqlSourcesToDataframeArgs(std::move(plan));
  std::string arguments =
      "X'" + base::ToHex(SerializePlan(moved.plan, &key)) + "'";
  if (!moved.args.empty()) {
    std::vector<std::string> dataframes;
    for (const std::string& arg : moved.args) {
      dataframes.push_back("(" + arg + ")");
    }
    // A subquery, so SQLite builds the list once rather than on every filter.
    arguments += ", (SELECT " + std::string(kDataframesFunction) + "(" +
                 base::Join(dataframes, ", ") + "))";
  }
  return "SELECT " + base::Join(columns, ", ") + " FROM " + kPipelineFunction +
         "(" + arguments + ")";
}

}  // namespace perfetto::trace_processor::pipeline
