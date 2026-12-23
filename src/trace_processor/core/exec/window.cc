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

#include "src/trace_processor/core/exec/window.h"

#include <algorithm>
#include <cstdint>
#include <numeric>
#include <optional>
#include <utility>

#include "perfetto/base/status.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/aggregate_function.h"
#include "src/trace_processor/core/exec/buffer_pool.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/context.h"
#include "src/trace_processor/core/exec/group_table.h"
#include "src/trace_processor/core/exec/row_store.h"
#include "src/trace_processor/core/exec/window_function.h"

namespace perfetto::trace_processor::core::exec {

struct Window::State : OperatorState {
  explicit State(Context& c) : OperatorState(c) {}

  RowStore& rows = NewForRun<RowStore>();
  // While a partition is output: by call, its column's, its default's and null.
  FlexVector<GatherSource>& sources = NewForRun<FlexVector<GatherSource>>();
  RowBatch& part = NewScratch<RowBatch>();
  FlexVector<uint32_t>& places = NewScratch<FlexVector<uint32_t>>();
  FlexVector<uint16_t>& kept = NewScratch<FlexVector<uint16_t>>();
  // By call, what its function prepared of the partition held.
  FlexVector<uint64_t>& prepared = NewForRun<FlexVector<uint64_t>>();
  // The partition row each output row of a call reads.
  FlexVector<uint64_t>& reads = NewScratch<FlexVector<uint64_t>>();
  // The rows of the partition held which tie, numbered in order, and by row
  // held, where its state is.
  GroupTable& ties = NewForRun<GroupTable>();
  FlexVector<uint32_t>& row_ties = NewForRun<FlexVector<uint32_t>>();
  // By tie, each aggregate's state, then once output, by tie, the running one.
  FlexVector<int64_t>& states = NewForRun<FlexVector<int64_t>>();
  // By aggregate: see GroupStates::seen.
  FlexVector<SeenBytes*>& seen = NewForState<FlexVector<SeenBytes*>>();
  FlexVector<GroupMerge>& merges = NewScratch<FlexVector<GroupMerge>>();
  AggregateInputLoader& input = NewScratch<AggregateInputLoader>();
  FlexVector<int64_t>& values = NewScratch<FlexVector<int64_t>>();
  BitVector& valid = NewScratch<BitVector>();
  // Whether the partition held is being output.
  bool& emitting = NewValue<bool>(false);
  // The partition held, the input row to hold from next and the rows output.
  uint32_t& group = NewValue<uint32_t>();
  uint32_t& resume = NewValue<uint32_t>();
  uint32_t& emitted = NewValue<uint32_t>();
};

Window::Window(WindowSpec spec) : spec_(std::move(spec)) {
  for (const AggregateCall& call : spec_.aggregates) {
    offsets_.push_back(stride_);
    stride_ += call.function->state_words();
  }
}

void Window::DescribeColumns(StepColumns* out) const {
  out->keeps = StepColumns::Keeps::kAll;
  out->added =
      static_cast<uint32_t>(spec_.calls.size() + spec_.aggregates.size());
  for (const WindowCall& call : spec_.calls) {
    out->held_reads.push_back(call.column);
    if (call.default_column) {
      out->held_reads.push_back(*call.default_column);
    }
  }
  out->reads = FlexVector<uint32_t>::CopyOf(out->held_reads);
  DescribeAggregateReads(spec_.aggregates, out);
  out->reads.append(spec_.order_columns);
  if (spec_.group_column) {
    out->reads.push_back(*spec_.group_column);
  }
}

OperatorState* Window::MakeState(Context& context) const {
  auto* state = context.NewState<State>();
  state->rows.SetUnread(&unread_);
  for (uint32_t a = 0; a < spec_.aggregates.size(); ++a) {
    state->seen.push_back(&state->NewForRun<SeenBytes>());
  }
  return state;
}

OpResult Window::Execute(const RowBatch& in,
                         RowBatch& out,
                         OperatorState& state) const {
  auto& s = state.Cast<State>();
  out.Reset();
  if (s.emitting) {
    Emit(out, s);
    return OpResult::kHaveMoreOutput;
  }
  uint32_t n = in.size();
  uint32_t from = s.resume;
  uint32_t to = n;
  if (spec_.group_column && n) {
    const ColumnView& groups = in.column(*spec_.group_column);
    const Selection& selection = in.selection();
    if (s.rows.size() == 0) {
      s.group = groups.At<uint32_t>(selection[from]);
    }
    to = from;
    while (to < n && groups.At<uint32_t>(selection[to]) == s.group) {
      ++to;
    }
  }
  s.part.CopyFrom(in);
  s.part.mutable_selection().KeepRange(from, to - from);
  base::Status status = s.rows.Append(s.part, s.context());
  if (!status.ok()) {
    s.Fail(base::ErrStatus("WINDOW: %s", status.c_message()));
    return OpResult::kError;
  }
  if (!Aggregate(s.part, s)) {
    return OpResult::kError;
  }
  if (to == n) {
    s.resume = 0;
    return OpResult::kNeedMoreInput;
  }
  s.resume = to;
  if (!StartEmit(s)) {
    return OpResult::kError;
  }
  Emit(out, s);
  return OpResult::kHaveMoreOutput;
}

OpResult Window::Finish(RowBatch& out, OperatorState& state) const {
  auto& s = state.Cast<State>();
  out.Reset();
  if (s.rows.size() == 0) {
    return OpResult::kNeedMoreInput;
  }
  if (!s.emitting && !StartEmit(s)) {
    return OpResult::kError;
  }
  return Emit(out, s) ? OpResult::kHaveMoreOutput : OpResult::kNeedMoreInput;
}

GroupStates Window::States(State& s,
                           uint32_t a,
                           uint32_t ties,
                           bool nulls) const {
  const AggregateCall& call = spec_.aggregates[a];
  GroupStates states{s.states.data() + offsets_[a], stride_};
  states.pool = call.pool;
  if (call.function->tracks_seen()) {
    states.seen = s.seen[a]->For(ties, nulls);
  }
  return states;
}

bool Window::Aggregate(const RowBatch& part, State& s) const {
  uint32_t count = part.size();
  if (spec_.aggregates.empty() || count == 0) {
    return true;
  }
  uint64_t first = s.row_ties.size();
  s.row_ties.push_back_multiple(0, count);
  const uint32_t* row_ties = s.row_ties.data() + first;
  uint32_t ties = 1;
  if (!spec_.order_columns.empty()) {
    if (std::optional<uint32_t> bad = s.ties.FindOrCreate(
            part, spec_.order_columns, s.row_ties.data() + first)) {
      s.Fail(base::ErrStatus(
          "OVER: ORDER BY key %u must be a column holding one type", *bad + 1));
      return false;
    }
    ties = s.ties.size();
  }
  s.states.push_back_multiple(0, uint64_t{ties} * stride_ - s.states.size());
  bool overflow = false;
  for (uint32_t a = 0; a < spec_.aggregates.size(); ++a) {
    const AggregateCall& call = spec_.aggregates[a];
    AggregateInput input;
    s.input.Load(part, call, nullptr, count, &input);
    call.function->Update(input, row_ties,
                          States(s, a, ties, input.columns[0].valid != nullptr),
                          &overflow);
  }
  if (overflow) {
    s.Fail(base::ErrStatus("OVER: integer overflow"));
    return false;
  }
  return true;
}

bool Window::StartEmit(State& s) const {
  s.emitting = true;
  if (!spec_.calls.empty()) {
    const ColumnChunk& nulls = s.context().NullBuffer().chunk();
    s.prepared.clear();
    for (const WindowCall& call : spec_.calls) {
      uint32_t fallback = call.default_column.value_or(call.column);
      for (uint32_t column : {call.column, fallback}) {
        for (const GatherSource& source : s.rows.Sources(column)) {
          s.sources.push_back(source);
        }
      }
      s.sources.push_back({nulls.storage.data(), &nulls.validity, 0});
      s.prepared.push_back(call.function->Prepare(call, s.rows));
    }
  }
  uint32_t ties = s.ties.size();
  if (ties == 0) {
    return true;
  }
  // Each tie's running state starts empty after those of the ties, and adds the
  // one before it first, so rows are still added in order.
  s.merges.clear();
  for (uint32_t tie = 0; tie < ties; ++tie) {
    if (tie > 0) {
      s.merges.push_back(GroupMerge{ties + tie, ties + tie - 1});
    }
    s.merges.push_back(GroupMerge{ties + tie, tie});
  }
  s.states.push_back_multiple(0, uint64_t{ties} * stride_);
  bool overflow = false;
  for (uint32_t a = 0; a < spec_.aggregates.size(); ++a) {
    spec_.aggregates[a].function->Combine(
        s.merges.data(), static_cast<uint32_t>(s.merges.size()),
        States(s, a, 2 * ties, /*nulls=*/false), &overflow);
  }
  if (overflow) {
    s.Fail(base::ErrStatus("OVER: integer overflow"));
    return false;
  }
  for (uint64_t row = 0; row < s.row_ties.size(); ++row) {
    s.row_ties[row] += ties;
  }
  return true;
}

void Window::EmitCalls(RowBatch& out, State& s, uint32_t first) const {
  if (spec_.calls.empty()) {
    return;
  }
  uint32_t size = out.size();
  uint32_t held =
      static_cast<uint32_t>(s.rows.Sources(spec_.calls[0].column).size());
  s.kept.resize(size);
  std::iota(s.kept.data(), s.kept.data() + size, uint16_t{0});
  const Selection& selection = out.selection();
  const uint16_t* kept =
      selection.prefix() ? s.kept.data() : selection.indices();
  s.places.resize(out.row_count());
  s.reads.resize(size);
  uint64_t partition = s.rows.size();
  const GatherSource* sources = s.sources.data();
  for (uint32_t c = 0; c < spec_.calls.size(); ++c) {
    const WindowCall& call = spec_.calls[c];
    call.function->Rows(call, s.prepared[c], first, size, s.reads.data());
    for (uint32_t i = 0; i < size; ++i) {
      uint64_t row = s.reads[i];
      uint32_t place = (2 * held) << kPlaceRowBits;
      if (row < partition) {
        place = s.rows.RowPlace(static_cast<uint32_t>(row));
      } else if (call.default_column) {
        place = s.rows.RowPlace(first + i) + (held << kPlaceRowBits);
      }
      s.places[kept[i]] = place;
    }
    const ColumnView& like = s.rows.shape()->column(call.column);
    ColumnBuffer values = s.context().TakeBuffer(ValueWidth(like));
    ColumnChunk& chunk = values.chunk();
    chunk.Gather(like, sources, s.places.data(), kept, size, out.row_count(),
                 /*nullable=*/true,
                 /*sequence=*/ValueWidth(like) == sizeof(uint32_t));
    out.AddColumn(chunk.View(like, /*nullable=*/true), std::move(values));
    sources += 2 * held + 1;
  }
}

void Window::EmitAggregates(RowBatch& out, State& s, uint32_t first) const {
  if (spec_.aggregates.empty()) {
    return;
  }
  auto ties = static_cast<uint32_t>(s.states.size() / std::max(stride_, 1u));
  for (uint32_t a = 0; a < spec_.aggregates.size(); ++a) {
    AddResults(s.context(), *spec_.aggregates[a].function,
               States(s, a, ties, /*nulls=*/false), s.row_ties.data() + first,
               &out, &s.values, &s.valid);
  }
}

bool Window::Emit(RowBatch& out, State& s) const {
  uint32_t first = s.emitted;
  s.rows.View(&out, first, kMaxBatchRows);
  EmitCalls(out, s, first);
  EmitAggregates(out, s, first);
  s.emitted += out.size();
  if (s.emitted < s.rows.size()) {
    return true;
  }
  s.rows.Clear();
  s.sources.clear();
  s.ties.Clear();
  s.row_ties.clear();
  s.states.clear();
  for (SeenBytes* seen : s.seen) {
    seen->Clear();
  }
  s.emitted = 0;
  s.emitting = false;
  return false;
}

}  // namespace perfetto::trace_processor::core::exec
