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

#include "perfetto/ext/base/span.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/join.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/perfetto_sql/pipeline/physical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_serialization.h"

namespace perfetto::trace_processor::pipeline {

namespace ex = core::exec;

constexpr OperationRegistration Join::kRegistration{13, &MakeOperation<Join>};

std::optional<uint32_t> Join::Prune(std::vector<bool>* needed) {
  outputs_.erase(std::remove_if(outputs_.begin(), outputs_.end(),
                                [&](ColumnId c) { return !(*needed)[c]; }),
                 outputs_.end());
  for (ColumnId key : probe_keys_) {
    (*needed)[key] = true;
  }
  for (ColumnId key : build_keys_) {
    (*needed)[key] = true;
  }
  return std::nullopt;
}

std::optional<uint32_t> Join::MovesCondition(ColumnId column) const {
  auto has = [column](base::Span<const ColumnId> columns) {
    return std::find(columns.begin(), columns.end(), column) != columns.end();
  };
  if (!has(outputs_) && !has(build_keys_)) {
    return 0;
  }
  if (kind_ == ex::JoinSpec::Kind::kInner) {
    return 1;
  }
  return std::nullopt;
}

std::vector<std::vector<InputColumn>> Join::CommonTypes() const {
  // Keys are compared across the two sides, so each pair must have one type.
  std::vector<std::vector<InputColumn>> common;
  for (size_t k = 0; k < probe_keys_.size(); ++k) {
    common.push_back({{0, probe_keys_[k]}, {1, build_keys_[k]}});
  }
  return common;
}

OutputProperties Join::Derive(DeriveContext& c) const {
  OutputProperties out;
  // Rounds keep the input's order and uniqueness only if each key has one row.
  const OutputProperties& build = c.input(1);
  bool fans_out = std::none_of(build_keys_.begin(), build_keys_.end(),
                               [&](ColumnId k) { return build.IsUnique(k); });
  if (kind_ == ex::JoinSpec::Kind::kLeft) {
    // A left join outputs a batch's unmatched rows after its matched ones, so
    // the output has no known order.
    out.columns = c.input(0).columns;
    out.full_batches = false;
  } else {
    out = c.input(0);
    out.DropRows();
    if (fans_out) {
      out.arrangements.clear();
      out.unique.clear();
    }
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
  // The build side stores only the columns the join outputs.
  core::FlexVector<uint32_t> keys;
  for (ColumnId key : build_keys_) {
    keys.push_back(build.QueryPosition(key));
  }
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
  uint32_t build_pipeline = build.FinishSide(
      c->New<ex::JoinBuild>(std::move(keys), std::move(unread)));
  core::FlexVector<uint32_t> probe_keys;
  for (ColumnId key : probe_keys_) {
    probe_keys.push_back(c->QueryPosition(key));
  }
  ex::JoinSpec spec{kind_, std::move(probe_keys), build_pipeline,
                    std::move(outputs)};
  c->AddOperator(c->New<ex::Join>(std::move(spec)));
}

void Join::Serialize(PlanCodec& c) {
  c.Pod(&kind_);
  c.Vec(&probe_keys_);
  c.Vec(&build_keys_);
  c.Vec(&outputs_);
}

const OperationRegistration& Join::registration() const {
  return kRegistration;
}

}  // namespace perfetto::trace_processor::pipeline
