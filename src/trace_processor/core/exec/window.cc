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

#include <cstdint>
#include <numeric>
#include <utility>

#include "perfetto/base/status.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/buffer_pool.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/context.h"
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
  // The partition held, the input row to hold from next and the rows output.
  uint32_t& group = NewValue<uint32_t>();
  uint32_t& resume = NewValue<uint32_t>();
  uint32_t& emitted = NewValue<uint32_t>();
};

void Window::DescribeColumns(StepColumns* out) const {
  out->keeps = StepColumns::Keeps::kAll;
  out->added = static_cast<uint32_t>(spec_.calls.size());
  for (const WindowCall& call : spec_.calls) {
    out->held_reads.push_back(call.column);
    if (call.default_column) {
      out->held_reads.push_back(*call.default_column);
    }
  }
  out->reads = FlexVector<uint32_t>::CopyOf(out->held_reads);
  if (spec_.group_column) {
    out->reads.push_back(*spec_.group_column);
  }
}

OperatorState* Window::MakeState(Context& context) const {
  auto* state = context.NewState<State>();
  state->rows.SetUnread(&unread_);
  return state;
}

OpResult Window::Execute(const RowBatch& in,
                         RowBatch& out,
                         OperatorState& state) const {
  auto& s = state.Cast<State>();
  out.Reset();
  if (!s.sources.empty()) {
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
  if (to == n) {
    s.resume = 0;
    return OpResult::kNeedMoreInput;
  }
  s.resume = to;
  Emit(out, s);
  return OpResult::kHaveMoreOutput;
}

OpResult Window::Finish(RowBatch& out, OperatorState& state) const {
  auto& s = state.Cast<State>();
  out.Reset();
  return s.rows.size() && Emit(out, s) ? OpResult::kHaveMoreOutput
                                       : OpResult::kNeedMoreInput;
}

bool Window::Emit(RowBatch& out, State& s) const {
  auto held =
      static_cast<uint32_t>(s.rows.Sources(spec_.calls[0].column).size());
  if (s.sources.empty()) {
    const ColumnChunk& nulls = s.context().NullBuffer().chunk();
    for (const WindowCall& call : spec_.calls) {
      uint32_t fallback = call.default_column.value_or(call.column);
      for (uint32_t column : {call.column, fallback}) {
        for (const GatherSource& source : s.rows.Sources(column)) {
          s.sources.push_back(source);
        }
      }
      s.sources.push_back({nulls.storage.data(), &nulls.validity, 0});
    }
  }
  uint32_t first = s.emitted;
  if (first == 0) {
    s.prepared.clear();
    for (const WindowCall& call : spec_.calls) {
      s.prepared.push_back(
          GetWindowFunction(call.function).Prepare(call, s.rows));
    }
  }
  s.rows.View(&out, first, kMaxBatchRows);
  uint32_t size = out.size();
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
    GetWindowFunction(call.function)
        .Rows(call, s.prepared[c], first, size, s.reads.data());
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
  s.emitted += size;
  if (s.emitted < s.rows.size()) {
    return true;
  }
  s.rows.Clear();
  s.sources.clear();
  s.emitted = 0;
  return false;
}

}  // namespace perfetto::trace_processor::core::exec
