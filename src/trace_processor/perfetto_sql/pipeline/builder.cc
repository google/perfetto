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

#include "src/trace_processor/perfetto_sql/pipeline/builder.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_macros.h"
#include "perfetto/ext/base/status_or.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/exec/chunk_table.h"
#include "src/trace_processor/core/exec/expression.h"
#include "src/trace_processor/core/exec/functions.h"
#include "src/trace_processor/core/exec/hash_aggregate.h"
#include "src/trace_processor/core/exec/join.h"
#include "src/trace_processor/core/exec/tree_accumulate.h"
#include "src/trace_processor/perfetto_sql/pipeline/aggregate.h"
#include "src/trace_processor/perfetto_sql/pipeline/expression.h"
#include "src/trace_processor/perfetto_sql/pipeline/filter_placement.h"
#include "src/trace_processor/perfetto_sql/pipeline/literal.h"
#include "src/trace_processor/perfetto_sql/pipeline/logical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/operations/interval.h"
#include "src/trace_processor/perfetto_sql/pipeline/operations/join.h"
#include "src/trace_processor/perfetto_sql/pipeline/operations/relational.h"
#include "src/trace_processor/perfetto_sql/pipeline/operations/scan.h"
#include "src/trace_processor/perfetto_sql/pipeline/operations/tree.h"
#include "src/trace_processor/perfetto_sql/pipeline/operations/window.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_passes.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_types.h"

namespace perfetto::trace_processor::pipeline {
namespace {

std::vector<ColumnId> AddAggregates(
    LogicalPlan* plan,
    base::Span<const Builder::AggregateItem> items,
    std::vector<Aggregate>* out_aggs) {
  auto count = static_cast<uint32_t>(items.size());
  out_aggs->resize(count);
  std::vector<ColumnId> out_cols;
  out_cols.reserve(count);
  for (uint32_t i = 0; i < count; ++i) {
    const Builder::AggregateItem& item = items[i];
    PERFETTO_CHECK(item.function->columns().size() == item.columns.size());
    PERFETTO_CHECK(item.function->arguments().constant.has_value() ==
                   item.constant.has_value());
    Aggregate agg;
    agg.function = item.function;
    agg.columns = item.columns;
    agg.constant = item.constant;
    agg.output = plan->AddColumn(item.name, item.function->output());
    (*out_aggs)[i] = agg;
    out_cols.push_back(agg.output);
  }
  return out_cols;
}

base::Status CheckKeyCount(size_t count) {
  if (count > core::exec::GroupTable::kMaxKeys) {
    return base::ErrStatus("more than %u key columns are not supported",
                           core::exec::GroupTable::kMaxKeys);
  }
  return base::OkStatus();
}

}  // namespace

Builder::Builder() : plan_(std::make_unique<LogicalPlan>()) {}
Builder::Builder(Builder&&) noexcept = default;
Builder& Builder::operator=(Builder&&) noexcept = default;
Builder::~Builder() = default;

NameId Builder::InternName(std::string_view text) {
  PERFETTO_CHECK(plan_ != nullptr);
  return plan_->names().Intern(text);
}

const std::string& Builder::NameText(NameId name) const {
  PERFETTO_CHECK(plan_ != nullptr);
  return plan_->names().text(name);
}

bool Builder::SameName(NameId a, NameId b) const {
  PERFETTO_CHECK(plan_ != nullptr);
  return plan_->names().Same(a, b);
}

PlanType Builder::ColumnType(ColumnId column) const {
  PERFETTO_CHECK(plan_ != nullptr);
  return plan_->columns()[column].type;
}

base::StatusOr<PlanType> Builder::CheckExprType(const Expr& expr) const {
  PERFETTO_CHECK(plan_ != nullptr);
  return pipeline::CheckExprType(*plan_, expr);
}

base::Status Builder::CheckCondition(const Expr& conjunct) const {
  PERFETTO_CHECK(plan_ != nullptr);
  return pipeline::CheckCondition(*plan_, conjunct);
}

Literal Builder::StringLiteral(std::string_view text) {
  PERFETTO_CHECK(plan_ != nullptr);
  return Literal::String(text);
}

Expr Builder::MakeExpr(base::Span<const core::exec::ExprStep> nodes,
                       base::Span<const Literal> literals) {
  PERFETTO_CHECK(plan_ != nullptr);
  Expr expr;
  expr.nodes.assign(nodes.begin(), nodes.end());
  expr.literals.assign(literals.begin(), literals.end());
  return expr;
}

Builder::ScanResult Builder::Scan(const core::dataframe::Dataframe& schema,
                                  base::Span<const uint32_t> column_indices) {
  PERFETTO_CHECK(plan_ != nullptr);
  PERFETTO_CHECK(!has_sql_scan_);
  auto count = static_cast<uint32_t>(column_indices.size());
  pipeline::Scan scan;
  scan.columns_ = std::vector<NamedColumn>(count);
  ScanDataframeArg source;
  source.index = next_arg_index_++;
  source.read.assign(column_indices.begin(), column_indices.end());
  std::vector<NamedColumn> out_cols;
  out_cols.reserve(count);
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t df_col = column_indices[i];
    NameId name = plan_->names().Intern(schema.column_names()[df_col]);
    ColumnId col_id =
        plan_->AddColumn(name, Scan::ColumnTypeFor(schema, df_col));
    NamedColumn named{name, col_id};
    scan.columns_[i] = named;
    out_cols.push_back(named);
  }
  scan.source_ = source;
  PlanNodeId node = plan_->AddNode(std::move(scan));
  return {Relation{node}, std::move(out_cols)};
}

Builder::ScanResult Builder::Scan(const core::dataframe::Dataframe& schema) {
  std::vector<uint32_t> indices;
  const std::vector<std::string>& names = schema.column_names();
  indices.reserve(names.size());
  for (uint32_t i = 0; i < names.size(); ++i) {
    if (!core::dataframe::IsHiddenColumn(names[i])) {
      indices.push_back(i);
    }
  }
  return Scan(schema, indices);
}

Builder::ScanResult Builder::ScanArg(uint32_t index,
                                     base::Span<const NameId> names) {
  PERFETTO_CHECK(plan_ != nullptr);
  pipeline::Scan scan;
  ScanDataframeArg source;
  source.index = index;
  std::vector<NamedColumn> out_cols;
  for (NameId name : names) {
    NamedColumn named{name, plan_->AddColumn(name, PlanType::Unknown())};
    scan.columns_.push_back(named);
    out_cols.push_back(named);
  }
  scan.source_ = source;
  PlanNodeId node = plan_->AddNode(std::move(scan));
  return {Relation{node}, std::move(out_cols)};
}

Builder::ScanResult Builder::ScanTable(const core::dataframe::Dataframe& schema,
                                       std::string_view table_name,
                                       base::Span<const TableColumn> columns) {
  PERFETTO_CHECK(plan_ != nullptr);
  auto count = static_cast<uint32_t>(columns.size());
  pipeline::Scan scan;
  scan.columns_ = std::vector<NamedColumn>(count);
  ScanDataframe source;
  source.name = std::string(table_name);
  source.read = std::vector<ScanDataframeColumn>(count);
  std::vector<NamedColumn> out_cols;
  out_cols.reserve(count);
  for (uint32_t i = 0; i < count; ++i) {
    const TableColumn& col = columns[i];
    NameId df_name = plan_->names().Intern(schema.column_names()[col.index]);
    ColumnId col_id =
        plan_->AddColumn(col.name, Scan::ColumnTypeFor(schema, col.index));
    NamedColumn named{col.name, col_id};
    scan.columns_[i] = named;
    source.read[i] = {col.index, df_name};
    out_cols.push_back(named);
  }
  scan.source_ = source;
  PlanNodeId node = plan_->AddNode(std::move(scan));
  return {Relation{node}, std::move(out_cols)};
}

Builder::ScanResult Builder::ScanChunkTable(
    const core::exec::ChunkTable& schema,
    std::string_view table_name,
    base::Span<const TableColumn> columns) {
  PERFETTO_CHECK(plan_ != nullptr);
  auto count = static_cast<uint32_t>(columns.size());
  pipeline::Scan scan;
  scan.columns_ = std::vector<NamedColumn>(count);
  pipeline::ScanChunkTable source;
  source.name = std::string(table_name);
  source.read = std::vector<ScanDataframeColumn>(count);
  std::vector<NamedColumn> out_cols;
  out_cols.reserve(count);
  base::Span<const core::exec::ChunkTableColumnSpec> specs = schema.columns();
  for (uint32_t i = 0; i < count; ++i) {
    const TableColumn& col = columns[i];
    NameId col_name = plan_->names().Intern(specs[col.index].name);
    ColumnId col_id =
        plan_->AddColumn(col.name, Scan::ColumnTypeFor(schema, col.index));
    NamedColumn named{col.name, col_id};
    scan.columns_[i] = named;
    source.read[i] = {col.index, col_name};
    out_cols.push_back(named);
  }
  scan.source_ = source;
  PlanNodeId node = plan_->AddNode(std::move(scan));
  return {Relation{node}, std::move(out_cols)};
}

Builder::ScanResult Builder::ScanSql(std::string_view sql,
                                     base::Span<const SqlColumn> columns) {
  PERFETTO_CHECK(plan_ != nullptr);
  PERFETTO_CHECK(next_arg_index_ == 0);
  has_sql_scan_ = true;
  auto count = static_cast<uint32_t>(columns.size());
  pipeline::Scan scan;
  scan.source_ = std::string(sql);
  scan.columns_ = std::vector<NamedColumn>(count);
  std::vector<NamedColumn> out_cols;
  out_cols.reserve(count);
  for (uint32_t i = 0; i < count; ++i) {
    const SqlColumn& col = columns[i];
    ColumnId col_id = plan_->AddColumn(col.name, col.type);
    NamedColumn named{col.name, col_id};
    scan.columns_[i] = named;
    out_cols.push_back(named);
  }
  PlanNodeId node = plan_->AddNode(std::move(scan));
  return {Relation{node}, std::move(out_cols)};
}

Builder::Relation Builder::Where(Relation input, std::vector<Expr> conjuncts) {
  PERFETTO_CHECK(plan_ != nullptr);
  if (conjuncts.empty()) {
    return input;
  }
  pipeline::Where where;
  where.conjuncts_ = std::move(conjuncts);
  return Relation{plan_->AddNode(std::move(where), {input.id})};
}

Builder::RelationWithColumns Builder::Compute(Relation input,
                                              std::vector<ComputeItem> items) {
  PERFETTO_CHECK(plan_ != nullptr);
  if (items.empty()) {
    return {input, {}};
  }
  auto count = static_cast<uint32_t>(items.size());
  std::vector<pipeline::Compute::Item> computed =
      std::vector<pipeline::Compute::Item>(count);
  std::vector<ColumnId> out_cols;
  out_cols.reserve(count);
  for (uint32_t i = 0; i < count; ++i) {
    const ComputeItem& item = items[i];
    ColumnId col_id = plan_->AddColumn(item.name, item.type);
    computed[i] = {col_id, item.expr};
    out_cols.push_back(col_id);
  }
  PlanNodeId node =
      plan_->AddNode(pipeline::Compute(std::move(computed)), {input.id});
  return {Relation{node}, std::move(out_cols)};
}

base::StatusOr<Builder::Relation> Builder::Distinct(
    Relation input,
    base::Span<const ColumnId> keys) {
  PERFETTO_CHECK(plan_ != nullptr);
  if (keys.empty()) {
    return input;
  }
  RETURN_IF_ERROR(CheckKeyCount(keys.size()));
  pipeline::Distinct distinct;
  distinct.columns_.assign(keys.begin(), keys.end());
  return Relation{plan_->AddNode(std::move(distinct), {input.id})};
}

base::StatusOr<Builder::RelationWithColumns> Builder::Aggregate(
    Relation input,
    base::Span<const ColumnId> keys,
    base::Span<const AggregateItem> aggregates) {
  PERFETTO_CHECK(plan_ != nullptr);
  RETURN_IF_ERROR(CheckKeyCount(keys.size()));
  AggregateStage stage;
  stage.keys_.assign(keys.begin(), keys.end());
  std::vector<ColumnId> out_cols =
      AddAggregates(plan_.get(), aggregates, &stage.aggregates_);
  PlanNodeId node = plan_->AddNode(std::move(stage), {input.id});
  return RelationWithColumns{Relation{node}, std::move(out_cols)};
}

base::StatusOr<Builder::Relation> Builder::Join(
    Relation left,
    Relation right,
    core::exec::JoinSpec::Kind kind,
    base::Span<const ColumnId> left_keys,
    base::Span<const ColumnId> right_keys,
    base::Span<const ColumnId> outputs) {
  PERFETTO_CHECK(plan_ != nullptr);
  PERFETTO_CHECK(!left_keys.empty() && left_keys.size() == right_keys.size());
  RETURN_IF_ERROR(CheckKeyCount(left_keys.size()));
  JoinDef def{kind,
              {{left_keys.begin(), left_keys.end()},
               {right_keys.begin(), right_keys.end()}},
              {outputs.begin(), outputs.end()}};
  return Relation{
      plan_->AddNode(pipeline::Join(std::move(def)), {left.id, right.id})};
}

Builder::Relation Builder::OrderBy(Relation input, std::vector<SortKey> keys) {
  PERFETTO_CHECK(plan_ != nullptr);
  if (keys.empty()) {
    return input;
  }
  pipeline::OrderBy order;
  order.keys_.assign(keys.begin(), keys.end());
  return Relation{plan_->AddNode(std::move(order), {input.id})};
}

Builder::Relation Builder::Limit(Relation input,
                                 int64_t count,
                                 int64_t offset) {
  PERFETTO_CHECK(plan_ != nullptr);
  pipeline::Limit limit;
  limit.count_ = count;
  limit.offset_ = offset;
  return Relation{plan_->AddNode(std::move(limit), {input.id})};
}

base::StatusOr<Builder::Relation> Builder::LimitPer(
    Relation input,
    base::Span<const ColumnId> keys,
    int64_t count,
    int64_t offset) {
  PERFETTO_CHECK(plan_ != nullptr);
  PERFETTO_CHECK(!keys.empty());
  RETURN_IF_ERROR(CheckKeyCount(keys.size()));
  pipeline::LimitPer limit;
  limit.columns_.assign(keys.begin(), keys.end());
  limit.count_ = count;
  limit.offset_ = offset;
  return Relation{plan_->AddNode(std::move(limit), {input.id})};
}

Builder::RelationWithColumns Builder::TreeAccumulate(
    Relation input,
    TreeDirection direction,
    ColumnId node,
    ColumnId parent,
    base::Span<const AggregateItem> aggregates) {
  PERFETTO_CHECK(plan_ != nullptr);
  pipeline::TreeAccumulate acc;
  acc.direction_ = direction;
  acc.node_column_ = node;
  acc.parent_column_ = parent;
  std::vector<ColumnId> out_cols =
      AddAggregates(plan_.get(), aggregates, &acc.aggregates_);
  PlanNodeId node_id = plan_->AddNode(std::move(acc), {input.id});
  return {Relation{node_id}, std::move(out_cols)};
}

base::StatusOr<Builder::RelationWithColumns> Builder::TreeKeyPaths(
    Relation input,
    ColumnId node,
    ColumnId parent,
    base::Span<const ColumnId> keys,
    NameId path_name,
    NameId parent_path_name) {
  PERFETTO_CHECK(plan_ != nullptr);
  RETURN_IF_ERROR(CheckKeyCount(keys.size()));
  pipeline::TreeKeyPaths paths;
  paths.node_column_ = node;
  paths.parent_column_ = parent;
  paths.keys_.assign(keys.begin(), keys.end());
  paths.path_ = plan_->AddColumn(path_name, core::Int64{});
  paths.parent_path_ = plan_->AddColumn(parent_path_name, core::Int64{});
  ColumnId path = paths.path_;
  ColumnId parent_path = paths.parent_path_;
  PlanNodeId node_id = plan_->AddNode(std::move(paths), {input.id});
  return RelationWithColumns{Relation{node_id}, {path, parent_path}};
}

Builder::RelationWithColumns Builder::GraphTree(
    Relation nodes,
    ColumnId node,
    base::Span<const ColumnId> carried,
    Relation edges,
    ColumnId source,
    ColumnId target,
    Relation seeds,
    ColumnId seed,
    core::exec::GraphTreeSpec::Kind kind,
    NameId parent_name) {
  PERFETTO_CHECK(plan_ != nullptr);
  pipeline::GraphTree tree;
  tree.kind_ = kind;
  tree.node_ = node;
  tree.carried_.assign(carried.begin(), carried.end());
  tree.source_ = source;
  tree.target_ = target;
  tree.seed_ = seed;
  tree.parent_ = plan_->AddColumn(parent_name, core::Int64{});
  ColumnId parent = tree.parent_;
  PlanNodeId node_id =
      plan_->AddNode(std::move(tree), {nodes.id, edges.id, seeds.id});
  return {Relation{node_id}, {parent}};
}

base::StatusOr<Builder::RelationWithColumns> Builder::IntervalIntersect(
    base::Span<const IntervalOperand> operands,
    NameId ts_name,
    NameId dur_name) {
  PERFETTO_CHECK(plan_ != nullptr && !operands.empty());
  RETURN_IF_ERROR(CheckKeyCount(operands[0].keys.size()));
  auto count = static_cast<uint32_t>(operands.size());
  pipeline::IntervalIntersect isect;
  isect.ts_ = plan_->AddColumn(ts_name, core::Int64{});
  isect.dur_ = plan_->AddColumn(dur_name, core::Int64{});
  isect.operands_ = std::vector<pipeline::IntervalIntersect::Operand>(count);
  std::vector<PlanNodeId> children;
  children.reserve(count);
  for (uint32_t i = 0; i < count; ++i) {
    const IntervalOperand& op = operands[i];
    isect.operands_[i] = {
        op.ts, op.dur, std::vector<ColumnId>(op.keys.begin(), op.keys.end()),
        std::vector<ColumnId>(op.carried.begin(), op.carried.end())};
    children.push_back(op.relation.id);
  }
  std::vector<ColumnId> columns = {isect.ts_, isect.dur_};
  PlanNodeId node_id = plan_->AddNode(std::move(isect), children);
  return RelationWithColumns{Relation{node_id}, std::move(columns)};
}

base::StatusOr<Builder::RelationWithColumns> Builder::IntervalKeyOverlapping(
    Relation input,
    ColumnId ts,
    ColumnId dur,
    base::Span<const ColumnId> keys,
    NameId key_name) {
  PERFETTO_CHECK(plan_ != nullptr);
  RETURN_IF_ERROR(CheckKeyCount(keys.size()));
  pipeline::IntervalKeyOverlapping stage;
  stage.ts_ = ts;
  stage.dur_ = dur;
  stage.keys_.assign(keys.begin(), keys.end());
  stage.key_ = plan_->AddColumn(key_name, core::Int64{});
  ColumnId key = stage.key_;
  PlanNodeId node_id = plan_->AddNode(std::move(stage), {input.id});
  return RelationWithColumns{Relation{node_id}, {key}};
}

base::StatusOr<Builder::RelationWithColumns> Builder::IntervalFlatten(
    Relation input,
    ColumnId ts,
    ColumnId dur,
    base::Span<const ColumnId> keys,
    base::Span<const AggregateItem> aggregates,
    NameId ts_name,
    NameId dur_name) {
  PERFETTO_CHECK(plan_ != nullptr);
  RETURN_IF_ERROR(CheckKeyCount(keys.size()));
  pipeline::IntervalFlatten flatten;
  flatten.ts_ = ts;
  flatten.dur_ = dur;
  flatten.keys_.assign(keys.begin(), keys.end());
  std::vector<ColumnId> agg_cols =
      AddAggregates(plan_.get(), aggregates, &flatten.aggregates_);
  flatten.out_ts_ = plan_->AddColumn(ts_name, core::Int64{});
  flatten.out_dur_ = plan_->AddColumn(dur_name, core::Int64{});
  std::vector<ColumnId> columns = {flatten.out_ts_, flatten.out_dur_};
  columns.insert(columns.end(), agg_cols.begin(), agg_cols.end());
  PlanNodeId node_id = plan_->AddNode(std::move(flatten), {input.id});
  return RelationWithColumns{Relation{node_id}, std::move(columns)};
}

base::StatusOr<Builder::RelationWithColumns> Builder::IntervalFillGaps(
    Relation input,
    ColumnId ts,
    ColumnId dur,
    base::Span<const ColumnId> keys,
    Relation background,
    ColumnId bg_ts,
    ColumnId bg_dur,
    base::Span<const ColumnId> bg_keys,
    base::Span<const FillGapsOutput> outputs) {
  PERFETTO_CHECK(plan_ != nullptr);
  RETURN_IF_ERROR(CheckKeyCount(keys.size()));
  auto count = static_cast<uint32_t>(outputs.size());
  pipeline::IntervalFillGaps fill;
  fill.ts_ = ts;
  fill.dur_ = dur;
  fill.keys_.assign(keys.begin(), keys.end());
  fill.background_ts_ = bg_ts;
  fill.background_dur_ = bg_dur;
  fill.background_keys_.assign(bg_keys.begin(), bg_keys.end());
  fill.outputs_ = std::vector<pipeline::IntervalFillGaps::Output>(count);
  std::vector<ColumnId> out_cols;
  out_cols.reserve(count);
  for (uint32_t i = 0; i < count; ++i) {
    const FillGapsOutput& out = outputs[i];
    ColumnId col_id = plan_->AddColumn(out.name, out.type);
    fill.outputs_[i] = {col_id, out.input, out.background};
    out_cols.push_back(col_id);
  }
  PlanNodeId node_id =
      plan_->AddNode(std::move(fill), {input.id, background.id});
  return RelationWithColumns{Relation{node_id}, std::move(out_cols)};
}

base::StatusOr<Builder::RelationWithColumns> Builder::Window(
    Relation input,
    base::Span<const ColumnId> partition,
    base::Span<const SortKey> order,
    NameId name,
    const core::exec::WindowCall& call,
    const std::optional<Literal>& constant) {
  PERFETTO_CHECK(plan_ != nullptr);
  RETURN_IF_ERROR(CheckKeyCount(partition.size()));
  pipeline::Window window;
  window.partition_.assign(partition.begin(), partition.end());
  window.order_.assign(order.begin(), order.end());
  ColumnId value = plan_->AddColumn(name, ColumnType(call.column));
  window.calls_.push_back({call, constant, value});
  PlanNodeId node_id = plan_->AddNode(std::move(window), {input.id});
  return RelationWithColumns{Relation{node_id}, {value}};
}

base::StatusOr<Builder::RelationWithColumns> Builder::WindowAggregate(
    Relation input,
    base::Span<const ColumnId> partition,
    base::Span<const SortKey> order,
    base::Span<const AggregateItem> items) {
  PERFETTO_CHECK(plan_ != nullptr);
  RETURN_IF_ERROR(CheckKeyCount(partition.size()));
  RETURN_IF_ERROR(CheckKeyCount(order.size()));
  pipeline::Window window;
  window.partition_.assign(partition.begin(), partition.end());
  window.order_.assign(order.begin(), order.end());
  std::vector<ColumnId> columns =
      AddAggregates(plan_.get(), items, &window.aggregates_);
  PlanNodeId node_id = plan_->AddNode(std::move(window), {input.id});
  return RelationWithColumns{Relation{node_id}, std::move(columns)};
}

base::StatusOr<Builder::RelationWithColumns> Builder::IntervalsFromEvents(
    Relation input,
    ColumnId ts,
    base::Span<const ColumnId> keys,
    std::optional<ColumnId> close,
    NameId dur_name) {
  PERFETTO_CHECK(plan_ != nullptr);
  RETURN_IF_ERROR(CheckKeyCount(keys.size()));
  pipeline::IntervalsFromEvents events;
  events.ts_ = ts;
  events.keys_.assign(keys.begin(), keys.end());
  events.close_ = close;
  events.dur_ = plan_->AddColumn(dur_name, core::Int64{});
  ColumnId dur = events.dur_;
  PlanNodeId node_id = plan_->AddNode(std::move(events), {input.id});
  return RelationWithColumns{Relation{node_id}, {dur}};
}

PreparedStatement Builder::Finish(Relation root,
                                  base::Span<const NamedColumn> outputs) {
  PERFETTO_CHECK(plan_ != nullptr);
  plan_->SetRoot(root.id);
  plan_->output().assign(outputs.begin(), outputs.end());
  for (const NamedColumn& out : outputs) {
    PERFETTO_CHECK(out.id < plan_->columns().size());
  }
  SimplifyOuterJoins(*plan_);
  PlaceFilters(*plan_);
  PruneColumns(*plan_);
  return PreparedStatement(std::move(plan_));
}

PreparedStatement Builder::Finish(Relation root,
                                  base::Span<const ColumnId> outputs) {
  std::vector<NamedColumn> named;
  for (ColumnId col : outputs) {
    PERFETTO_CHECK(col < plan_->columns().size());
    named.push_back(NamedColumn{plan_->columns()[col].name, col});
  }
  return Finish(root, named);
}

}  // namespace perfetto::trace_processor::pipeline
