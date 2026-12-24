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
#include <cstring>
#include <memory>
#include <optional>
#include <utility>

#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_macros.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/row_layout.h"
#include "src/trace_processor/core/common/string_ranks.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/hash_aggregate.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/sort.h"
#include "src/trace_processor/core/util/flex_vector.h"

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
    s.Fail(KeyTypeError("LIMIT ... PER", *bad));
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

TopK::TopK(TopKSpec spec) : spec_(std::move(spec)) {}

Breaker::State* TopK::CreateState(Context& context) const {
  auto state = context.NewState<State>();
  state->rows->SetUnread(&unread_);
  state->spare->SetUnread(&unread_);
  return state;
}

bool TopK::Consume(const RowBatch& in, Breaker::State& state) const {
  auto& s = static_cast<State&>(state);
  if (in.size() == 0) {
    return true;
  }
  // Keys are checked even when no row is output.
  base::Status status = s.rows->CheckKeys(in, spec_.keys, spec_.pool);
  if (status.ok() && spec_.count > 0) {
    status = Add(in, s);
  }
  if (!status.ok()) {
    s.Fail(base::ErrStatus("%s: %s", spec_.stage, status.c_message()));
    return false;
  }
  return true;
}

base::Status TopK::Add(const RowBatch& in, State& s) const {
  if (s.has_cutoff) {
    const RowBatch& passed = BeforeCutoff(in, s);
    base::Status status = s.rows->AppendLaidOut(passed, spec_.keys, spec_.pool,
                                                s.context(), s.keys.data());
    // Not to keep the batch's buffers until the next one.
    s.passed.Reset();
    RETURN_IF_ERROR(status);
  } else {
    RETURN_IF_ERROR(s.rows->Append(in, spec_.keys, spec_.pool, s.context()));
  }
  if (s.rows->size() >=
      uint64_t{spec_.count} + std::max(spec_.count, kMaxBatchRows)) {
    return Prune(s);
  }
  return base::OkStatus();
}

const RowBatch& TopK::BeforeCutoff(const RowBatch& in, State& s) const {
  uint32_t stride = s.rows->layout().stride();
  s.keys.resize(uint64_t{in.size()} * stride);
  uint8_t* keys = s.keys.data();
  s.rows->LayOutKeys(in, spec_.keys, keys);
  s.strings.clear();
  for (uint32_t k = 0; k < spec_.keys.size(); ++k) {
    if (s.rows->is_string(k)) {
      s.strings.push_back(
          FlatColumnReader<StringPool::Id>(in, spec_.keys[k].column));
    }
  }
  s.passing.clear();
  for (uint32_t row = 0, n = in.size(); row < n; ++row) {
    const uint8_t* row_keys = keys + uint64_t{row} * stride;
    // A row equal to the cutoff comes after it, having arrived later.
    if (CompareToCutoff(row, row_keys, s) >= 0) {
      continue;
    }
    uint8_t* to = keys + uint64_t{s.passing.size()} * stride;
    if (to != row_keys) {
      memcpy(to, row_keys, stride);
    }
    s.passing.push_back(row);
  }
  s.passed.CopyFrom(in);
  s.passed.mutable_selection().Keep(base::Span<const uint32_t>(
      s.passing.data(), s.passing.data() + s.passing.size()));
  return s.passed;
}

int TopK::CompareToCutoff(uint32_t row,
                          const uint8_t* keys,
                          const State& s) const {
  const RowLayout& layout = s.rows->layout();
  if (s.cutoff_strings.empty()) {
    return memcmp(keys, s.cutoff.data(), layout.stride());
  }
  const FlatColumnReader<StringPool::Id>* string = s.strings.data();
  for (uint32_t k = 0; k < spec_.keys.size(); ++k) {
    const RowLayout::Slot& slot = layout.slot(k);
    int c;
    if (s.rows->is_string(k)) {
      StringPool::Id id;
      bool present = (string++)->Read(row, &id);
      const std::optional<StringPool::Id>& cutoff = s.cutoff_strings[k];
      if (!present || !cutoff) {
        // Nulls come first, as in Sort.
        c = int{present} - int{cutoff.has_value()};
      } else {
        c = StringRanks::Compare(*spec_.pool, id, *cutoff);
      }
      c = slot.descending ? -c : c;
    } else {
      uint32_t end = k + 1 < spec_.keys.size() ? layout.slot(k + 1).offset
                                               : layout.stride();
      c = memcmp(keys + slot.offset, s.cutoff.data() + slot.offset,
                 end - slot.offset);
    }
    if (c != 0) {
      return c;
    }
  }
  return 0;
}

base::Status TopK::Prune(State& s) const {
  SortedRows& rows = *s.rows;
  rows.Sort();
  rows.order().resize(spec_.count);
  RowBatch first;
  for (uint32_t at = 0; at < spec_.count;) {
    at += rows.GatherInPlace(&first, at, s.context());
    RETURN_IF_ERROR(
        s.spare->Append(first, spec_.keys, spec_.pool, s.context()));
  }
  rows.Clear();
  std::swap(s.rows, s.spare);

  const SortedRows& kept = *s.rows;
  uint32_t last = spec_.count - 1;
  uint32_t stride = kept.layout().stride();
  s.cutoff.resize(stride);
  memcpy(s.cutoff.data(), kept.keys(last), stride);
  s.cutoff_strings.clear();
  for (uint32_t k = 0; k < spec_.keys.size(); ++k) {
    if (kept.is_string(k)) {
      s.cutoff_strings.resize(spec_.keys.size());
      s.cutoff_strings[k] = kept.string(k, last);
    }
  }
  s.has_cutoff = true;
  return base::OkStatus();
}

bool TopK::Finalize(Breaker::State& state) const {
  SortedRows& rows = *static_cast<State&>(state).rows;
  rows.Sort();
  if (spec_.count < rows.size()) {
    rows.order().resize(spec_.count);
  }
  return true;
}

bool TopK::Serve(RowBatch& out, Breaker::State& state) const {
  auto& s = static_cast<State&>(state);
  if (s.emitted == s.rows->order().size()) {
    return false;
  }
  s.emitted += s.rows->GatherInPlace(&out, s.emitted, s.context());
  return true;
}

}  // namespace perfetto::trace_processor::core::exec
