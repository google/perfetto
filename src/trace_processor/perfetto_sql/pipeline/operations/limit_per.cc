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

#include "src/trace_processor/perfetto_sql/pipeline/operations/limit_per.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "src/trace_processor/core/exec/limit_per.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/perfetto_sql/pipeline/physical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_serialization.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_types.h"

namespace perfetto::trace_processor::pipeline {
namespace ex = core::exec;
namespace {

// Batches count rows in uint32_t, so more than that many is as good as all.
uint32_t ClampToRows(int64_t value) {
  return static_cast<uint32_t>(
      std::clamp<int64_t>(value, 0, std::numeric_limits<uint32_t>::max()));
}

}  // namespace

constexpr OperationRegistration LimitPer::kRegistration{
    17, &MakeOperation<LimitPer>};

std::optional<uint32_t> LimitPer::Prune(std::vector<bool>* needed) {
  for (ColumnId column : columns_) {
    (*needed)[column] = true;
  }
  return std::nullopt;
}

// A condition on the columns keeps or drops whole groups.
std::optional<uint32_t> LimitPer::MovesCondition(ColumnId column) const {
  if (!Contains(columns_, column)) {
    return std::nullopt;
  }
  return 0;
}

OutputProperties LimitPer::Derive(DeriveContext& c) const {
  OutputProperties out = c.input(0);
  out.DropRows();
  return out;
}

void LimitPer::Lower(Lowering* c, const PlanNode& node) const {
  c->LowerInput(node, 0);
  core::FlexVector<uint32_t> positions;
  positions.reserve(columns_.size());
  for (ColumnId column : columns_) {
    positions.push_back(c->QueryPosition(column));
  }
  std::optional<uint32_t> count;
  if (count_ >= 0) {
    count = ClampToRows(count_);
  }
  // Rows kept stay in their input order, so any known arrangement survives.
  c->AddOperator(
      c->New<ex::LimitPer>(std::move(positions), count, ClampToRows(offset_)));
}

const OperationRegistration& LimitPer::registration() const {
  return kRegistration;
}

void LimitPer::Serialize(PlanCodec& c) {
  c.Vec(&columns_);
  c.Pod(&count_);
  c.Pod(&offset_);
}

}  // namespace perfetto::trace_processor::pipeline
