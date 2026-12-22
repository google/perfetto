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

#include "src/trace_processor/core/exec/limit_per.h"

#include <cstdint>
#include <optional>
#include <utility>

#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/core/exec/group_table.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/util/flex_vector.h"

namespace perfetto::trace_processor::core::exec {

LimitPer::LimitPer(FlexVector<uint32_t> columns,
                   std::optional<uint32_t> limit,
                   uint32_t offset)
    : columns_(std::move(columns)), limit_(limit), offset_(offset) {
  PERFETTO_CHECK(!columns_.empty() && columns_.size() <= GroupTable::kMaxKeys);
}

OperatorState* LimitPer::MakeState(Context& context) const {
  State* s = context.NewState<State>();
  s->groups.set_payload_words(1);
  return s;
}

bool LimitPer::Process(RowBatch& batch, OperatorState& state) const {
  State& s = state.Cast<State>();
  uint32_t count = batch.size();
  if (count == 0) {
    return true;
  }
  s.row_groups.resize(count);
  if (std::optional<uint32_t> bad =
          s.groups.FindOrCreate(batch, columns_, s.row_groups.data())) {
    s.Fail(base::ErrStatus(
        "LIMIT ... PER: key %u must be a column holding one type", *bad + 1));
    return false;
  }
  uint64_t end = limit_ ? uint64_t{offset_} + *limit_ : UINT64_MAX;
  s.kept.resize(count);
  uint32_t* kept = s.kept.data();
  uint32_t n = 0;
  for (uint32_t i = 0; i < count; ++i) {
    int64_t& seen = *s.groups.payload(s.row_groups[i]);
    auto at = static_cast<uint64_t>(seen++);
    kept[n] = i;
    n += at >= offset_ && at < end;
  }
  if (n != count) {
    batch.mutable_selection().Keep(base::Span<const uint32_t>(kept, kept + n));
  }
  return true;
}

}  // namespace perfetto::trace_processor::core::exec
