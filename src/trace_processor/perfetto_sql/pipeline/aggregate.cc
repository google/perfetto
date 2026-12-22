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

#include "src/trace_processor/perfetto_sql/pipeline/aggregate.h"

#include <algorithm>
#include <cstdint>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/aggregate_function.h"
#include "src/trace_processor/perfetto_sql/pipeline/logical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/output_properties.h"
#include "src/trace_processor/perfetto_sql/pipeline/physical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_serialization.h"

namespace perfetto::trace_processor::pipeline {
namespace {

// The executor's call for `agg`, with the plan's column ids as its columns.
core::exec::AggregateCall CallOf(const Aggregate& agg) {
  core::exec::AggregateCall call;
  call.function = agg.function;
  call.column = agg.column;
  call.input = agg.input;
  if (agg.has_arg) {
    call.arg_column = agg.arg;
    call.arg_input = agg.arg_input;
  }
  return call;
}

}  // namespace

void PruneAggregates(std::vector<Aggregate>* aggregates,
                     std::vector<bool>* needed) {
  aggregates->erase(std::remove_if(aggregates->begin(), aggregates->end(),
                                   [&](const Aggregate& agg) {
                                     return !(*needed)[agg.output];
                                   }),
                    aggregates->end());
  for (const Aggregate& agg : *aggregates) {
    if (agg.reads_column()) {
      (*needed)[agg.column] = true;
    }
    if (agg.has_arg) {
      (*needed)[agg.arg] = true;
    }
  }
}

core::StorageType AggregateInputType(Aggregate::Input input) {
  switch (input) {
    case Aggregate::Input::kInt64:
      return core::Int64{};
    case Aggregate::Input::kDouble:
      return core::Double{};
    case Aggregate::Input::kString:
      return core::String{};
  }
  PERFETTO_FATAL("For GCC");
}

core::StorageType AggregateOutputType(const Aggregate& agg) {
  return core::exec::GetAggregateFunction(CallOf(agg)).output();
}

void AddAggregateNeeds(base::Span<const Aggregate> aggregates,
                       InputNeeds* needs) {
  for (const Aggregate& agg : aggregates) {
    if (agg.reads_column()) {
      needs->types_then.push_back(
          {agg.column, AggregateInputType(agg.input), false});
    }
    if (agg.has_arg) {
      needs->types_then.push_back(
          {agg.arg, AggregateInputType(agg.arg_input), false});
    }
  }
}

core::exec::AggregateCall LowerAggregate(Lowering* c, const Aggregate& agg) {
  core::exec::AggregateCall call = CallOf(agg);
  if (agg.reads_column()) {
    call.column = c->QueryPosition(agg.column);
  }
  if (agg.has_arg) {
    call.arg_column = c->QueryPosition(agg.arg);
  }
  if (agg.input == Aggregate::Input::kString) {
    call.pool = c->context().pool;
  }
  return call;
}

void SerializeAggregates(PlanCodec& c, std::vector<Aggregate>* aggregates) {
  c.Vec(aggregates);
}

}  // namespace perfetto::trace_processor::pipeline
