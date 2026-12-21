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

#include "src/trace_processor/core/exec/intervals_from_events.h"

#include <cstdint>
#include <optional>
#include <utility>

#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/column_view.h"
#include "src/trace_processor/core/exec/context.h"
#include "src/trace_processor/core/exec/interval_lanes.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"

namespace perfetto::trace_processor::core::exec {

struct IntervalsFromEvents::State : OperatorState {
  explicit State(Context& c) : OperatorState(c) {}

  // The batch whose last event's dur is not yet known, and its dur column.
  RowBatch& held = NewForRun<RowBatch>();
  ColumnBuffer& held_dur = NewForRun<ColumnBuffer>();
  bool& held_nulls = NewValue<bool>(false);

  // The last event seen, if no row has followed it, and where its dur goes.
  int64_t*& pending = NewValue<int64_t*>(nullptr);
  uint32_t& pending_lane = NewValue<uint32_t>();
  int64_t& pending_ts = NewValue<int64_t>();
  int64_t& pending_close = NewValue<int64_t>();
  bool& pending_closes = NewValue<bool>(false);
};

OperatorState* IntervalsFromEvents::MakeState(Context& context) const {
  return context.NewState<State>();
}

int64_t IntervalsFromEvents::LastDur(const State& s) const {
  if (!spec_.close_column || !s.pending_closes) {
    return -1;
  }
  // ts is never below zero, so this cannot overflow.
  return s.pending_close > s.pending_ts ? s.pending_close - s.pending_ts : 0;
}

OpResult IntervalsFromEvents::Execute(const RowBatch& in,
                                      RowBatch& out,
                                      OperatorState& state) const {
  auto& s = state.Cast<State>();
  out.Reset();
  uint32_t n = in.size();
  if (n == 0) {
    return OpResult::kNeedMoreInput;
  }
  PERFETTO_DCHECK(IsFlat<Int64>(in.column(spec_.ts_column)));
  EventBatch events(in, spec_.ts_column, spec_.group_column, /*lanes=*/nullptr);
  std::optional<FlatColumnReader<int64_t>> close;
  if (spec_.close_column) {
    PERFETTO_DCHECK(IsFlat<Int64>(in.column(*spec_.close_column)));
    close.emplace(in, *spec_.close_column);
  }
  const uint16_t* indices =
      in.selection().prefix() ? nullptr : in.selection().indices();

  // Laid out as the batch's columns are, so it shares their selection.
  ColumnBuffer buffer = s.context().TakeBuffer(sizeof(int64_t));
  ColumnChunk& chunk = buffer.chunk();
  int64_t* dur = chunk.Values<int64_t>();
  bool nulls = false;
  for (uint32_t row = 0; row < n; ++row) {
    uint32_t at = indices ? indices[row] : row;
    int64_t start;
    bool event = events.ReadTs(row, &start);
    uint32_t lane = events.lane(row);
    if (s.pending) {
      // Rows without a ts sort apart from a lane's events.
      bool next = event && lane == s.pending_lane;
      PERFETTO_DCHECK(!next || start >= s.pending_ts);
      *s.pending = next ? start - s.pending_ts : LastDur(s);
      s.pending = nullptr;
    }
    if (!event) {
      if (!nulls) {
        chunk.SizeValidity();
        chunk.validity.FillBits(0, kMaxBatchRows, true);
        nulls = true;
      }
      chunk.validity.clear(at);
      continue;
    }
    if (PERFETTO_UNLIKELY(start < 0)) {
      s.Fail(LaneBatch::ErrorOf(LaneBatch::Result::kNegative,
                                {"INTERVALS FROM EVENTS", "the input"}));
      return OpResult::kError;
    }
    s.pending = dur + at;
    s.pending_lane = lane;
    s.pending_ts = start;
    if (close) {
      s.pending_closes = close->Read(row, &s.pending_close);
    }
  }
  // The first row of this batch ended the held batch's last event.
  OutputHeld(out, s);
  s.held.CopyFrom(in);
  s.held_dur = std::move(buffer);
  s.held_nulls = nulls;
  return OpResult::kNeedMoreInput;
}

OpResult IntervalsFromEvents::Finish(RowBatch& out,
                                     OperatorState& state) const {
  auto& s = state.Cast<State>();
  out.Reset();
  if (s.pending) {
    *s.pending = LastDur(s);
    s.pending = nullptr;
  }
  OutputHeld(out, s);
  return OpResult::kNeedMoreInput;
}

void IntervalsFromEvents::OutputHeld(RowBatch& out, State& s) const {
  if (s.held.size() == 0) {
    return;
  }
  ColumnChunk& chunk = s.held_dur.chunk();
  ColumnView dur =
      ColumnView::Reference(StorageType{Int64{}}, chunk.Values<int64_t>(),
                            s.held_nulls ? &chunk.validity : nullptr);
  out.CopyFrom(s.held);
  out.AddColumn(dur, std::move(s.held_dur));
  s.held.Reset();
}

}  // namespace perfetto::trace_processor::core::exec
