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

#include "src/trace_processor/perfetto_sql/pipeline/operations/join.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/join.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/perfetto_sql/pipeline/physical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_serialization.h"

namespace perfetto::trace_processor::pipeline {

namespace ex = core::exec;

constexpr OperationRegistration Join::kRegistration{13, &MakeOperation<Join>};

namespace {}  // namespace

std::optional<uint32_t> Join::Prune(std::vector<bool>* needed) {
  outputs_.erase(std::remove_if(outputs_.begin(), outputs_.end(),
                                [&](ColumnId c) { return !(*needed)[c]; }),
                 outputs_.end());
  (*needed)[probe_key_] = true;
  (*needed)[build_key_] = true;
  return std::nullopt;
}

InputNeeds Join::Needs(uint32_t input) const {
  // The executor reads the probe key in whatever integer type it's stored as.
  InputNeeds needs;
  needs.types_first.push_back(
      {input == 0 ? probe_key_ : build_key_, core::Int64{}, input == 0});
  return needs;
}

OutputProperties Join::Derive(DeriveContext& c) const {
  OutputProperties out;
  if (left_) {
    // A left join outputs a batch's unmatched rows after its matched ones, so
    // the output has no known order.
    out.columns = c.input(0).columns;
    out.full_batches = false;
  } else {
    out = c.input(0);
    out.DropRows();
  }
  for (ColumnId column : outputs_) {
    out.columns.push_back(c.ColumnOf(column));
  }
  return out;
}

void Join::Lower(Lowering* c, const PlanNode& node) const {
  c->LowerInput(node, 0);
  // The right side runs as its own side pipeline, which ends in the join's
  // build.
  Lowering& build = c->AddSidePipeline();
  build.LowerInput(node, 1);
  uint32_t key = build.QueryPosition(build_key_);
  // The build side stores only the columns the join outputs.
  core::BitVector unread =
      core::BitVector::CreateWithSize(build.QueryRows().columns.size(), true);
  auto outputs =
      core::FlexVector<ex::JoinSpec::Output>::CreateWithSize(outputs_.size());
  for (size_t i = 0; i < outputs_.size(); ++i) {
    uint32_t position = build.QueryPosition(outputs_[i]);
    unread.clear(position);
    const PlanType& type = build.QueryRows().columns[position].type;
    outputs[i] = {position,
                  type.storage().value_or(core::StorageType{core::Int64{}})};
  }
  uint32_t build_pipeline =
      build.FinishSide(c->New<ex::JoinBuild>(key, std::move(unread)));
  ex::JoinSpec spec{
      left_ ? ex::JoinSpec::Kind::kLeft : ex::JoinSpec::Kind::kInner,
      c->QueryPosition(probe_key_), build_pipeline, std::move(outputs)};
  c->AddOperator(c->New<ex::Join>(std::move(spec)));
}

void Join::Serialize(PlanCodec& c) {
  c.Pod(&left_);
  c.Pod(&probe_key_);
  c.Pod(&build_key_);
  c.Vec(&outputs_);
}

const OperationRegistration& Join::registration() const {
  return kRegistration;
}

}  // namespace perfetto::trace_processor::pipeline
