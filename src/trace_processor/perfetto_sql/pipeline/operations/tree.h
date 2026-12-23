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

#ifndef SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_OPERATIONS_TREE_H_
#define SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_OPERATIONS_TREE_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "perfetto/base/status.h"
#include "src/trace_processor/core/exec/tree_accumulate.h"
#include "src/trace_processor/perfetto_sql/pipeline/aggregate.h"
#include "src/trace_processor/perfetto_sql/pipeline/logical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_types.h"

namespace perfetto::trace_processor::pipeline {

class Lowering;
class PlanNode;
struct BoundPlan;

// `|> TREE ACCUMULATE UP | DOWN agg AS name, ...`. Appends one column per
// aggregate.
class TreeAccumulate final : public PlanOperation {
 public:
  static const OperationRegistration kRegistration;

 private:
  friend class Builder;
  // Test-only formatting; keep payload details out of the public interface.
  friend class LogicalPlanFormatter;

  // PlanOperation implementation. Dispatch goes through the base interface.
  std::optional<uint32_t> Prune(std::vector<bool>* needed) override;
  // Runs two independent folds over one tree in the order its rows already walk
  // it, so only one of them reorders the rows: a fold directly on a fold in the
  // opposite direction over the same tree, reading none of its outputs.
  void Rewrite(BoundPlan*,
               PlanNodeId self,
               const LoweringContext&) const override;
  InputNeeds Needs(uint32_t input) const override;
  OutputProperties Derive(DeriveContext&) const override;
  void Lower(Lowering*, const PlanNode&) const override;
  void Serialize(PlanCodec&) override;

  // Whether this fold, directly on `below`, can run before it instead: they
  // walk the same tree in opposite directions and this reads none of
  // `below`'s outputs.
  bool CommutesWith(const TreeAccumulate& below) const;

  const OperationRegistration& registration() const override;

  TreeDirection direction_ = TreeUp{};
  // The logical id/parent_id columns describing the input tree.
  ColumnId node_column_ = 0;
  ColumnId parent_column_ = 0;
  std::vector<Aggregate> aggregates_;
};

class Lowering;
class PlanNode;

// `|> TREE KEY PATHS BY col, ... AS (key, parent_key)`. Appends each node's
// path key and its parent's.
class TreeKeyPaths final : public PlanOperation {
 public:
  static const OperationRegistration kRegistration;

 private:
  friend class Builder;
  // Test-only formatting; keep payload details out of the public interface.
  friend class LogicalPlanFormatter;

  // PlanOperation implementation. Dispatch goes through the base interface.
  std::optional<uint32_t> Prune(std::vector<bool>* needed) override;
  InputNeeds Needs(uint32_t input) const override;
  OutputProperties Derive(DeriveContext&) const override;
  void Lower(Lowering*, const PlanNode&) const override;
  void Serialize(PlanCodec&) override;

  const OperationRegistration& registration() const override;

  // The logical id/parent_id columns describing the input tree.
  ColumnId node_column_ = 0;
  ColumnId parent_column_ = 0;
  std::vector<ColumnId> keys_;
  ColumnId path_ = 0;
  ColumnId parent_path_ = 0;
};

class Lowering;
class PlanNode;

// `GRAPH BFS | DFS | DOMINATOR TREE NODES rel EDGES rel FROM rel`. A source:
// the rows are the nodes reachable from the seeds, each with the id of its
// parent in the tree. The children are the nodes, the edges and the seeds.
class GraphTree final : public PlanOperation {
 public:
  static const OperationRegistration kRegistration;

 private:
  friend class Builder;
  // Test-only formatting; keep payload details out of the public interface.
  friend class LogicalPlanFormatter;

  // PlanOperation implementation. Dispatch goes through the base interface.
  std::optional<uint32_t> Prune(std::vector<bool>* needed) override;
  void Rewrite(BoundPlan*,
               PlanNodeId self,
               const LoweringContext&) const override;
  InputNeeds Needs(uint32_t input) const override;
  OutputProperties Derive(DeriveContext&) const override;
  void Lower(Lowering*, const PlanNode&) const override;
  void Serialize(PlanCodec&) override;
  const OperationRegistration& registration() const override;

  core::exec::GraphTreeSpec::Kind kind_ = core::exec::GraphTreeSpec::Bfs{};
  ColumnId node_ = 0;
  // The node columns passed on to the rows out, in the nodes' order.
  std::vector<ColumnId> carried_;
  ColumnId source_ = 0;
  ColumnId target_ = 0;
  ColumnId seed_ = 0;
  // The parent's id, which no input owns.
  ColumnId parent_ = 0;
  // Set by Rewrite when an ORDER BY on EDGES can be satisfied without a global
  // sort that scrambles `source_`.
  core::exec::GraphTreeSpec::TargetOrder target_order_ =
      core::exec::GraphTreeSpec::TargetOrder::kNone;
  std::vector<SortKey> edge_order_;
};

}  // namespace perfetto::trace_processor::pipeline

#endif  // SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_OPERATIONS_TREE_H_
