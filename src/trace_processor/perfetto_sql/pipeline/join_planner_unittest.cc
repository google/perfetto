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

#include <vector>

#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::pipeline::join_planner {
namespace {

using testing::DoubleEq;

// Sides of 6000 and 800 rows, joined on two keys of domains a and b.
double Composite(double a, double b) {
  std::vector<double> domains{a, b};
  return EstimateJoinRows(JoinKind::kInner, 6000, 800, domains, 800);
}

TEST(JoinPlannerTest, CompositeKeysDivideByTheSmallerSide) {
  // As a key, the 800 rows' pairs of values: each of the 6000 matches one,
  // not one in 200 x 10 of them.
  EXPECT_THAT(Composite(200, 10), DoubleEq(6000));
  // Past 8 times the larger domain, the keys are taken as independent.
  EXPECT_THAT(Composite(50, 2), DoubleEq(6000.0 * 800 / 100));
}

TEST(JoinPlannerTest, LeftJoinsKeepTheirLeftRows) {
  std::vector<double> domains{1e6};
  EXPECT_THAT(EstimateJoinRows(JoinKind::kLeft, 1000, 10, domains, 1000),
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

}  // namespace
}  // namespace perfetto::trace_processor::pipeline::join_planner
