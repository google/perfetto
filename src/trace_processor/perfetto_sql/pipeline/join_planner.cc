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

#include "src/trace_processor/perfetto_sql/pipeline/join_planner.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <tuple>
#include <vector>

#include "perfetto/base/bits.h"
#include "perfetto/base/logging.h"
#include "perfetto/ext/base/span.h"

namespace perfetto::trace_processor::pipeline::join_planner {
namespace {

// Hashing a row costs about ten times probing one; a sequence or set_id column
// only records batch pointers in RowStore without hashing or copying.
constexpr double kHashBuildCost = 10;
constexpr double kDirectBuildCost = 0.1;

// Past this many times its largest domain, a composite key's cap is taken to
// be between broad tables, not a key.
constexpr double kCapRatioMax = 8;

bool IsCompositeKey(size_t keys, double largest, double cap) {
  return keys > 1 && cap <= largest * kCapRatioMax;
}

}  // namespace

uint32_t ChooseBuildSide(const JoinSide& left, const JoinSide& right) {
  auto rank = [](const JoinSide& side) {
    return std::make_tuple(-BuildCost(side), side.unique);
  };
  return rank(left) > rank(right) ? 0 : 1;
}

double BuildCost(const JoinSide& side) {
  bool direct = side.sequence || side.set_id;
  return side.rows * (side.width + 1) *
         (direct ? kDirectBuildCost : kHashBuildCost);
}

bool ShouldPullFilterAboveJoin(double filter_input_rows,
                               const JoinSide& other_side,
                               const JoinSide& filtered_side,
                               const JoinSide& unfiltered_side,
                               double filtered_output_rows,
                               double unfiltered_output_rows) {
  if (!unfiltered_side.set_id && !unfiltered_side.sequence) {
    return false;
  }
  double pushed_build =
      std::min(BuildCost(filtered_side), BuildCost(other_side));
  double pushed_probe = BuildCost(filtered_side) <= BuildCost(other_side)
                            ? other_side.rows
                            : filtered_side.rows;
  double pushed_cost = filter_input_rows + pushed_build + pushed_probe * 2.0 +
                       filtered_output_rows;

  double pulled_cost = BuildCost(unfiltered_side) + other_side.rows +
                       unfiltered_output_rows * 2.0;
  return pulled_cost < pushed_cost;
}

double Domain(base::Span<const double> distinct, double fallback) {
  double domain = 0;
  for (double d : distinct) {
    domain = std::max(domain, d);
  }
  return std::max(domain > 0 ? domain : fallback, 1.0);
}

double EstimateJoinRows(const Graph& graph,
                        JoinKind kind,
                        double left,
                        double right,
                        base::Span<const JoinEquality> equalities) {
  struct Pair {
    uint32_t relations[2];
    double product = 1;
    double largest = 0;
    uint32_t count = 0;
  };
  std::vector<Pair> pairs;
  std::vector<uint32_t> divided;
  double rows = left * right;
  for (const JoinEquality& e : equalities) {
    if (std::find(divided.begin(), divided.end(), e.set) != divided.end()) {
      continue;
    }
    divided.push_back(e.set);
    rows /= e.domain;
    uint32_t a = e.relations[0];
    uint32_t b = e.relations[1];
    uint32_t key[2] = {std::min(a, b), std::max(a, b)};
    auto it = std::find_if(pairs.begin(), pairs.end(), [&](const Pair& p) {
      return p.relations[0] == key[0] && p.relations[1] == key[1];
    });
    if (it == pairs.end()) {
      it = pairs.insert(pairs.end(), Pair{{key[0], key[1]}});
    }
    it->product *= e.domain;
    it->largest = std::max(it->largest, e.domain);
    it->count++;
  }
  for (const Pair& p : pairs) {
    double cap = std::max(std::min(graph.relations[p.relations[0]].max_rows,
                                   graph.relations[p.relations[1]].max_rows),
                          1.0);
    if (IsCompositeKey(p.count, p.largest, cap)) {
      rows *= std::max(1.0, p.product / cap);
    }
  }
  return kind.Is<core::exec::JoinSpec::Left>() ? std::max(rows, left) : rows;
}

double SetRows(const Graph& graph, uint64_t set) {
  uint64_t joined = 0;
  double rows = 1;
  for (uint64_t rest = set; rest; rest &= rest - 1) {
    uint64_t bit = rest & ~(rest - 1);
    double next = graph.relations[base::CountTrailZeros64(bit)].rows;
    if (!joined) {
      joined = bit;
      rows = next;
      continue;
    }
    JoinKind kind = core::exec::JoinSpec::Inner{};
    std::vector<JoinEquality> equalities;
    for (const Graph::Edge& e : graph.edges) {
      uint64_t all = e.ses[0] | e.ses[1];
      if ((all & ~(joined | bit)) || !(all & bit) || !(all & joined)) {
        continue;
      }
      kind = e.kind.Is<core::exec::JoinSpec::Inner>() ? kind : e.kind;
      equalities.insert(equalities.end(), e.equalities.begin(),
                        e.equalities.end());
    }
    rows = EstimateJoinRows(graph, kind, rows, next, equalities);
    joined |= bit;
  }
  return rows;
}

namespace {

// How joining trees `a` and `b` would go, if the graph allows it.
struct Split {
  JoinKind kind = core::exec::JoinSpec::Inner{};
  bool swap = false;
  std::vector<JoinEquality> equalities;
};

std::optional<Split> SplitOf(const Graph& graph, uint64_t a, uint64_t b) {
  Split split;
  uint32_t inner = 0;
  uint32_t other = 0;
  for (const Graph::Edge& e : graph.edges) {
    uint64_t all = e.ses[0] | e.ses[1] | e.tes[0] | e.tes[1];
    if ((all & ~(a | b)) || !(all & a) || !(all & b)) {
      continue;
    }
    auto within = [](uint64_t x, uint64_t of) { return (x & ~of) == 0; };
    if (e.kind.Is<core::exec::JoinSpec::Inner>()) {
      if (!(within(e.tes[0], a) && within(e.tes[1], b)) &&
          !(within(e.tes[0], b) && within(e.tes[1], a))) {
        return std::nullopt;
      }
      inner++;
    } else {
      if (within(e.tes[0], a) && e.tes[1] == b) {
        split.swap = false;
      } else if (within(e.tes[0], b) && e.tes[1] == a) {
        split.swap = true;
      } else {
        return std::nullopt;
      }
      split.kind = e.kind;
      other++;
    }
    split.equalities.insert(split.equalities.end(), e.equalities.begin(),
                            e.equalities.end());
  }
  if (inner + other == 0 || other > 1 || (other == 1 && inner > 0)) {
    return std::nullopt;
  }
  return split;
}

JoinSide SideOf(const Graph& graph,
                const PricedTree& t,
                base::Span<const JoinEquality> equalities) {
  JoinSide side;
  side.rows = t.rows;
  for (uint32_t r = 0; r < graph.relations.size(); ++r) {
    if (t.relations >> r & 1) {
      side.width += graph.relations[r].width;
    }
  }
  bool single = (t.relations & (t.relations - 1)) == 0;
  if (!single) {
    return side;
  }
  std::vector<uint32_t> sets;
  for (const JoinEquality& e : equalities) {
    uint32_t i = (t.relations >> e.relations[0] & 1) ? 0 : 1;
    side.unique |= e.unique[i];
    if (std::find(sets.begin(), sets.end(), e.set) == sets.end()) {
      sets.push_back(e.set);
    }
  }
  side.sequence = sets.size() == 1 && !equalities.empty();
  side.set_id = sets.size() == 1 && !equalities.empty();
  for (const JoinEquality& e : equalities) {
    uint32_t i = (t.relations >> e.relations[0] & 1) ? 0 : 1;
    side.sequence &= e.sequence[i];
    side.set_id &= e.set_id[i];
  }
  return side;
}

// The tree joining `a` and `b` makes, if SplitOf allows it, building the side
// ChooseBuildSide would. It costs the same as joining `b` and `a`. `rows` is
// what SetRows gives for their relations, if already known.
std::optional<PricedTree> PriceJoin(const Graph& graph,
                                    const PricedTree& a,
                                    const PricedTree& b,
                                    std::optional<double> rows) {
  std::optional<Split> split = SplitOf(graph, a.relations, b.relations);
  if (!split) {
    return std::nullopt;
  }
  const PricedTree& first = split->swap ? b : a;
  const PricedTree& second = split->swap ? a : b;
  PricedTree out;
  out.relations = a.relations | b.relations;
  out.rows = rows ? *rows : SetRows(graph, out.relations);
  JoinSide sides[2] = {SideOf(graph, first, split->equalities),
                       SideOf(graph, second, split->equalities)};
  // Only an inner join chooses: any other builds its second side.
  out.build = split->kind.Is<core::exec::JoinSpec::Inner>()
                  ? ChooseBuildSide(sides[0], sides[1])
                  : 1;
  out.cost =
      a.cost + b.cost + std::max(out.rows, 1.0) + BuildCost(sides[out.build]);
  return out;
}

PricedTree Leaf(const Graph& graph, uint32_t relation) {
  return {uint64_t{1} << relation, graph.relations[relation].rows, 0, 1};
}

}  // namespace

std::optional<PricedTree> PriceTree(const Graph& graph, const JoinTree& tree) {
  std::vector<PricedTree> priced;
  for (const JoinTree::Node& node : tree.nodes) {
    if (node.relation != kNoRelation) {
      priced.push_back(Leaf(graph, node.relation));
      continue;
    }
    std::optional<PricedTree> joined =
        PriceJoin(graph, priced[node.children[0]], priced[node.children[1]],
                  /*rows=*/std::nullopt);
    if (!joined) {
      return std::nullopt;
    }
    priced.push_back(*joined);
  }
  return priced.back();
}

std::optional<PlannedTree> PlanExactly(const Graph& graph) {
  auto n = static_cast<uint32_t>(graph.relations.size());
  PERFETTO_CHECK(n <= kMaxExact);
  struct Best {
    std::optional<PricedTree> tree;
    uint64_t split = 0;
  };
  uint64_t all = (uint64_t{1} << n) - 1;
  std::vector<Best> best(all + 1);
  for (uint32_t r = 0; r < n; ++r) {
    best[uint64_t{1} << r].tree = Leaf(graph, r);
  }
  for (uint64_t set = 1; set <= all; ++set) {
    if ((set & (set - 1)) == 0) {
      continue;
    }
    double rows = SetRows(graph, set);
    // Each split once: `a` is the half holding the last relation.
    for (uint64_t a = (set - 1) & set; a > (set ^ a); a = (a - 1) & set) {
      uint64_t b = set ^ a;
      if (!best[a].tree || !best[b].tree) {
        continue;
      }
      std::optional<PricedTree> joined =
          PriceJoin(graph, *best[a].tree, *best[b].tree, rows);
      if (joined && (!best[set].tree || joined->cost < best[set].tree->cost)) {
        best[set] = {joined, a};
      }
    }
  }
  if (!best[all].tree) {
    return std::nullopt;
  }
  JoinTree tree;
  auto add = [&](auto& self, uint64_t set) -> uint32_t {
    JoinTree::Node node;
    if ((set & (set - 1)) == 0) {
      node.relation = base::CountTrailZeros64(set);
    } else {
      uint64_t a = best[set].split;
      uint64_t b = set ^ a;
      Split split = *SplitOf(graph, a, b);
      uint32_t first = self(self, split.swap ? b : a);
      uint32_t second = self(self, split.swap ? a : b);
      node.children[0] = first;
      node.children[1] = second;
      node.kind = split.kind;
      node.build = best[set].tree->build;
    }
    tree.nodes.push_back(node);
    return static_cast<uint32_t>(tree.nodes.size() - 1);
  };
  add(add, all);
  return PlannedTree{std::move(tree), best[all].tree->cost};
}

std::optional<PlannedTree> PlanGreedily(const Graph& graph) {
  JoinTree tree;
  std::vector<PricedTree> trees;
  // The node of each tree in `tree`.
  std::vector<uint32_t> roots;
  for (uint32_t r = 0; r < graph.relations.size(); ++r) {
    JoinTree::Node leaf;
    leaf.relation = r;
    tree.nodes.push_back(leaf);
    trees.push_back(Leaf(graph, r));
    roots.push_back(r);
  }
  while (trees.size() > 1) {
    std::optional<PricedTree> best;
    size_t best_i = 0;
    size_t best_j = 0;
    for (size_t i = 0; i < trees.size(); ++i) {
      for (size_t j = i + 1; j < trees.size(); ++j) {
        std::optional<PricedTree> joined =
            PriceJoin(graph, trees[i], trees[j], /*rows=*/std::nullopt);
        if (joined && (!best || joined->rows < best->rows)) {
          best = joined;
          best_i = i;
          best_j = j;
        }
      }
    }
    if (!best) {
      return std::nullopt;
    }
    Split split =
        *SplitOf(graph, trees[best_i].relations, trees[best_j].relations);
    JoinTree::Node join;
    join.children[0] = roots[split.swap ? best_j : best_i];
    join.children[1] = roots[split.swap ? best_i : best_j];
    join.kind = split.kind;
    join.build = best->build;
    tree.nodes.push_back(join);
    // The joined tree takes the lower position, so the written order breaks
    // ties.
    trees[best_i] = *best;
    roots[best_i] = static_cast<uint32_t>(tree.nodes.size() - 1);
    trees.erase(trees.begin() + static_cast<std::ptrdiff_t>(best_j));
    roots.erase(roots.begin() + static_cast<std::ptrdiff_t>(best_j));
  }
  return PlannedTree{std::move(tree), trees[0].cost};
}

}  // namespace perfetto::trace_processor::pipeline::join_planner
