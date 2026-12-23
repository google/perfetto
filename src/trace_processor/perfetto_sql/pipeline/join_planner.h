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

#ifndef SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_JOIN_PLANNER_H_
#define SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_JOIN_PLANNER_H_

#include <cstdint>
#include <optional>
#include <vector>

#include "perfetto/ext/base/span.h"
#include "src/trace_processor/core/exec/join.h"

// What pipelines choose about joins from estimates. See
// docs/design-docs/perfetto-sql-pipelines.md.
namespace perfetto::trace_processor::pipeline::join_planner {

struct JoinSide {
  double rows = 0;
  // The columns it would store if built.
  double width = 0;
  // Its key is a sequence, so building it hashes nothing.
  bool sequence = false;
  bool unique = false;
  // Its key is SetIdSorted, so building it hashes nothing.
  bool set_id = false;
};

// Which side of an inner join to build, 0 or 1: the cheaper to build, then
// one whose key is unique. Ties build side 1, as written.
uint32_t ChooseBuildSide(const JoinSide& left, const JoinSide& right);

// What building `side` costs, where each row a join outputs costs 1.
double BuildCost(const JoinSide& side);

// Whether pulling a filter on one side of an inner join above the join is
// cheaper because it preserves a direct-lookup key (sequence or set_id) and
// avoids building a hash table.
bool ShouldPullFilterAboveJoin(double filter_input_rows,
                               const JoinSide& other_side,
                               const JoinSide& filtered_side,
                               const JoinSide& unfiltered_side,
                               double filtered_output_rows,
                               double unfiltered_output_rows);

using JoinKind = core::exec::JoinSpec::Kind;

// The largest of the known `distinct` counts (0 if unknown), else `fallback`.
double Domain(base::Span<const double> distinct, double fallback);

// Marks a node that is not one relation.
inline constexpr uint32_t kNoRelation = UINT32_MAX;

// An equality a join tests, between columns of equivalence set `set` from
// relations `relations`.
struct JoinEquality {
  uint32_t set = 0;
  double domain = 1;
  uint32_t relations[2] = {0, 0};
  bool sequence[2] = {false, false};
  bool set_id[2] = {false, false};
  bool unique[2] = {false, false};
};

// Relations joined by edges. Sets of relations are bits of a uint64_t, so a
// graph has at most 64.
struct Graph {
  static constexpr uint32_t kMaxRelations = 64;

  struct Relation {
    double rows = 0;
    double max_rows = 0;
    // The columns it outputs, which a join building it stores.
    double width = 0;
  };

  // An edge per inner equality; any other join is one edge, side 0 preserved.
  struct Edge {
    JoinKind kind = core::exec::JoinSpec::Inner{};
    // The relations each side's columns come from.
    uint64_t ses[2] = {0, 0};
    // The relations each side must hold when the edge applies: more than
    // `ses` where reordering would change the rows (Moerkotte et al., 2013).
    uint64_t tes[2] = {0, 0};
    std::vector<JoinEquality> equalities;
  };

  std::vector<Relation> relations;
  std::vector<Edge> edges;
};

// left × right divided once per equivalence set's domain; a composite key
// between a pair of relations divides by at most the smaller relation's max
// rows. See the design doc.
double EstimateJoinRows(const Graph& graph,
                        JoinKind kind,
                        double left,
                        double right,
                        base::Span<const JoinEquality> equalities);

// The rows `set`'s relations make joined in written order, whatever the tree.
double SetRows(const Graph& graph, uint64_t set);

// A tree of joins of a graph's relations: each node a relation or a join of
// two nodes before it. The root is last.
struct JoinTree {
  struct Node {
    uint32_t relation = kNoRelation;
    // For a join, its sides: for a non-inner join, the preserved one first.
    uint32_t children[2] = {0, 0};
    JoinKind kind = core::exec::JoinSpec::Inner{};
    // Which child (0 or 1) this join builds.
    uint32_t build = 1;
  };
  std::vector<Node> nodes;
};

struct PricedTree {
  uint64_t relations = 0;
  double rows = 0;
  // The rows every join in it makes, plus what each costs to build.
  double cost = 0;
  // For a joined tree, which side (0 or 1, after swapping) it builds.
  uint32_t build = 1;
};

// nullopt if the graph doesn't allow one of the tree's joins.
std::optional<PricedTree> PriceTree(const Graph& graph, const JoinTree& tree);

// The cheapest tree of every relation of `graph`, found by trying every split
// of every set of relations (DPsub). nullopt if none is allowed.
inline constexpr uint32_t kMaxExact = 10;
struct PlannedTree {
  JoinTree tree;
  double cost = 0;
};
std::optional<PlannedTree> PlanExactly(const Graph& graph);

// A cheap tree for regions too large to plan exactly (GOO, Fegaras 1998).
std::optional<PlannedTree> PlanGreedily(const Graph& graph);

}  // namespace perfetto::trace_processor::pipeline::join_planner

#endif  // SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_JOIN_PLANNER_H_
