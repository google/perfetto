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

#include "src/trace_processor/perfetto_sql/pipeline/operations/interval.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "perfetto/base/logging.h"
#include "src/trace_processor/core/common/row_estimate.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/interval_flatten.h"
#include "src/trace_processor/core/exec/interval_intersect.h"
#include "src/trace_processor/core/exec/interval_lanes.h"
#include "src/trace_processor/core/exec/interval_resample.h"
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
  spec.group_column = c->QueryGroupNumbers(keys_);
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

namespace ex = core::exec;

constexpr OperationRegistration IntervalKeyOverlapping::kRegistration{
    16, &MakeOperation<IntervalKeyOverlapping>};

std::optional<uint32_t> IntervalKeyOverlapping::Prune(
    std::vector<bool>* needed) {
  // As with TREE KEY PATHS, an unread key skips the stage and its checks.
  if (!(*needed)[key_]) {
    return 0;
  }
  (*needed)[ts_] = true;
  (*needed)[dur_] = true;
  for (ColumnId column : keys_) {
    (*needed)[column] = true;
  }
  return std::nullopt;
}

InputNeeds IntervalKeyOverlapping::Needs(uint32_t) const {
  return IntervalLaneNeeds("INTERVAL KEY OVERLAPPING", ts_, dur_, keys_);
}

OutputProperties IntervalKeyOverlapping::Derive(DeriveContext& c) const {
  OutputProperties out = c.input(0);
  out.open_sort.reset();
  out.columns.push_back(c.ColumnOf(key_));
  return out;
}

void IntervalKeyOverlapping::Lower(Lowering* c, const PlanNode& node) const {
  c->LowerInput(node, 0);
  c->AddOperator(c->New<ex::IntervalKeyOverlapping>(
      c->QueryIntervalLanes(ts_, dur_, keys_)));
}

const OperationRegistration& IntervalKeyOverlapping::registration() const {
  return kRegistration;
}

void IntervalKeyOverlapping::Serialize(PlanCodec& c) {
  c.Pod(&ts_);
  c.Pod(&dur_);
  c.Vec(&keys_);
  c.Pod(&key_);
}

namespace ex = core::exec;

constexpr OperationRegistration IntervalFillGaps::kRegistration{
    6, &MakeOperation<IntervalFillGaps>};

std::optional<uint32_t> IntervalFillGaps::Prune(std::vector<bool>* needed) {
  outputs_.erase(std::remove_if(outputs_.begin(), outputs_.end(),
                                [&](const Output& output) {
                                  return !(*needed)[output.column];
                                }),
                 outputs_.end());
  // ts, dur and the PER columns on both sides decide where the fillers go.
  for (ColumnId id : {ts_, dur_, background_ts_, background_dur_}) {
    (*needed)[id] = true;
  }
  for (ColumnId key : keys_) {
    (*needed)[key] = true;
  }
  for (ColumnId key : background_keys_) {
    (*needed)[key] = true;
  }
  for (const Output& output : outputs_) {
    (*needed)[output.input] = true;
    if (output.background) {
      (*needed)[*output.background] = true;
    }
  }
  return std::nullopt;
}

InputNeeds IntervalFillGaps::Needs(uint32_t input) const {
  const char* stage = "INTERVAL FILL GAPS";
  return input == 0 ? IntervalLaneNeeds(stage, ts_, dur_, keys_)
                    : IntervalLaneNeeds(stage, background_ts_, background_dur_,
                                        background_keys_);
}

std::vector<std::vector<InputColumn>> IntervalFillGaps::CommonTypes() const {
  std::vector<std::vector<InputColumn>> common;
  // Columns present on both sides are converted to a common type.
  for (const Output& output : outputs_) {
    if (output.background) {
      common.push_back({{0, output.input}, {1, *output.background}});
    }
  }
  // PER columns are numbered in one table, so both sides need one type even
  // if they are not output.
  for (size_t k = 0; k < background_keys_.size(); ++k) {
    common.push_back({{0, keys_[k]}, {1, background_keys_[k]}});
  }
  return common;
}

OutputProperties IntervalFillGaps::Derive(DeriveContext& c) const {
  // The output has no known order. Filler batches can be small.
  OutputProperties out;
  for (const Output& output : outputs_) {
    out.columns.push_back(c.ColumnOf(output.column));
  }
  out.full_batches = false;
  const std::optional<core::RowModel>& in = c.input(0).estimate;
  const std::optional<core::RowModel>& bg = c.input(1).estimate;
  if (in && bg) {
    // A background interval has a filler per lane and per input row it spans.
    double max = in->max() + bg->max() * (2 * in->max() + 1);
    out.estimate =
        core::RowModel(max, std::min(in->estimated() + bg->estimated(), max));
  }
  return out;
}

void IntervalFillGaps::Lower(Lowering* c, const PlanNode& node) const {
  const auto& fill = *this;
  c->LowerInput(node, 0);
  // The background is read from its own side pipeline.
  Lowering& background = c->AddSidePipeline();
  background.LowerInput(node, 1);

  ex::IntervalFillGapsSpec spec;
  spec.input = c->QueryIntervalLanes(fill.ts_, fill.dur_, fill.keys_);
  spec.background.lanes = background.QueryIntervalLanes(
      fill.background_ts_, fill.background_dur_, fill.background_keys_);
  for (const Output& output : fill.outputs_) {
    ex::IntervalFillGapsSpec::Output lowered;
    lowered.input = c->QueryPosition(output.input);
    if (output.background) {
      // Only the background columns fillers take are kept.
      lowered.background =
          static_cast<uint32_t>(spec.background.retained_columns.size());
      spec.background.retained_columns.push_back(
          background.QueryPosition(*output.background));
    }
    const auto& column = c->plan().columns()[output.column];
    lowered.fallback =
        column.type.storage().value_or(core::StorageType{core::Int64{}});
    lowered.name = c->plan().names().text(column.name);
    spec.outputs.push_back(std::move(lowered));
  }
  spec.background.pipeline = background.FinishSide();
  c->AddOperator(c->New<ex::IntervalFillGaps>(std::move(spec)));
}

const OperationRegistration& IntervalFillGaps::registration() const {
  return kRegistration;
}

void IntervalFillGaps::Serialize(PlanCodec& c) {
  c.Pod(&ts_);
  c.Pod(&dur_);
  c.Vec(&keys_);
  c.Pod(&background_ts_);
  c.Pod(&background_dur_);
  c.Vec(&background_keys_);
  outputs_.resize(c.Count(outputs_.size()));
  PERFETTO_NO_VECTORIZE_LOOP
  for (Output& output : outputs_) {
    c.Pod(&output.column);
    c.Pod(&output.input);
    c.Opt(&output.background);
  }
}

namespace ex = core::exec;

constexpr OperationRegistration IntervalResample::kRegistration{
    18, &MakeOperation<IntervalResample>};

std::optional<uint32_t> IntervalResample::Prune(std::vector<bool>* needed) {
  (*needed)[ts_] = true;
  (*needed)[dur_] = true;
  (*needed)[width_] = true;
  (*needed)[weight_] = true;
  return std::nullopt;
}

InputNeeds IntervalResample::Needs(uint32_t) const {
  InputNeeds needs = IntervalLaneNeeds("INTERVAL RESAMPLE", ts_, dur_, {});
  needs.types_first.push_back({width_, core::Int64{}, false});
  needs.types_first.push_back({weight_, core::Int64{}, false});
  return needs;
}

OutputProperties IntervalResample::Derive(DeriveContext& c) const {
  OutputProperties out;
  out.columns.push_back(c.ColumnOf(out_ts_));
  out.columns.push_back(c.ColumnOf(total_));
  out.arrangements.push_back({{}, {{out_ts_, false}}});
  out.full_batches = false;
  return out;
}

void IntervalResample::Lower(Lowering* c, const PlanNode& node) const {
  c->LowerInput(node, 0);
  c->AddOperator(c->New<ex::IntervalResample>(
      c->QueryIntervalLanes(ts_, dur_, {}), c->QueryPosition(width_),
      c->QueryPosition(weight_)));
}

const OperationRegistration& IntervalResample::registration() const {
  return kRegistration;
}

void IntervalResample::Serialize(PlanCodec& c) {
  c.Pod(&ts_);
  c.Pod(&dur_);
  c.Pod(&width_);
  c.Pod(&weight_);
  c.Pod(&out_ts_);
  c.Pod(&total_);
}

constexpr OperationRegistration IntervalFlatten::kRegistration{
    3, &MakeOperation<IntervalFlatten>};

std::optional<uint32_t> IntervalFlatten::Prune(std::vector<bool>* needed) {
  auto& flatten = *this;
  PruneAggregates(&aggregates_, needed);
  // Unlike a fold, it stays with no aggregates left: its rows are segments.
  (*needed)[flatten.ts_] = true;
  (*needed)[flatten.dur_] = true;
  for (ColumnId key : flatten.keys_) {
    (*needed)[key] = true;
  }
  return std::nullopt;
}

InputNeeds IntervalFlatten::Needs(uint32_t) const {
  InputNeeds needs = IntervalLaneNeeds("INTERVAL FLATTEN", ts_, dur_, keys_);
  AddAggregateNeeds(aggregates_, &needs);
  needs.full_batches = true;
  return needs;
}

OutputProperties IntervalFlatten::Derive(DeriveContext& c) const {
  // Its rows are the segments. Segments are output as each one ends, so batches
  // can be small. The operator always outputs group numbers.
  OutputProperties out;
  out.columns.push_back(c.ColumnOf(out_ts_));
  out.columns.push_back(c.ColumnOf(out_dur_));
  for (ColumnId key : keys_) {
    out.columns.push_back(c.ColumnOf(key));
  }
  AddAggregateColumns(aggregates_, c, &out);
  OutputProperties::Column groups = c.NewColumn();
  out.columns.push_back(groups);
  out.arrangements.push_back({keys_, {{out_ts_, false}}});
  if (!keys_.empty()) {
    out.group_numbers.push_back({keys_, groups.id});
  }
  out.full_batches = false;
  return out;
}

void IntervalFlatten::Lower(Lowering* c, const PlanNode& node) const {
  c->LowerInput(node, 0);
  ex::IntervalFlattenSpec spec;
  spec.lanes = c->QueryIntervalLanes(ts_, dur_, keys_);
  for (const Aggregate& agg : aggregates_) {
    spec.aggregates.push_back(LowerAggregate(c, agg));
  }
  c->AddOperator(c->New<ex::IntervalFlatten>(std::move(spec)));
}

const OperationRegistration& IntervalFlatten::registration() const {
  return kRegistration;
}

void IntervalFlatten::Serialize(PlanCodec& c) {
  c.Pod(&ts_);
  c.Pod(&dur_);
  c.Vec(&keys_);
  SerializeAggregates(c, &aggregates_);
  c.Pod(&out_ts_);
  c.Pod(&out_dur_);
}

namespace ex = core::exec;

constexpr OperationRegistration IntervalIntersect::kRegistration{
    2, &MakeOperation<IntervalIntersect>};

std::optional<uint32_t> IntervalIntersect::Prune(std::vector<bool>* needed) {
  // An intersection passes on only the operand columns used after it, but
  // reads each operand's bounds and partition columns to find the regions.
  auto& isect = *this;
  for (IntervalIntersect::Operand& operand : isect.operands_) {
    auto& carried = operand.carried;
    carried.erase(std::remove_if(carried.begin(), carried.end(),
                                 [&](ColumnId id) { return !(*needed)[id]; }),
                  carried.end());
  }
  for (const IntervalIntersect::Operand& operand : isect.operands_) {
    (*needed)[operand.ts] = true;
    (*needed)[operand.dur] = true;
    for (ColumnId key : operand.keys) {
      (*needed)[key] = true;
    }
  }
  return std::nullopt;
}

InputNeeds IntervalIntersect::Needs(uint32_t input) const {
  const Operand& operand = operands_[input];
  return IntervalLaneNeeds("INTERVAL INTERSECTION", operand.ts, operand.dur,
                           operand.keys);
}

std::vector<std::vector<InputColumn>> IntervalIntersect::CommonTypes() const {
  // Keys are compared across operands, so each key must have the same type in
  // all of them.
  std::vector<std::vector<InputColumn>> common;
  size_t key_count = operands_.empty() ? 0 : operands_[0].keys.size();
  for (size_t k = 0; k < key_count; ++k) {
    std::vector<InputColumn> same;
    for (uint32_t i = 0; i < operands_.size(); ++i) {
      same.push_back({i, operands_[i].keys[k]});
    }
    common.push_back(std::move(same));
  }
  return common;
}

OutputProperties IntervalIntersect::Derive(DeriveContext& c) const {
  // The region's bounds come first, then each operand's carried columns in
  // turn.
  OutputProperties out;
  out.columns.push_back(c.ColumnOf(ts_));
  out.columns.push_back(c.ColumnOf(dur_));
  for (const Operand& operand : operands_) {
    for (ColumnId id : operand.carried) {
      out.columns.push_back(c.ColumnOf(id));
    }
  }
  // The output is grouped by the keys, if every key is carried to the output by
  // some operand.
  size_t key_count = operands_.empty() ? 0 : operands_[0].keys.size();
  std::vector<ColumnId> carried_keys;
  for (size_t k = 0; k < key_count; ++k) {
    for (const Operand& operand : operands_) {
      if (Contains(operand.carried, operand.keys[k])) {
        carried_keys.push_back(operand.keys[k]);
        break;
      }
    }
  }
  if (key_count > 0 && carried_keys.size() == key_count) {
    out.arrangements.push_back({carried_keys, {}});
  }
  // Each region starts at an operand's bound.
  double max = 0;
  double estimated = std::numeric_limits<double>::infinity();
  for (uint32_t i = 0; i < operands_.size(); ++i) {
    const std::optional<core::RowModel>& in = c.input(i).estimate;
    if (!in) {
      return out;
    }
    max += in->max();
    estimated = std::min(estimated, in->estimated());
  }
  out.estimate = core::RowModel(max, std::min(estimated, max));
  return out;
}

void IntervalIntersect::Lower(Lowering* c, const PlanNode& node) const {
  PERFETTO_DCHECK(!c->has_source());
  PERFETTO_DCHECK(operands_.size() == node.children().size());
  // Each operand is read from its own side pipeline.
  std::vector<ex::CollectedInputSpec> inputs;
  for (uint32_t i = 0; i < operands_.size(); i++) {
    const Operand& operand = operands_[i];
    Lowering& side = c->AddSidePipeline();
    side.LowerInput(node, i);
    ex::CollectedInputSpec lowered;
    lowered.lanes =
        side.QueryIntervalLanes(operand.ts, operand.dur, operand.keys);
    for (ColumnId id : operand.carried) {
      lowered.retained_columns.push_back(side.QueryPosition(id));
    }
    lowered.pipeline = side.FinishSide();
    inputs.push_back(std::move(lowered));
  }
  c->SetSource(c->New<ex::IntervalIntersect>(std::move(inputs)));
}

const OperationRegistration& IntervalIntersect::registration() const {
  return kRegistration;
}

void IntervalIntersect::Serialize(PlanCodec& c) {
  c.Pod(&ts_);
  c.Pod(&dur_);
  operands_.resize(c.Count(operands_.size()));
  PERFETTO_NO_VECTORIZE_LOOP
  for (Operand& operand : operands_) {
    c.Pod(&operand.ts);
    c.Pod(&operand.dur);
    c.Vec(&operand.keys);
    c.Vec(&operand.carried);
  }
}

}  // namespace perfetto::trace_processor::pipeline
