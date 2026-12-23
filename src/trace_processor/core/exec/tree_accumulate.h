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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_TREE_ACCUMULATE_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_TREE_ACCUMULATE_H_

#include <cstdint>
#include <memory>

#include "perfetto/base/status.h"
#include "src/trace_processor/core/exec/aggregate_function.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/util/flex_vector.h"

namespace perfetto::trace_processor::core::exec {

// The columns holding the tree structure, and the aggregates folded along
// it. Node and parent columns must be flat, non-null Uint32 columns.
struct TreeAccumulateSpec {
  uint32_t node_column = 0;
  uint32_t parent_column = 1;
  FlexVector<AggregateCall> aggregates;
};

// Aggregates each node's row with the rows of everything below it.
//
// Requires rows child first, so every descendant has been seen when the node
// arrives. Subtrees may be interleaved: DFS post-order is not required.
// Input columns are preserved and one Int64 column is appended for each
// aggregate.
class TreeAccumulateUp final : public Transform {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }
  void DescribeColumns(StepColumns* out) const override {
    out->reads = {spec_.node_column, spec_.parent_column};
    DescribeAggregateReads(spec_.aggregates, out);
    out->added = static_cast<uint32_t>(spec_.aggregates.size());
  }

  explicit TreeAccumulateUp(TreeAccumulateSpec);

  OperatorState* MakeState(Context& context) const override;
  bool Process(RowBatch&, OperatorState&) const override;

 private:
  friend class PipelineFormatter;

  TreeAccumulateSpec spec_;
  AggregateSet aggregates_;
};

// Aggregates each node's row with the rows of everything above it.
//
// Requires rows parent first, so every ancestor has been totalled when the node
// arrives. Input columns are preserved and one Int64 column is appended for
// each aggregate.
class TreeAccumulateDown final : public Transform {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }
  void DescribeColumns(StepColumns* out) const override {
    out->reads = {spec_.node_column, spec_.parent_column};
    DescribeAggregateReads(spec_.aggregates, out);
    out->added = static_cast<uint32_t>(spec_.aggregates.size());
  }

  explicit TreeAccumulateDown(TreeAccumulateSpec);

  OperatorState* MakeState(Context& context) const override;
  bool Process(RowBatch&, OperatorState&) const override;

 private:
  friend class PipelineFormatter;

  TreeAccumulateSpec spec_;
  AggregateSet aggregates_;
};

// The columns holding the tree structure, and the columns the paths are made
// of. Node and parent columns must be flat, non-null Uint32 columns.
struct TreeKeyPathsSpec {
  uint32_t node_column = 0;
  uint32_t parent_column = 1;
  FlexVector<uint32_t> key_columns;
};

// Numbers each node by its root-to-node path of the key columns: two nodes get
// the same number when their parents do and they agree on the key columns.
// Numbers are dense and given out in the order paths are first seen.
//
// Requires rows parent first. Input columns are preserved and two Int64 columns
// are appended: the node's number, and its parent's, null for a root.
class TreeKeyPaths final : public Transform {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }
  void DescribeColumns(StepColumns* out) const override {
    out->reads = FlexVector<uint32_t>::CopyOf(spec_.key_columns);
    out->reads.push_back(spec_.node_column);
    out->reads.push_back(spec_.parent_column);
    out->added = 2;
  }

  explicit TreeKeyPaths(TreeKeyPathsSpec);

  OperatorState* MakeState(Context& context) const override;
  bool Process(RowBatch&, OperatorState&) const override;

 private:
  friend class PipelineFormatter;

  TreeKeyPathsSpec spec_;
};

struct GraphTreeSpec {
  struct Bfs {};
  struct Dfs {};
  struct Dominator {};
  using Kind = base::TypeSet<Bfs, Dfs, Dominator>;
  Kind kind{Bfs{}};

  // The nodes: one row each, with a distinct Int64 id. The retained columns
  // are what each node's row out carries.
  // The plan pipeline streaming them in (see Pipelines).
  uint32_t nodes = 0;
  uint32_t node_column = 0;
  FlexVector<uint32_t> retained_columns;

  // The edges, from the node in `source_column` to the node in
  // `target_column`, both Int64.
  uint32_t edges = 0;
  uint32_t source_column = 0;
  uint32_t target_column = 0;

  // If set, sorts each node's outgoing edges by target node id after
  // building the adjacency list, avoiding a global sort that scrambles src.
  enum class TargetOrder : uint8_t { kNone, kAscending, kDescending };
  TargetOrder target_order = TargetOrder::kNone;

  // The nodes the tree grows from, by Int64 id.
  uint32_t seeds = 0;
  uint32_t seed_column = 0;
};

// GRAPH BFS | DFS | DOMINATOR TREE: the tree a graph reduces to over the nodes
// reachable from the seeds.
//
// Every input is read in full first. A node without an id, or two nodes with
// the same id, is an error. An edge or seed which names no node, or holds no
// value, is ignored, so the nodes can be a subset of the graph the edges
// describe. The seeds, and each node's edges, are taken in the order they
// arrive, which is how a caller chooses between equally good parents.
//
//  - BFS: every seed is a root. A node's parent is the first node searched
//    which has an edge to it.
//  - DFS: a search starts from each seed in turn which is not yet reached, so
//    a seed reached from an earlier one is not a root. A node's parent is the
//    node it was reached from.
//  - DOMINATOR: every seed is a root. A node's parent is its immediate
//    dominator, as though one more node had an edge to every seed.
//
// One row is emitted per node in the tree, parents before their children: the
// retained columns of the node's row, then the parent's id as an Int64, null
// for a root, then two Uint32 columns numbering the rows out from zero, of the
// row and of its parent's row, kNoNode for a root. The numbers are what the
// tree operators read, as though from TreeNumberNodes.
class GraphTree final : public Source {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }

  explicit GraphTree(GraphTreeSpec);

  OperatorState* MakeState(Context& context) const override;
  bool GetData(RowBatch&, OperatorState&) const override;
  void Rewind(OperatorState&) const override;

 private:
  friend class PipelineFormatter;

  struct State;

  // Reads every input and builds the tree, in the order its rows go out.
  base::Status Build(State&) const;

  GraphTreeSpec spec_;
};

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_TREE_ACCUMULATE_H_
