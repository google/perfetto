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

#include "src/trace_processor/perfetto_sql/pipeline/join_regions.h"

#include <algorithm>
#include <cstdint>
#include <numeric>
#include <optional>
#include <utility>
#include <vector>

#include "perfetto/ext/base/span.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/perfetto_sql/pipeline/join_planner.h"
#include "src/trace_processor/perfetto_sql/pipeline/logical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/output_properties.h"
#include "src/trace_processor/perfetto_sql/pipeline/physical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_types.h"

namespace perfetto::trace_processor::pipeline {

namespace jp = join_planner;

namespace {

// Equalities chain into one equivalence set only between columns compared
// exactly: comparing an integer to a double converts, which isn't transitive.
bool ComparedExactly(const PlanType& a, const PlanType& b) {
  std::optional<core::StorageType> x = a.storage();
  std::optional<core::StorageType> y = b.storage();
  return x && y &&
         (*x == *y ||
          (x->IsAnyOf<core::IntegerType>() && y->IsAnyOf<core::IntegerType>()));
}

}  // namespace

class JoinRegions {
 public:
  JoinRegions(const BoundPlan& bound, base::Span<const JoinDef* const> joins)
      : bound_(bound),
        plan_(bound.plan),
        joins_by_node_(joins),
        parents_(plan_.ParentCounts()) {}

  std::vector<RebuiltJoin> Plan(PlanNodeId root) {
    if (!Plannable(root) || InRegionOfParent(root, ParentOf(root))) {
      return {};
    }
    Collect(root);
    if (leaves_.size() < 3 || leaves_.size() > jp::Graph::kMaxRelations ||
        !BuildGraph()) {
      return {};
    }
    std::optional<jp::PricedTree> as_written = jp::PriceTree(graph_, written_);
    if (!as_written) {
      return {};
    }
    std::optional<jp::PlannedTree> best = leaves_.size() <= jp::kMaxExact
                                              ? jp::PlanExactly(graph_)
                                              : jp::PlanGreedily(graph_);
    if (!best || best->cost >= as_written->cost) {
      return {};
    }
    return Rebuild(best->tree);
  }

 private:
  struct Equality {
    ColumnId columns[2];
    uint32_t relations[2];
    bool exact = false;
    uint32_t set = 0;
  };

  const JoinDef* JoinAt(PlanNodeId id) const { return joins_by_node_[id]; }

  bool Plannable(PlanNodeId id) const {
    const JoinDef* join = JoinAt(id);
    return join && join->kind == jp::JoinKind::kInner;
  }

  std::optional<PlanNodeId> ParentOf(PlanNodeId id) const {
    for (PlanNodeId p = 0; p < plan_.nodes().size(); ++p) {
      base::Span<const PlanNodeId> children = plan_.nodes()[p].children();
      if (std::find(children.begin(), children.end(), id) != children.end()) {
        return p;
      }
    }
    return std::nullopt;
  }

  // Whether `id` joins into the region of `parent`. A node read by several
  // others can't move, so it is a relation of its own.
  bool InRegionOfParent(PlanNodeId id, std::optional<PlanNodeId> parent) const {
    return Plannable(id) && parents_[id] == 1 && parent && Plannable(*parent);
  }

  // Adds the region's joins and relations under `id` to the written tree, in
  // post-order, and returns its node there.
  uint32_t Collect(PlanNodeId id) {
    jp::JoinTree::Node node;
    node.kind = JoinAt(id)->kind;
    for (uint32_t s = 0; s < 2; ++s) {
      PlanNodeId child = plan_.nodes()[id].children()[s];
      if (InRegionOfParent(child, id)) {
        node.children[s] = Collect(child);
        continue;
      }
      jp::JoinTree::Node leaf;
      leaf.relation = static_cast<uint32_t>(leaves_.size());
      relation_of_node_[child] = leaf.relation;
      leaves_.push_back(child);
      written_.nodes.push_back(leaf);
      node.children[s] = static_cast<uint32_t>(written_.nodes.size() - 1);
    }
    joins_.push_back(id);
    written_.nodes.push_back(node);
    return static_cast<uint32_t>(written_.nodes.size() - 1);
  }

  const OutputProperties& Output(PlanNodeId id) const {
    return bound_.planned[id].output;
  }

  bool BuildGraph() {
    relation_of_.assign(plan_.columns().size(), jp::kNoRelation);
    for (uint32_t r = 0; r < leaves_.size(); ++r) {
      const OutputProperties& out = Output(leaves_[r]);
      if (!out.estimate) {
        return false;
      }
      graph_.relations.push_back({out.estimate->estimated(),
                                  out.estimate->max(),
                                  static_cast<double>(out.columns.size())});
      for (const OutputProperties::Column& column : out.columns) {
        relation_of_[column.id] = r;
      }
    }
    // Union-find: columns equal through several joins are one set.
    std::vector<ColumnId> root(plan_.columns().size());
    std::iota(root.begin(), root.end(), 0);
    auto find = [&root](ColumnId c) {
      while (root[c] != c) {
        c = root[c] = root[root[c]];
      }
      return c;
    };
    for (PlanNodeId id : joins_) {
      const JoinDef& join = *JoinAt(id);
      for (size_t k = 0; k < join.keys[0].size(); ++k) {
        Equality e{
            {join.keys[0][k], join.keys[1][k]},
            {relation_of_[join.keys[0][k]], relation_of_[join.keys[1][k]]}};
        if (e.relations[0] == jp::kNoRelation ||
            e.relations[1] == jp::kNoRelation ||
            e.relations[0] == e.relations[1]) {
          return false;
        }
        e.exact = ComparedExactly(TypeOf(e.columns[0]), TypeOf(e.columns[1]));
        if (e.exact) {
          root[find(e.columns[0])] = find(e.columns[1]);
        }
        equalities_.push_back(e);
      }
    }
    // An equality not compared exactly is a set of its own.
    std::vector<std::optional<uint32_t>> set_of_root(root.size());
    for (Equality& e : equalities_) {
      auto next = static_cast<uint32_t>(set_columns_.size());
      e.set = next;
      if (e.exact) {
        std::optional<uint32_t>& set = set_of_root[find(e.columns[0])];
        e.set = *(set = set.value_or(next));
      }
      if (e.set == next) {
        set_columns_.emplace_back();
        set_relations_.push_back(0);
      }
      for (ColumnId column : e.columns) {
        std::vector<ColumnId>& set = set_columns_[e.set];
        if (std::find(set.begin(), set.end(), column) == set.end()) {
          set.push_back(column);
        }
      }
    }
    std::vector<double> domains;
    for (uint32_t set = 0; set < set_columns_.size(); ++set) {
      std::vector<double> distinct;
      double fallback = 0;
      for (ColumnId column : set_columns_[set]) {
        uint32_t r = relation_of_[column];
        // Two columns of one relation would have to be equal to each other,
        // which no join between relations tests.
        if (set_relations_[set] >> r & 1) {
          return false;
        }
        set_relations_[set] |= uint64_t{1} << r;
        distinct.push_back(Output(leaves_[r]).DistinctValues(column));
        double rows = graph_.relations[r].rows;
        fallback = distinct.size() == 1 ? rows : std::min(fallback, rows);
      }
      domains.push_back(jp::Domain(distinct, fallback));
    }
    for (const Equality& e : equalities_) {
      jp::Graph::Edge edge;
      for (uint32_t i = 0; i < 2; ++i) {
        edge.ses[i] = edge.tes[i] = uint64_t{1} << e.relations[i];
      }
      edge.equalities.push_back(PlannerEquality(e, domains[e.set]));
      graph_.edges.push_back(std::move(edge));
    }
    return true;
  }

  const PlanType& TypeOf(ColumnId column) const {
    return Output(leaves_[relation_of_[column]]).TypeOf(column);
  }

  jp::JoinEquality PlannerEquality(const Equality& e, double domain) const {
    jp::JoinEquality q;
    q.set = e.set;
    q.domain = domain;
    for (uint32_t i = 0; i < 2; ++i) {
      const OutputProperties& out = Output(leaves_[e.relations[i]]);
      const OutputProperties::ColumnStats* stats = out.StatsOf(e.columns[i]);
      q.relations[i] = e.relations[i];
      q.sequence[i] = stats && stats->sequence;
      q.unique[i] = out.IsUnique(e.columns[i]);
    }
    return q;
  }

  // The columns the join at `id` outputs, as its parent reads them.
  std::vector<ColumnId> OutputsOf(PlanNodeId id) const {
    std::vector<ColumnId> out;
    if (relation_of_node_[id] != jp::kNoRelation) {
      for (const OutputProperties::Column& c : Output(id).columns) {
        out.push_back(c.id);
      }
      return out;
    }
    out = OutputsOf(plan_.nodes()[id].children()[0]);
    const JoinDef& join = *JoinAt(id);
    out.insert(out.end(), join.outputs.begin(), join.outputs.end());
    return out;
  }

  // Picks the column of `set` in `relations` a join keys on: a sequence or
  // unique one if it has one, so the build may need no hashing.
  ColumnId KeyOf(uint32_t set, uint64_t relations) const {
    std::optional<ColumnId> best;
    int best_rank = -1;
    for (ColumnId column : set_columns_[set]) {
      uint32_t r = relation_of_[column];
      if (!(relations >> r & 1)) {
        continue;
      }
      const OutputProperties& out = Output(leaves_[r]);
      const OutputProperties::ColumnStats* stats = out.StatsOf(column);
      int rank = (stats && stats->sequence ? 2 : 0) + out.IsUnique(column);
      if (rank > best_rank) {
        best = column;
        best_rank = rank;
      }
    }
    return *best;
  }

  // The joins of `tree`, inputs first, in the nodes the region's joins held:
  // the root stays last.
  std::vector<RebuiltJoin> Rebuild(const jp::JoinTree& tree) const {
    size_t n = tree.nodes.size();
    // By tree node, the relations under it, and the join it is, or for a
    // relation only its node.
    std::vector<uint64_t> under(n);
    std::vector<RebuiltJoin> joins(n);
    size_t next_join = 0;
    for (size_t i = 0; i < n; ++i) {
      const jp::JoinTree::Node& node = tree.nodes[i];
      if (node.relation != jp::kNoRelation) {
        under[i] = uint64_t{1} << node.relation;
        joins[i].node = leaves_[node.relation];
        continue;
      }
      uint64_t sides[2] = {under[node.children[0]], under[node.children[1]]};
      under[i] = sides[0] | sides[1];
      RebuiltJoin& j = joins[i];
      j.node = joins_[next_join++];
      j.join.kind = node.kind;
      for (uint32_t s = 0; s < 2; ++s) {
        j.children[s] = joins[node.children[s]].node;
      }
      for (uint32_t set = 0; set < set_columns_.size(); ++set) {
        if ((set_relations_[set] & sides[0]) &&
            (set_relations_[set] & sides[1])) {
          for (uint32_t s = 0; s < 2; ++s) {
            j.join.keys[s].push_back(KeyOf(set, sides[s]));
          }
        }
      }
    }
    // From the root down, the columns each node must output; the right side
    // of a join outputs those above it reads.
    std::vector<std::vector<ColumnId>> needed(n);
    needed.back() = OutputsOf(joins_.back());
    for (size_t i = n; i-- > 0;) {
      const jp::JoinTree::Node& node = tree.nodes[i];
      if (node.relation != jp::kNoRelation) {
        continue;
      }
      JoinDef& join = joins[i].join;
      std::vector<ColumnId> read = needed[i];
      for (uint32_t s = 0; s < 2; ++s) {
        read.insert(read.end(), join.keys[s].begin(), join.keys[s].end());
      }
      for (size_t k = 0; k < read.size(); ++k) {
        uint32_t s = under[node.children[1]] >> relation_of_[read[k]] & 1;
        if (s && k < needed[i].size()) {
          join.outputs.push_back(read[k]);
        }
        std::vector<ColumnId>& to = needed[node.children[s]];
        if (std::find(to.begin(), to.end(), read[k]) == to.end()) {
          to.push_back(read[k]);
        }
      }
    }
    std::vector<RebuiltJoin> out;
    for (size_t i = 0; i < n; ++i) {
      if (tree.nodes[i].relation == jp::kNoRelation) {
        out.push_back(std::move(joins[i]));
      }
    }
    return out;
  }

  const BoundPlan& bound_;
  const LogicalPlan& plan_;
  base::Span<const JoinDef* const> joins_by_node_;
  std::vector<uint32_t> parents_;
  // By node, its relation if it is one of the region's.
  std::vector<uint32_t> relation_of_node_ =
      std::vector<uint32_t>(plan_.nodes().size(), jp::kNoRelation);
  // The region's joins and relations, in written post-order.
  std::vector<PlanNodeId> joins_;
  std::vector<PlanNodeId> leaves_;
  jp::JoinTree written_;
  std::vector<uint32_t> relation_of_;
  std::vector<Equality> equalities_;
  // By equivalence set, its columns and the relations they come from.
  std::vector<std::vector<ColumnId>> set_columns_;
  std::vector<uint64_t> set_relations_;
  jp::Graph graph_;
};

std::vector<RebuiltJoin> PlanJoinRegion(
    const BoundPlan& bound,
    PlanNodeId root,
    base::Span<const JoinDef* const> joins) {
  return JoinRegions(bound, joins).Plan(root);
}

}  // namespace perfetto::trace_processor::pipeline
