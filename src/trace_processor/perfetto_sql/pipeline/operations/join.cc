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

#include "src/trace_processor/perfetto_sql/pipeline/operations/join.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "perfetto/ext/base/span.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/join.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/perfetto_sql/pipeline/join_planner.h"
#include "src/trace_processor/perfetto_sql/pipeline/join_regions.h"
#include "src/trace_processor/perfetto_sql/pipeline/physical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_serialization.h"

namespace perfetto::trace_processor::pipeline {

namespace ex = core::exec;

constexpr OperationRegistration Join::kRegistration{13, &MakeOperation<Join>};

std::optional<uint32_t> Join::Prune(std::vector<bool>* needed) {
  def_.outputs.erase(std::remove_if(def_.outputs.begin(), def_.outputs.end(),
                                    [&](ColumnId c) { return !(*needed)[c]; }),
                     def_.outputs.end());
  for (ColumnId key : def_.keys[0]) {
    (*needed)[key] = true;
  }
  for (ColumnId key : def_.keys[1]) {
    (*needed)[key] = true;
  }
  return std::nullopt;
}

bool Join::IsRightColumn(ColumnId column) const {
  auto has = [column](base::Span<const ColumnId> columns) {
    return std::find(columns.begin(), columns.end(), column) != columns.end();
  };
  return has(def_.outputs) || has(def_.keys[1]);
}

std::optional<uint32_t> Join::MovesCondition(ColumnId column) const {
  if (!IsRightColumn(column)) {
    return 0;
  }
  if (def_.kind == ex::JoinSpec::Kind::kInner) {
    return 1;
  }
  return std::nullopt;
}

std::vector<ColumnId> Join::RejectedNulls() const {
  if (def_.kind != ex::JoinSpec::Kind::kInner) {
    return {};
  }
  std::vector<ColumnId> out = def_.keys[0];
  out.insert(out.end(), def_.keys[1].begin(), def_.keys[1].end());
  return out;
}

void Join::RejectNulls(ColumnId column) {
  // A left join's unmatched rows have nulls in every right column.
  if (IsRightColumn(column)) {
    def_.kind = ex::JoinSpec::Kind::kInner;
  }
}

std::vector<std::vector<InputColumn>> Join::CommonTypes() const {
  // Keys are compared across the two sides, so each pair must have one type.
  std::vector<std::vector<InputColumn>> common;
  for (size_t k = 0; k < def_.keys[0].size(); ++k) {
    common.push_back({{0, def_.keys[0][k]}, {1, def_.keys[1][k]}});
  }
  return common;
}

std::vector<ColumnId> Join::Stored(const OutputProperties& input,
                                   uint32_t side) const {
  if (side == 1) {
    return def_.outputs;
  }
  std::vector<ColumnId> columns;
  for (const OutputProperties::Column& column : input.columns) {
    columns.push_back(column.id);
  }
  return columns;
}

join_planner::JoinSide Join::SideOf(const OutputProperties& input,
                                    uint32_t side) const {
  join_planner::JoinSide out;
  if (input.estimate) {
    out.rows = input.estimate->estimated();
  }
  out.width = static_cast<double>(Stored(input, side).size());
  const std::vector<ColumnId>& keys = def_.keys[side];
  const OutputProperties::ColumnStats* stats = input.StatsOf(keys[0]);
  out.sequence = keys.size() == 1 && stats && stats->sequence;
  out.unique = std::any_of(keys.begin(), keys.end(),
                           [&](ColumnId k) { return input.IsUnique(k); });
  return out;
}

void Join::Rewrite(BoundPlan* bound,
                   PlanNodeId self,
                   const LoweringContext& context) const {
  LogicalPlan& plan = bound->plan;
  std::vector<const JoinDef*> joins;
  for (const PlanNode& node : plan.nodes()) {
    joins.push_back(node.Is<Join>() ? &node.Cast<Join>().def_ : nullptr);
  }
  std::vector<RebuiltJoin> rebuilt = PlanJoinRegion(*bound, self, joins);
  if (rebuilt.empty()) {
    ChooseBuildInput(bound, self);
    return;
  }
  // The sweep plans the root itself once this returns.
  for (RebuiltJoin& r : rebuilt) {
    PlanNode& node = plan.nodes()[r.node];
    node.SetOperation(plan.arena().New<Join>(std::move(r.join)));
    node.children() = {r.children[0], r.children[1]};
    bound->planned[r.node].build_input = r.build_input;
    if (r.node != self) {
      PlanNodeInputs(bound, r.node, context);
    }
  }
}

void Join::ChooseBuildInput(BoundPlan* bound, PlanNodeId self) const {
  PlannedNode& planned = bound->planned[self];
  planned.build_input = 1;
  if (def_.kind != ex::JoinSpec::Kind::kInner) {
    return;
  }
  const std::vector<PlanNodeId>& children =
      bound->plan.nodes()[self].children();
  const OutputProperties& left = bound->planned[children[0]].output;
  const OutputProperties& right = bound->planned[children[1]].output;
  if (!left.estimate || !right.estimate) {
    return;
  }
  planned.build_input =
      join_planner::ChooseBuildSide(SideOf(left, 0), SideOf(right, 1));
}

OutputProperties Join::Derive(DeriveContext& c) const {
  uint32_t build_side = c.bound().planned[c.self()].build_input;
  const OutputProperties& probe = c.input(1 - build_side);
  const OutputProperties& build = c.input(build_side);
  OutputProperties out;
  // Rounds keep the probe's order and uniqueness only if each key has one row.
  const std::vector<ColumnId>& build_keys = def_.keys[build_side];
  bool fans_out = std::none_of(build_keys.begin(), build_keys.end(),
                               [&](ColumnId k) { return build.IsUnique(k); });
  if (def_.kind == ex::JoinSpec::Kind::kLeft) {
    // A left join outputs a batch's unmatched rows after its matched ones, so
    // the output has no known order.
    out.columns = probe.columns;
    out.full_batches = false;
  } else {
    out = probe;
    out.DropRows();
    if (fans_out) {
      out.arrangements.clear();
      out.unique.clear();
    }
  }
  for (ColumnId column : Stored(build, build_side)) {
    out.columns.push_back(c.ColumnOf(column));
  }
  out.estimate = Estimate(c.input(0), c.input(1));
  return out;
}

std::optional<core::RowModel> Join::Estimate(
    const OutputProperties& left,
    const OutputProperties& right) const {
  if (!left.estimate || !right.estimate) {
    return std::nullopt;
  }
  const core::RowModel& l = *left.estimate;
  const core::RowModel& r = *right.estimate;
  join_planner::Graph graph;
  graph.relations = {{l.estimated(), l.max(), 0}, {r.estimated(), r.max(), 0}};
  std::vector<join_planner::JoinEquality> equalities;
  for (uint32_t i = 0; i < def_.keys[0].size(); ++i) {
    std::array<double, 2> distinct{left.DistinctValues(def_.keys[0][i]),
                                   right.DistinctValues(def_.keys[1][i])};
    double domain =
        join_planner::Domain(distinct, std::min(l.estimated(), r.estimated()));
    equalities.push_back({i, domain, {0, 1}});
  }
  double rows = join_planner::EstimateJoinRows(graph, def_.kind, l.estimated(),
                                               r.estimated(), equalities);
  // A unique key on one side gives each row of the other at most one match.
  auto unique = [&](const OutputProperties& side, uint32_t input) {
    return std::any_of(def_.keys[input].begin(), def_.keys[input].end(),
                       [&](ColumnId k) { return side.IsUnique(k); });
  };
  double max = unique(right, 1)  ? l.max()
               : unique(left, 0) ? r.max()
                                 : l.max() * r.max();
  if (def_.kind == ex::JoinSpec::Kind::kLeft) {
    max = std::max(max, l.max());
  }
  return core::RowModel(max, std::min(rows, max));
}

void Join::Lower(Lowering* c, const PlanNode& node) const {
  uint32_t build_side = c->QueryBuildInput(node);
  c->LowerInput(node, 1 - build_side);
  // The build side runs as its own side pipeline, which ends in the join's
  // build.
  Lowering& build = c->AddSidePipeline();
  build.LowerInput(node, build_side);
  // The build side stores only the columns the join outputs.
  core::FlexVector<uint32_t> keys;
  for (ColumnId key : def_.keys[build_side]) {
    keys.push_back(build.QueryPosition(key));
  }
  std::vector<ColumnId> stored = Stored(build.QueryRows(), build_side);
  core::BitVector unread =
      core::BitVector::CreateWithSize(build.QueryRows().columns.size(), true);
  auto outputs =
      core::FlexVector<ex::JoinSpec::Output>::CreateWithSize(stored.size());
  for (size_t i = 0; i < stored.size(); ++i) {
    uint32_t position = build.QueryPosition(stored[i]);
    unread.clear(position);
    const PlanType& type = build.QueryRows().columns[position].type;
    outputs[i] = {position,
                  type.storage().value_or(core::StorageType{core::Int64{}})};
  }
  uint32_t build_pipeline = build.FinishSide(
      c->New<ex::JoinBuild>(std::move(keys), std::move(unread)));
  core::FlexVector<uint32_t> probe_keys;
  for (ColumnId key : def_.keys[1 - build_side]) {
    probe_keys.push_back(c->QueryPosition(key));
  }
  ex::JoinSpec spec{def_.kind, std::move(probe_keys), build_pipeline,
                    std::move(outputs)};
  c->AddOperator(c->New<ex::Join>(std::move(spec)));
}

void Join::Serialize(PlanCodec& c) {
  c.Pod(&def_.kind);
  c.Vec(&def_.keys[0]);
  c.Vec(&def_.keys[1]);
  c.Vec(&def_.outputs);
}

const OperationRegistration& Join::registration() const {
  return kRegistration;
}

}  // namespace perfetto::trace_processor::pipeline
