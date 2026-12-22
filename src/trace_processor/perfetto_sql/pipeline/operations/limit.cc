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

#include "src/trace_processor/perfetto_sql/pipeline/operations/limit.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <vector>

#include "src/trace_processor/core/common/row_estimate.h"
#include "src/trace_processor/core/exec/limit.h"
#include "src/trace_processor/perfetto_sql/pipeline/cost.h"
#include "src/trace_processor/perfetto_sql/pipeline/physical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_serialization.h"

namespace perfetto::trace_processor::pipeline {
namespace ex = core::exec;
namespace {

// The rows a sort must output for a LIMIT of `count` after `offset`, if a sort
// can keep that many.
std::optional<uint32_t> SortKeep(int64_t count, int64_t offset) {
  uint64_t rows = static_cast<uint64_t>(count) +
                  static_cast<uint64_t>(std::max<int64_t>(offset, 0));
  if (rows > std::numeric_limits<uint32_t>::max()) {
    return std::nullopt;
  }
  return static_cast<uint32_t>(rows);
}

}  // namespace

constexpr OperationRegistration Limit::kRegistration{11, &MakeOperation<Limit>};

std::optional<uint32_t> Limit::Prune(std::vector<bool>*) {
  return std::nullopt;
}

OutputProperties Limit::Derive(DeriveContext& c) const {
  OutputProperties out = c.input(0);
  if (count_ >= 0 && out.open_sort) {
    // The sort just before only needs to output the rows read here.
    if (std::optional<uint32_t> keep = SortKeep(count_, offset_)) {
      c.LimitSort(*out.open_sort, *keep);
    }
  }
  out.DropRows();
  out.cost += cost::kLimit;
  if (out.estimate) {
    out.estimate->ApplyLimitOffset(
        count_ >= 0 ? static_cast<double>(count_)
                    : std::numeric_limits<double>::infinity(),
        static_cast<double>(std::max<int64_t>(offset_, 0)));
  }
  return out;
}

bool Limit::PassesEveryRow(const OutputProperties& input) const {
  return count_ >= 0 && offset_ <= 0 && input.estimate &&
         input.estimate->max() <= static_cast<double>(count_);
}

void Limit::Lower(Lowering* c, const PlanNode& node) const {
  c->LowerInput(node, 0);
  std::optional<uint64_t> count;
  if (count_ >= 0) {
    count = static_cast<uint64_t>(count_);
  }
  // A sort which outputs only the rows read here leaves nothing to drop.
  std::optional<uint32_t> sort_keep = c->QuerySortKeep();
  if (count && offset_ <= 0 && sort_keep && *sort_keep == *count) {
    return;
  }
  // Rows kept stay in their input order, so any known arrangement survives.
  c->AddOperator(c->New<ex::Limit>(
      count, static_cast<uint64_t>(std::max<int64_t>(offset_, 0))));
}

const OperationRegistration& Limit::registration() const {
  return kRegistration;
}

void Limit::Serialize(PlanCodec& c) {
  c.Pod(&count_);
  c.Pod(&offset_);
}

}  // namespace perfetto::trace_processor::pipeline
