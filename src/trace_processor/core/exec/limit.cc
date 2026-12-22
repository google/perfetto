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

#include "src/trace_processor/core/exec/limit.h"

#include <algorithm>
#include <cstdint>
#include <optional>

#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"

namespace perfetto::trace_processor::core::exec {

Limit::Limit(std::optional<uint64_t> limit, uint64_t offset)
    : limit_(limit), offset_(offset) {}

OperatorState* Limit::MakeState(Context& context) const {
  return context.NewState<State>();
}

OpResult Limit::Execute(const RowBatch& in,
                        RowBatch& out,
                        OperatorState& state) const {
  State& s = state.Cast<State>();
  uint32_t size = in.size();
  auto skip =
      static_cast<uint32_t>(std::min<uint64_t>(offset_ - s.skipped, size));
  s.skipped += skip;
  uint32_t keep = size - skip;
  if (limit_) {
    keep = static_cast<uint32_t>(std::min<uint64_t>(keep, *limit_ - s.kept));
  }
  s.kept += keep;
  if (keep == 0) {
    out.Reset();
  } else {
    out.CopyFrom(in);
    if (keep != size) {
      out.mutable_selection().KeepRange(skip, keep);
    }
  }
  return limit_ && s.kept == *limit_ ? OpResult::kFinished
                                     : OpResult::kNeedMoreInput;
}

}  // namespace perfetto::trace_processor::core::exec
