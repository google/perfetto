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

#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "src/trace_processor/core/exec/functions.h"
#include "src/trace_processor/core/exec/window.h"
#include "src/trace_processor/core/util/object_arena.h"
#include "src/trace_processor/perfetto_sql/pipeline/aggregate.h"
#include "src/trace_processor/perfetto_sql/pipeline/literal.h"
#include "src/trace_processor/perfetto_sql/pipeline/physical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_serialization.h"

namespace perfetto::trace_processor::pipeline {

constexpr OperationRegistration Window::kRegistration{15,
                                                      &MakeOperation<Window>};

std::optional<uint32_t> Window::Prune(std::vector<bool>* needed) {
  if (!(*needed)[value_]) {
    return 0;
  }
  (*needed)[call_.column] = true;
  if (call_.default_column) {
    (*needed)[*call_.default_column] = true;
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
  return needs;
}

std::vector<std::vector<InputColumn>> Window::CommonTypes() const {
  if (!call_.default_column) {
    return {};
  }
  return {{{0, call_.column}, {0, *call_.default_column}}};
}

OutputProperties Window::Derive(DeriveContext& c) const {
  // Only to check the constant: lowering binds the function the plan runs.
  core::ObjectArena arena;
  auto bound = BindFunction(call_.function, constant_, &arena);
  if (!bound.ok()) {
    c.Fail(bound.status());
  }
  OutputProperties out = c.input(0);
  OutputProperties::Column value = out.columns[*out.PositionOf(call_.column)];
  value.id = value_;
  out.columns.push_back(value);
  // Its order has been read, so it can no longer be undone.
  out.open_sort.reset();
  out.full_batches = false;
  return out;
}

void Window::Lower(Lowering* c, const PlanNode& node) const {
  c->LowerInput(node, 0);
  core::exec::WindowSpec spec;
  spec.group_column = c->QueryGroupNumbers(partition_);
  core::exec::WindowCall call = call_;
  // Checked as its output was derived.
  call.function = *BindFunction(call_.function, constant_, c->arena());
  call.column = c->QueryPosition(call_.column);
  if (call_.default_column) {
    call.default_column = c->QueryPosition(*call_.default_column);
  }
  spec.calls.push_back(call);
  c->AddOperator(c->New<core::exec::Window>(std::move(spec)));
}

const OperationRegistration& Window::registration() const {
  return kRegistration;
}

void Window::Serialize(PlanCodec& c) {
  c.Vec(&partition_);
  c.Vec(&order_);
  c.OneOf(core::exec::WindowFunctions(), &call_.function);
  c.Pod(&call_.column);
  c.Opt(&call_.default_column);
  SerializeLiteral(c, &constant_);
  c.Pod(&value_);
}

constexpr OperationRegistration WindowAggregate::kRegistration{
    18, &MakeOperation<WindowAggregate>};

std::optional<uint32_t> WindowAggregate::Prune(std::vector<bool>* needed) {
  PruneAggregates(&aggregates_, needed);
  if (aggregates_.empty()) {
    return 0;
  }
  for (ColumnId key : partition_) {
    (*needed)[key] = true;
  }
  for (const SortKey& key : order_) {
    (*needed)[key.column] = true;
  }
  return std::nullopt;
}

InputNeeds WindowAggregate::Needs(uint32_t) const {
  InputNeeds needs;
  needs.stage = "OVER";
  needs.arranged = OutputProperties::Arrangement{partition_, order_};
  needs.group_numbers = true;
  AddAggregateNeeds(aggregates_, &needs);
  return needs;
}

OutputProperties WindowAggregate::Derive(DeriveContext& c) const {
  OutputProperties out = c.input(0);
  AddAggregateColumns(aggregates_, c, &out);
  // Its order has been read, so it can no longer be undone.
  out.open_sort.reset();
  out.full_batches = false;
  return out;
}

void WindowAggregate::Lower(Lowering* c, const PlanNode& node) const {
  c->LowerInput(node, 0);
  core::exec::WindowSpec spec;
  spec.group_column = c->QueryGroupNumbers(partition_);
  for (const SortKey& key : order_) {
    spec.order_columns.push_back(c->QueryPosition(key.column));
  }
  for (const Aggregate& agg : aggregates_) {
    spec.aggregates.push_back(LowerAggregate(c, agg));
  }
  c->AddOperator(c->New<core::exec::Window>(std::move(spec)));
}

const OperationRegistration& WindowAggregate::registration() const {
  return kRegistration;
}

void WindowAggregate::Serialize(PlanCodec& c) {
  c.Vec(&partition_);
  c.Vec(&order_);
  SerializeAggregates(c, &aggregates_);
}

}  // namespace perfetto::trace_processor::pipeline
