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

#include "src/trace_processor/perfetto_sql/pipeline/operations/intervals_from_events.h"

#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/intervals_from_events.h"
#include "src/trace_processor/core/exec/pipeline.h"
#include "src/trace_processor/perfetto_sql/pipeline/physical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_serialization.h"

namespace perfetto::trace_processor::pipeline {
namespace ex = core::exec;

constexpr OperationRegistration IntervalsFromEvents::kRegistration{
    14, &MakeOperation<IntervalsFromEvents>};

std::optional<uint32_t> IntervalsFromEvents::Prune(std::vector<bool>* needed) {
  // Every row passes through unchanged, so without its dur it does nothing.
  if (!(*needed)[dur_]) {
    return 0;
  }
  (*needed)[ts_] = true;
  for (ColumnId key : keys_) {
    (*needed)[key] = true;
  }
  if (close_) {
    (*needed)[*close_] = true;
  }
  return std::nullopt;
}

InputNeeds IntervalsFromEvents::Needs(uint32_t) const {
  InputNeeds needs = EventLaneNeeds("INTERVALS FROM EVENTS", ts_, keys_);
  if (close_) {
    needs.types_first.push_back({*close_, core::Int64{}, false});
  }
  return needs;
}

OutputProperties IntervalsFromEvents::Derive(DeriveContext& c) const {
  OutputProperties out = c.input(0);
  out.columns.push_back(c.ColumnOf(dur_));
  // Its order has been read, so it can no longer be undone.
  out.open_sort.reset();
  return out;
}

void IntervalsFromEvents::Lower(Lowering* c, const PlanNode& node) const {
  c->LowerInput(node, 0);
  ex::IntervalsFromEventsSpec spec;
  spec.ts_column = c->QueryPosition(ts_);
  if (!keys_.empty()) {
    spec.group_column = c->QueryPosition(*c->QueryRows().GroupNumbersOf(keys_));
  }
  if (close_) {
    spec.close_column = c->QueryPosition(*close_);
  }
  c->AddOperator(c->New<ex::IntervalsFromEvents>(std::move(spec)));
}

const OperationRegistration& IntervalsFromEvents::registration() const {
  return kRegistration;
}

void IntervalsFromEvents::Serialize(PlanCodec& c) {
  c.Pod(&ts_);
  c.Vec(&keys_);
  c.Opt(&close_);
  c.Pod(&dur_);
}

}  // namespace perfetto::trace_processor::pipeline
