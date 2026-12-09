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
};

// Which side of an inner join to build, 0 or 1: the cheaper to build, then
// one whose key is unique. Ties build side 1, as written.
uint32_t ChooseBuildSide(const JoinSide& left, const JoinSide& right);

// What building `side` costs, where each row a join outputs costs 1.
double BuildCost(const JoinSide& side);

using JoinKind = core::exec::JoinSpec::Kind;

// The largest of the known `distinct` counts (0 if unknown), else `fallback`.
double Domain(base::Span<const double> distinct, double fallback);

// left × right divided by each key's domain; a composite key divides once by
// `cap` instead. See the design doc.
double EstimateJoinRows(JoinKind kind,
                        double left,
                        double right,
                        base::Span<const double> domains,
                        double cap);

}  // namespace perfetto::trace_processor::pipeline::join_planner

#endif  // SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_JOIN_PLANNER_H_
