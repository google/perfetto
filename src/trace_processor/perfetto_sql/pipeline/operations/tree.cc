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

#include "src/trace_processor/perfetto_sql/pipeline/operations/tree.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "perfetto/base/logging.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/tree_accumulate.h"
#include "src/trace_processor/perfetto_sql/pipeline/operations/relational.h"
#include "src/trace_processor/perfetto_sql/pipeline/physical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_serialization.h"

namespace perfetto::trace_processor::pipeline {
namespace ex = core::exec;

constexpr OperationRegistration TreeAccumulate::kRegistration{
    1, &MakeOperation<TreeAccumulate>};

std::optional<uint32_t> TreeAccumulate::Prune(std::vector<bool>* needed) {
  PruneAggregates(&aggregates_, needed);

  // A fold with nothing left to compute can go entirely. Checking that the
  // input is a valid tree is not something a fold promises on its own.
  if (aggregates_.empty()) {
    return 0;
  }

  // Otherwise it needs the tree's structure and the columns it aggregates.
  const auto& acc = *this;
  (*needed)[acc.node_column_] = true;
  (*needed)[acc.parent_column_] = true;
  return std::nullopt;
}

InputNeeds TreeAccumulate::Needs(uint32_t) const {
  InputNeeds needs;
  needs.stage = "TREE ACCUMULATE";
  needs.tree_walk =
      InputNeeds::TreeWalk{node_column_, parent_column_, direction_};
  AddAggregateNeeds(aggregates_, &needs);
  return needs;
}

OutputProperties TreeAccumulate::Derive(DeriveContext& c) const {
  OutputProperties out = c.input(0);
  out.open_sort.reset();
  AddAggregateColumns(aggregates_, c, &out);
  return out;
}

bool TreeAccumulate::CommutesWith(const TreeAccumulate& below) const {
  if (direction_ == below.direction_ || node_column_ != below.node_column_ ||
      parent_column_ != below.parent_column_) {
    return false;
  }
  for (const Aggregate& agg : aggregates_) {
    for (const Aggregate& out : below.aggregates_) {
      if (std::count(agg.columns.begin(), agg.columns.end(), out.output)) {
        return false;
      }
    }
  }
  return true;
}

void TreeAccumulate::Rewrite(BoundPlan* bound,
                             PlanNodeId self,
                             const LoweringContext& context) const {
  std::vector<PlanNode>& nodes = bound->plan.nodes();
  PlanNode& node = nodes[self];
  PlanNodeId below_id = node.children()[0];
  PlanNode& below = nodes[below_id];
  if (!below.Is<TreeAccumulate>() ||
      !CommutesWith(below.Cast<TreeAccumulate>())) {
    return;
  }
  // If the rows already walk the tree, the fold in that direction goes first
  // and reuses the walk.
  std::optional<TreeDirection> walk =
      bound->planned[below.children()[0]].output.TreeWalk(node_column_,
                                                          parent_column_);
  if (walk && !(below.Cast<TreeAccumulate>().direction_ == *walk)) {
    node.SwapOperation(&below);
    PlanNodeInputs(bound, below_id, context);
  }
}

void TreeAccumulate::Lower(Lowering* c, const PlanNode& node) const {
  const auto& acc = *this;
  c->LowerInput(node, 0);
  const OutputProperties::Tree& tree = *c->QueryRows().tree;
  // One operator folds every aggregate, appending their columns in order.
  ex::TreeAccumulateSpec spec{c->QueryPosition(tree.node_number),
                              c->QueryPosition(tree.parent_number),
                              {}};
  for (const Aggregate& agg : acc.aggregates_) {
    spec.aggregates.push_back(LowerAggregate(c, agg));
  }
  if (acc.direction_.Is<TreeUp>()) {
    c->AddOperator(c->New<ex::TreeAccumulateUp>(std::move(spec)));
  } else {
    c->AddOperator(c->New<ex::TreeAccumulateDown>(std::move(spec)));
  }
}

const OperationRegistration& TreeAccumulate::registration() const {
  return kRegistration;
}

void TreeAccumulate::Serialize(PlanCodec& c) {
  c.Pod(&direction_);
  c.Pod(&node_column_);
  c.Pod(&parent_column_);
  SerializeAggregates(c, &aggregates_);
}

namespace ex = core::exec;

constexpr OperationRegistration TreeKeyPaths::kRegistration{
    12, &MakeOperation<TreeKeyPaths>};

std::optional<uint32_t> TreeKeyPaths::Prune(std::vector<bool>* needed) {
  // As with TREE ACCUMULATE, unread outputs skip the stage and its checks.
  if (!(*needed)[path_] && !(*needed)[parent_path_]) {
    return 0;
  }
  (*needed)[node_column_] = true;
  (*needed)[parent_column_] = true;
  for (ColumnId key : keys_) {
    (*needed)[key] = true;
  }
  return std::nullopt;
}

InputNeeds TreeKeyPaths::Needs(uint32_t) const {
  InputNeeds needs;
  needs.stage = "TREE KEY PATHS";
  needs.tree_walk =
      InputNeeds::TreeWalk{node_column_, parent_column_, TreeDown{}};
  return needs;
}

OutputProperties TreeKeyPaths::Derive(DeriveContext& c) const {
  OutputProperties out = c.input(0);
  out.open_sort.reset();
  out.columns.push_back(c.ColumnOf(path_));
  out.columns.push_back(c.ColumnOf(parent_path_));
  std::vector<ColumnId> determined;
  determined.reserve(1 + keys_.size());
  determined.push_back(parent_path_);
  for (ColumnId key : keys_) {
    determined.push_back(key);
  }
  out.dense_keys.push_back({path_, std::move(determined)});
  return out;
}

void TreeKeyPaths::Lower(Lowering* c, const PlanNode& node) const {
  c->LowerInput(node, 0);
  const OutputProperties::Tree& tree = *c->QueryRows().tree;
  ex::TreeKeyPathsSpec spec{c->QueryPosition(tree.node_number),
                            c->QueryPosition(tree.parent_number),
                            {}};
  for (ColumnId key : keys_) {
    spec.key_columns.push_back(c->QueryPosition(key));
  }
  c->AddOperator(c->New<ex::TreeKeyPaths>(std::move(spec)));
}

const OperationRegistration& TreeKeyPaths::registration() const {
  return kRegistration;
}

void TreeKeyPaths::Serialize(PlanCodec& c) {
  c.Pod(&node_column_);
  c.Pod(&parent_column_);
  c.Vec(&keys_);
  c.Pod(&path_);
  c.Pod(&parent_path_);
}

namespace ex = core::exec;

constexpr OperationRegistration GraphTree::kRegistration{
    9, &MakeOperation<GraphTree>};

std::optional<uint32_t> GraphTree::Prune(std::vector<bool>* needed) {
  carried_.erase(std::remove_if(carried_.begin(), carried_.end(),
                                [&](ColumnId id) { return !(*needed)[id]; }),
                 carried_.end());
  (*needed)[node_] = true;
  (*needed)[source_] = true;
  (*needed)[target_] = true;
  (*needed)[seed_] = true;
  return std::nullopt;
}

void GraphTree::Rewrite(BoundPlan* bound,
                        PlanNodeId self,
                        const LoweringContext&) const {
  std::vector<PlanNode>& nodes = bound->plan.nodes();
  PlanNode& node = nodes[self];
  PlanNodeId edge_id = node.children()[1];
  if (!nodes[edge_id].Is<OrderBy>()) {
    return;
  }
  const std::vector<SortKey>& keys = nodes[edge_id].Cast<OrderBy>().keys();
  if (keys.empty() || keys[0].column == source_) {
    return;
  }
  auto& gt = node.Cast<GraphTree>();
  if (keys.size() == 1 && keys[0].column == target_) {
    gt.target_order_ = keys[0].descending
                           ? ex::GraphTreeSpec::TargetOrder::kDescending
                           : ex::GraphTreeSpec::TargetOrder::kAscending;
  } else {
    gt.edge_order_ = keys;
  }
  node.children()[1] = nodes[edge_id].children()[0];
}

InputNeeds GraphTree::Needs(uint32_t input) const {
  // Ids are compared across the inputs as integers.
  InputNeeds needs;
  if (input == 0) {
    needs.types_first.push_back({node_, core::Int64{}, false});
  } else if (input == 1) {
    needs.types_first.push_back({source_, core::Int64{}, false});
    needs.types_first.push_back({target_, core::Int64{}, false});
    if (!edge_order_.empty()) {
      needs.arranged = OutputProperties::Arrangement{{source_}, edge_order_};
    }
  } else {
    needs.types_first.push_back({seed_, core::Int64{}, false});
  }
  return needs;
}

OutputProperties GraphTree::Derive(DeriveContext& c) const {
  OutputProperties out;
  for (ColumnId id : carried_) {
    out.columns.push_back(c.ColumnOf(id));
  }
  out.columns.push_back(c.ColumnOf(parent_));
  OutputProperties::Column node_number = c.NewColumn();
  OutputProperties::Column parent_number = c.NewColumn();
  out.columns.push_back(node_number);
  out.columns.push_back(parent_number);
  out.tree = OutputProperties::Tree{node_, parent_, TreeDown{}, node_number.id,
                                    parent_number.id};
  return out;
}

void GraphTree::Lower(Lowering* c, const PlanNode& node) const {
  const auto& children = node.children();
  PERFETTO_DCHECK(!c->has_source());
  PERFETTO_DCHECK(children.size() == 3);

  // Nothing may reorder the seeds or edges: their order picks between equally
  // good parents.
  Lowering& nodes = c->AddSidePipeline();
  nodes.LowerInput(node, 0);
  Lowering& edges = c->AddSidePipeline();
  edges.LowerInput(node, 1);
  Lowering& seeds = c->AddSidePipeline();
  seeds.LowerInput(node, 2);

  ex::GraphTreeSpec spec;
  spec.kind = kind_;
  spec.node_column = nodes.QueryPosition(node_);
  for (ColumnId id : carried_) {
    spec.retained_columns.push_back(nodes.QueryPosition(id));
  }
  spec.nodes = nodes.FinishSide();
  spec.source_column = edges.QueryPosition(source_);
  spec.target_column = edges.QueryPosition(target_);
  spec.edges = edges.FinishSide();
  spec.target_order = target_order_;
  spec.seed_column = seeds.QueryPosition(seed_);
  spec.seeds = seeds.FinishSide();

  c->SetSource(c->New<ex::GraphTree>(std::move(spec)));
}

const OperationRegistration& GraphTree::registration() const {
  return kRegistration;
}

void GraphTree::Serialize(PlanCodec& c) {
  c.Pod(&kind_);
  c.Pod(&node_);
  c.Vec(&carried_);
  c.Pod(&source_);
  c.Pod(&target_);
  c.Pod(&seed_);
  c.Pod(&parent_);
}

}  // namespace perfetto::trace_processor::pipeline
