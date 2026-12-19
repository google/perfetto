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

#ifndef SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_JOIN_REGIONS_H_
#define SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_JOIN_REGIONS_H_

#include <cstdint>
#include <vector>

#include "perfetto/ext/base/span.h"
#include "src/trace_processor/perfetto_sql/pipeline/join_planner.h"
#include "src/trace_processor/perfetto_sql/pipeline/logical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_types.h"

namespace perfetto::trace_processor::pipeline {

// What a JOIN node joins.
struct JoinDef {
  join_planner::JoinKind kind = join_planner::JoinKind::kInner;
  // By input, its key columns: each is compared to the other input's key at
  // the same index.
  std::vector<ColumnId> keys[2];
  // The columns of the right side to output. All of the input's are.
  std::vector<ColumnId> outputs;
};

// A join of a planned region: node `node` is to hold `join`, of inputs
// `children`, building `build_input`.
struct RebuiltJoin {
  PlanNodeId node = 0;
  JoinDef join;
  PlanNodeId children[2] = {0, 0};
  uint32_t build_input = 1;
};

// The joins of the region rooted at `root` in a cheaper order, inputs first,
// or nothing to keep the written one. `joins` holds each node's join or null.
std::vector<RebuiltJoin> PlanJoinRegion(const BoundPlan& bound,
                                        PlanNodeId root,
                                        base::Span<const JoinDef* const> joins);

}  // namespace perfetto::trace_processor::pipeline

#endif  // SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_JOIN_REGIONS_H_
