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

#include "src/trace_processor/perfetto_sql/pipeline/operations/window.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "src/trace_processor/core/exec/window.h"
#include "src/trace_processor/core/exec/window_function.h"
#include "src/trace_processor/core/util/object_arena.h"
#include "src/trace_processor/perfetto_sql/pipeline/aggregate.h"
#include "src/trace_processor/perfetto_sql/pipeline/literal.h"
#include "src/trace_processor/perfetto_sql/pipeline/physical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_serialization.h"

namespace perfetto::trace_processor::pipeline {

constexpr OperationRegistration Window::kRegistration{15,
                                                      &MakeOperation<Window>};

std::optional<uint32_t> Window::Prune(std::vector<bool>* needed) {
  calls_.erase(std::remove_if(calls_.begin(), calls_.end(),
                              [&](const Call& c) { return !(*needed)[c.output]; }),
               calls_.end());
  PruneAggregates(&aggregates_, needed);
  if (calls_.empty() && aggregates_.empty()) {
    return 0;
  }
  for (const Call& c : calls_) {
    (*needed)[c.call.column] = true;
    if (c.call.default_column) {
      (*needed)[*c.call.default_column] = true;
    }
  }
  for (ColumnId key : partition_) {
    (*needed)[key] = true;
  }
  for (const SortKey& key : order_) {
    (*needed)[key.column] = true;
  }
  return std::nullopt;
}

InputNeeds Window::Needs(uint32_t) const {
  InputNeeds needs;
  needs.arranged = OutputProperties::Arrangement{partition_, order_};
  needs.group_numbers = true;
  if (!aggregates_.empty()) {
    needs.stage = "OVER";
    AddAggregateNeeds(aggregates_, &needs);
  }
  return needs;
}

std::vector<std::vector<InputColumn>> Window::CommonTypes() const {
  std::vector<std::vector<InputColumn>> groups;
  for (const Call& c : calls_) {
    if (c.call.default_column) {
      groups.push_back({{0, c.call.column}, {0, *c.call.default_column}});
    }
  }
  return groups;
}

OutputProperties Window::Derive(DeriveContext& c) const {
  // Only to check constants: lowering binds the functions the plan runs.
  core::ObjectArena arena;
  for (const Call& call : calls_) {
    auto bound = BindFunction(call.call.function, call.constant, &arena);
    if (!bound.ok()) {
      c.Fail(bound.status());
    }
  }
  OutputProperties out = c.input(0);
  for (const Call& call : calls_) {
    OutputProperties::Column value =
        out.columns[*out.PositionOf(call.call.column)];
    value.id = call.output;
    out.columns.push_back(value);
  }
  for (const Aggregate& agg : aggregates_) {
    out.columns.push_back(c.ColumnOf(agg.output));
  }
  // Its order has been read, so it can no longer be undone.
  out.open_sort.reset();
  out.full_batches = false;
  return out;
}

void Window::Lower(Lowering* c, const PlanNode& node) const {
  c->LowerInput(node, 0);
  core::exec::WindowSpec spec;
  spec.group_column = c->QueryGroupNumbers(partition_);
  if (!aggregates_.empty()) {
    for (const SortKey& key : order_) {
      spec.order_columns.push_back(c->QueryPosition(key.column));
    }
  }
  for (const Call& item : calls_) {
    core::exec::WindowCall call = item.call;
    // Checked as its output was derived.
    call.function =
        *BindFunction(item.call.function, item.constant, c->arena());
    call.column = c->QueryPosition(item.call.column);
    if (item.call.default_column) {
      call.default_column = c->QueryPosition(*item.call.default_column);
    }
    spec.calls.push_back(call);
  }
  for (const Aggregate& agg : aggregates_) {
    spec.aggregates.push_back(LowerAggregate(c, agg));
  }
  c->AddOperator(c->New<core::exec::Window>(std::move(spec)));
}

const OperationRegistration& Window::registration() const {
  return kRegistration;
}

void Window::Serialize(PlanCodec& c) {
  c.Vec(&partition_);
  c.Vec(&order_);
  calls_.resize(c.Count(calls_.size()));
  for (Call& item : calls_) {
    c.OneOf(core::exec::WindowFunctions(), &item.call.function);
    c.Pod(&item.call.column);
    c.Opt(&item.call.default_column);
    SerializeLiteral(c, &item.constant);
    c.Pod(&item.output);
  }
  SerializeAggregates(c, &aggregates_);
}

}  // namespace perfetto::trace_processor::pipeline
