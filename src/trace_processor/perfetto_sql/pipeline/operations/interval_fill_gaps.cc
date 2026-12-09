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

#include "src/trace_processor/perfetto_sql/pipeline/operations/interval_fill_gaps.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "perfetto/base/logging.h"
#include "src/trace_processor/core/common/row_estimate.h"
#include "src/trace_processor/core/exec/interval_fill_gaps.h"
#include "src/trace_processor/core/exec/pipeline.h"
#include "src/trace_processor/perfetto_sql/pipeline/physical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_serialization.h"

namespace perfetto::trace_processor::pipeline {
namespace ex = core::exec;

constexpr OperationRegistration IntervalFillGaps::kRegistration{
    6, &MakeOperation<IntervalFillGaps>};

namespace {}  // namespace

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

}  // namespace perfetto::trace_processor::pipeline
