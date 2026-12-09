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

#include "src/trace_processor/perfetto_sql/pipeline/filter_placement.h"

#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "perfetto/ext/base/span.h"
#include "src/trace_processor/perfetto_sql/pipeline/expression.h"
#include "src/trace_processor/perfetto_sql/pipeline/logical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/operations/where.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_types.h"

namespace perfetto::trace_processor::pipeline {

namespace {

void Detach(LogicalPlan& plan, PlanNodeId id) {
  plan.Bypass(id);
  plan.nodes()[id].children().clear();
}

// The input of `below` a condition reading all of `conjunct`'s columns can be
// tested on, if they all move to the same one.
std::optional<uint32_t> InputFor(const PlanOperation& below,
                                 const Expr& conjunct) {
  std::optional<uint32_t> input;
  for (ColumnId column : ExprColumns(conjunct)) {
    std::optional<uint32_t> to = below.MovesCondition(column);
    if (!to || (input && *input != *to)) {
      return std::nullopt;
    }
    input = to;
  }
  return input;
}

bool MoveDown(LogicalPlan& plan,
              base::Span<const uint32_t> parents,
              PlanNodeId id) {
  if (!plan.nodes()[id].Is<Where>() ||
      plan.nodes()[id].children().size() != 1) {
    return false;
  }
  Where& where = plan.nodes()[id].Cast<Where>();
  PlanNodeId child = plan.nodes()[id].children()[0];
  // A node read by several others outputs the same rows to each.
  if (parents[child] != 1) {
    return false;
  }
  if (plan.nodes()[child].Is<Where>()) {
    plan.nodes()[child].Cast<Where>().Append(std::move(where));
    Detach(plan, id);
    return true;
  }
  const PlanOperation& below = plan.nodes()[child].operation();
  bool moved = false;
  auto inputs = static_cast<uint32_t>(plan.nodes()[child].children().size());
  for (uint32_t input = 0; input < inputs; ++input) {
    Where taken = where.Take([&](const Expr& conjunct) {
      return InputFor(below, conjunct) == input;
    });
    if (!taken.empty()) {
      plan.InsertBelow(child, input, std::move(taken));
      moved = true;
    }
  }
  if (where.empty()) {
    Detach(plan, id);
  }
  return moved;
}

}  // namespace

void PlaceFilters(LogicalPlan& plan) {
  for (bool moved = true; moved;) {
    moved = false;
    std::vector<uint32_t> parents = plan.ParentCounts();
    for (PlanNodeId id = 0; id < plan.nodes().size() && !moved; ++id) {
      moved = MoveDown(plan, parents, id);
    }
  }
  plan.SortInputsFirst();
}

}  // namespace perfetto::trace_processor::pipeline
