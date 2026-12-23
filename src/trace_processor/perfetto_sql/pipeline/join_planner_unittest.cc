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
#include <cstdint>
#include <optional>
#include <random>
#include <vector>

#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::pipeline::join_planner {
namespace {

using testing::DoubleEq;

// Two relations joined by equalities of `domains`.
double Estimate(JoinKind kind,
                double left,
                double right,
                const std::vector<double>& domains) {
  Graph graph;
  graph.relations = {{left, left, 1}, {right, right, 1}};
  std::vector<JoinEquality> equalities;
  for (uint32_t i = 0; i < domains.size(); ++i) {
    equalities.push_back({i, domains[i], {0, 1}});
  }
  return EstimateJoinRows(graph, kind, left, right, equalities);
}

TEST(JoinPlannerTest, CompositeKeysDivideByTheSmallerSide) {
  // As a key, the 800 rows' pairs of values: each of the 6000 matches one,
  // not one in 200 x 10 of them.
  EXPECT_THAT(Estimate(core::exec::JoinSpec::Inner{}, 6000, 800, {200, 10}),
              DoubleEq(6000));
  // Its 200 x 2 values are fewer than the smaller side's rows.
  EXPECT_THAT(Estimate(core::exec::JoinSpec::Inner{}, 6000, 1500, {200, 2}),
              DoubleEq(6000.0 * 1500 / 400));
  // Past 8 times the larger domain, the keys are taken as independent.
  EXPECT_THAT(Estimate(core::exec::JoinSpec::Inner{}, 6000, 800, {50, 2}),
              DoubleEq(6000.0 * 800 / 100));
}

TEST(JoinPlannerTest, LeftJoinsKeepTheirLeftRows) {
  EXPECT_THAT(Estimate(core::exec::JoinSpec::Left{}, 1000, 10, {1e6}),
              DoubleEq(1000));
}

TEST(JoinPlannerTest, BuildsTheCheaperSide) {
  JoinSide big{1000, 2, false, false};
  JoinSide small{10, 2, false, true};
  JoinSide ids{50, 2, true, true};
  EXPECT_EQ(ChooseBuildSide(small, big), 0u);
  EXPECT_EQ(ChooseBuildSide(big, small), 1u);
  // A sequence is copied, not hashed, so 50 of its rows cost less than 10.
  EXPECT_EQ(ChooseBuildSide(ids, small), 0u);
  EXPECT_EQ(ChooseBuildSide(big, big), 1u);
}

TEST(JoinPlannerTest, SetIdBuildCostAndPullFilterAboveJoin) {
  JoinSide hash_side{1000, 2, false, false, false};
  JoinSide set_id_side{1000, 2, false, false, true};
  EXPECT_LT(BuildCost(set_id_side), BuildCost(hash_side));
  EXPECT_EQ(ChooseBuildSide(set_id_side, hash_side), 0u);

  // Pulling a filter above an inner join is cheaper when the unfiltered side
  // is set_id-sorted and the filtered side would otherwise have to be hashed.
  JoinSide other{100'000, 2, false, false, false};
  JoinSide filtered{500'000, 2, false, false, false};
  JoinSide unfiltered{1'000'000, 2, false, false, true};
  EXPECT_TRUE(ShouldPullFilterAboveJoin(1'000'000, other, filtered, unfiltered,
                                        100'000, 200'000));
  EXPECT_FALSE(ShouldPullFilterAboveJoin(1'000'000, other, filtered, hash_side,
                                         100'000, 200'000));
}

// Relations of `rows`, each after the first joined to an earlier one by an
// equality of a set of its own, of domain the larger side's rows.
Graph Chain(const std::vector<double>& rows,
            const std::vector<uint32_t>& parents) {
  Graph graph;
  for (double r : rows) {
    graph.relations.push_back({r, r, 2});
  }
  for (uint32_t i = 1; i < rows.size(); ++i) {
    uint32_t p = parents[i - 1];
    Graph::Edge edge;
    edge.ses[0] = edge.tes[0] = uint64_t{1} << p;
    edge.ses[1] = edge.tes[1] = uint64_t{1} << i;
    JoinEquality e{i - 1, std::max(rows[p], rows[i]), {p, i}};
    e.unique[1] = true;
    edge.equalities.push_back(e);
    graph.edges.push_back(edge);
  }
  return graph;
}

// The greedy search stays within a small factor of the exact one.
TEST(JoinPlannerTest, GreedySearchIsCloseToExact) {
  std::minstd_rand rng(42);
  std::vector<double> ratios;
  for (int round = 0; round < 300; ++round) {
    auto n = static_cast<uint32_t>(3 + rng() % 5);
    std::vector<double> rows;
    std::vector<uint32_t> parents;
    for (uint32_t i = 0; i < n; ++i) {
      rows.push_back(static_cast<double>(1 + rng() % 100000));
      if (i > 0) {
        parents.push_back(static_cast<uint32_t>(rng() % i));
      }
    }
    Graph graph = Chain(rows, parents);
    std::optional<PlannedTree> greedy = PlanGreedily(graph);
    ASSERT_TRUE(greedy);
    ratios.push_back(greedy->cost / PlanExactly(graph)->cost);
  }
  std::sort(ratios.begin(), ratios.end());
  double median = ratios[ratios.size() / 2];
  EXPECT_GE(ratios.front(), 1 - 1e-9);
  EXPECT_LT(median, 1.01);
  EXPECT_LT(ratios.back(), 4);
}

// Regions too large to plan exactly are planned greedily, up to 64
// relations.
TEST(JoinPlannerTest, PlansLargeRegionsGreedily) {
  std::vector<double> rows;
  std::vector<uint32_t> parents;
  for (uint32_t i = 0; i < Graph::kMaxRelations; ++i) {
    rows.push_back(i == 40 ? 1 : 1000.0 + i);
    if (i > 0) {
      parents.push_back(i - 1);
    }
  }
  Graph graph = Chain(rows, parents);
  std::optional<PlannedTree> planned = PlanGreedily(graph);
  ASSERT_TRUE(planned);
  EXPECT_EQ(planned->tree.nodes.size(), 2 * Graph::kMaxRelations - 1);
  EXPECT_EQ(PriceTree(graph, planned->tree)->cost, planned->cost);
}

}  // namespace
}  // namespace perfetto::trace_processor::pipeline::join_planner
