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
#include <cstddef>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/aggregate_function.h"
#include "src/trace_processor/core/util/object_arena.h"
#include "src/trace_processor/perfetto_sql/pipeline/literal.h"
#include "src/trace_processor/perfetto_sql/pipeline/logical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/output_properties.h"
#include "src/trace_processor/perfetto_sql/pipeline/physical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_serialization.h"

namespace perfetto::trace_processor::pipeline {

void PruneAggregates(std::vector<Aggregate>* aggregates,
                     std::vector<bool>* needed) {
  aggregates->erase(std::remove_if(aggregates->begin(), aggregates->end(),
                                   [&](const Aggregate& agg) {
                                     return !(*needed)[agg.output];
                                   }),
                    aggregates->end());
  for (const Aggregate& agg : *aggregates) {
    for (ColumnId column : agg.columns) {
      (*needed)[column] = true;
    }
  }
}

void AddAggregateNeeds(base::Span<const Aggregate> aggregates,
                       InputNeeds* needs) {
  for (const Aggregate& agg : aggregates) {
    base::Span<const core::StorageType> types = agg.function->columns();
    for (size_t i = 0; i < agg.columns.size(); ++i) {
      needs->types_then.push_back({agg.columns[i], types[i], false});
    }
  }
}

void AddAggregateColumns(base::Span<const Aggregate> aggregates,
                         DeriveContext& c,
                         OutputProperties* out) {
  // Only to check the constants: lowering binds the functions the plan runs.
  core::ObjectArena arena;
  for (const Aggregate& agg : aggregates) {
    auto bound = BindFunction(agg.function, agg.constant, &arena);
    if (!bound.ok()) {
      c.Fail(bound.status());
    }
    out->columns.push_back(c.ColumnOf(agg.output));
  }
}

core::exec::AggregateCall LowerAggregate(Lowering* c, const Aggregate& agg) {
  core::exec::AggregateCall call;
  // Checked as its columns were added.
  call.function = *BindFunction(agg.function, agg.constant, c->arena());
  PERFETTO_CHECK(agg.columns.size() == agg.function->columns().size());
  for (size_t i = 0; i < agg.columns.size(); ++i) {
    call.columns[i] = c->QueryPosition(agg.columns[i]);
    if (agg.function->columns()[i].Is<core::String>()) {
      call.pool = c->context().pool;
    }
  }
  return call;
}

void SerializeAggregates(PlanCodec& c, std::vector<Aggregate>* aggregates) {
  aggregates->resize(c.Count(aggregates->size()));
  for (Aggregate& agg : *aggregates) {
    c.OneOf(core::exec::AggregateFunctions(), &agg.function);
    c.Vec(&agg.columns);
    SerializeLiteral(c, &agg.constant);
    c.Pod(&agg.output);
  }
}

}  // namespace perfetto::trace_processor::pipeline
