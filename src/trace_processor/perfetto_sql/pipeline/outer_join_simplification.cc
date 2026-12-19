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

#include "src/trace_processor/perfetto_sql/pipeline/outer_join_simplification.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <vector>

#include "perfetto/ext/base/span.h"
#include "src/trace_processor/perfetto_sql/pipeline/logical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_types.h"

namespace perfetto::trace_processor::pipeline {
namespace {

// Visits `id`, where conditions above drop rows with nulls in `rejected`.
void Visit(LogicalPlan& plan,
           base::Span<const uint32_t> parents,
           PlanNodeId id,
           std::vector<ColumnId> rejected) {
  PlanNode& node = plan.nodes()[id];
  for (ColumnId column : rejected) {
    node.operation().RejectNulls(column);
  }
  for (ColumnId column : node.operation().RejectedNulls()) {
    rejected.push_back(column);
  }
  const std::vector<PlanNodeId> children = node.children();
  for (uint32_t i = 0; i < children.size(); ++i) {
    // A node read by several others sees the rows of each.
    std::vector<ColumnId> below;
    if (parents[children[i]] == 1) {
      for (ColumnId column : rejected) {
        if (node.operation().MovesCondition(column) == i) {
          below.push_back(column);
        }
      }
    }
    Visit(plan, parents, children[i], std::move(below));
  }
}

}  // namespace

void SimplifyOuterJoins(LogicalPlan& plan) {
  std::vector<uint32_t> parents = plan.ParentCounts();
  Visit(plan, parents, plan.root(), {});
}

}  // namespace perfetto::trace_processor::pipeline
