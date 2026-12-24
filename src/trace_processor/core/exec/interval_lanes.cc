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

#include "src/trace_processor/core/exec/interval_lanes.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_macros.h"
#include "perfetto/ext/base/string_utils.h"
#include "src/trace_processor/containers/interval_tree.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/hash_aggregate.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/pipeline.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/core/util/interval_gaps.h"
#include "src/trace_processor/core/util/run_arenas.h"

namespace perfetto::trace_processor::core::exec {

namespace {

// "<op>: <input>", with the input's number if it has one.
base::StackString<128> Prefix(const IntervalInputName& name) {
  auto op = static_cast<int>(name.op.size());
  auto input = static_cast<int>(name.input.size());
  if (name.number) {
    return base::StackString<128>("%.*s: %.*s %u", op, name.op.data(), input,
                                  name.input.data(), name.number);
  }
  return base::StackString<128>("%.*s: %.*s", op, name.op.data(), input,
                                name.input.data());
}

}  // namespace

base::Status LaneBatch::ErrorOf(Result result, const IntervalInputName& name) {
  if (result == Result::kOverflow) {
    return OverflowError(name.op);
  }
  PERFETTO_DCHECK(result == Result::kNegative);
  return base::ErrStatus("%s has a row whose ts or dur is below zero",
                         Prefix(name).c_str());
}

base::Status LaneReader::Start(const RowBatch& in, GroupTable* shared) {
  PERFETTO_DCHECK(IsFlat<Int64>(in.column(spec_->ts_column)));
  PERFETTO_DCHECK(IsFlat<Int64>(in.column(spec_->dur_column)));
  batch_ = &in;
  shared_ = shared && !spec_->key_columns.empty();
  if (!shared_) {
    return base::OkStatus();
  }
  // A lane's rows arrive together, so only the first row of each lane is
  // looked up in the shared table.
  first_rows_.clear();
  uint32_t last = last_group_;
  uint32_t n = in.size();
  // Without lanes set, a LaneBatch reads the group numbers.
  LaneBatch groups(in, *spec_, /*lanes=*/nullptr);
  for (uint32_t row = 0; row < n; ++row) {
    uint32_t group = groups.lane(row);
    if (group != last) {
      first_rows_.push_back(row);
      last = group;
    }
  }
  if (!first_rows_.empty()) {
    firsts_.CopyFrom(in.selection());
    const uint32_t* firsts = first_rows_.data();
    firsts_.Keep({firsts, firsts + first_rows_.size()});
    first_lanes_.resize(first_rows_.size());
    if (std::optional<uint32_t> bad = shared->FindOrCreate(
            in, firsts_, spec_->key_columns, first_lanes_.data())) {
      return base::ErrStatus(
          "%s's PER column %u must hold one type, the same in every input",
          Prefix(name_).c_str(), *bad + 1);
    }
  }
  lanes_.resize(n);
  uint32_t lane = last_lane_;
  size_t next = 0;
  for (uint32_t row = 0; row < n; ++row) {
    if (next < first_rows_.size() && first_rows_[next] == row) {
      lane = first_lanes_[next++];
    }
    lanes_[row] = lane;
  }
  last_lane_ = lane;
  last_group_ = last;
  return base::OkStatus();
}

base::Status CollectedLanes::Collect(PipelineUse& input,
                                     Context& context,
                                     GroupTable* shared,
                                     uint32_t limit) {
  while (RowBatch* batch = input.Next()) {
    RETURN_IF_ERROR(reader_.Start(*batch, shared));
    LaneBatch lanes = reader_.batch();
    uint32_t first_row = rows_.size();
    uint32_t n = batch->size();
    for (uint32_t row = 0; row < n; ++row) {
      int64_t start;
      int64_t end;
      LaneBatch::Result result = lanes.Read(row, &start, &end);
      if (result != LaneBatch::Result::kOk) {
        if (result == LaneBatch::Result::kSkip) {
          continue;
        }
        return LaneBatch::ErrorOf(result, reader_.name());
      }
      uint32_t number = lanes.lane(row);
      if (number >= limit) {
        continue;
      }
      Add(number, Interval{static_cast<Ts>(start), static_cast<Ts>(end),
                           first_row + row});
    }
    retained_.Project(*batch, input_->retained_columns);
    RETURN_IF_ERROR(rows_.Append(retained_, context));
  }
  RETURN_IF_ERROR(context.error());
  by_number_.clear();
  by_number_.reserve(ranges_.size());
  for (uint32_t i = 0; i < ranges_.size(); ++i) {
    by_number_.push_back({ranges_[i].number, i});
  }
  auto less = [](const NumberedRange& a, const NumberedRange& b) {
    return a.number != b.number ? a.number < b.number : a.index < b.index;
  };
  if (!std::is_sorted(by_number_.begin(), by_number_.end(), less)) {
    std::sort(by_number_.begin(), by_number_.end(), less);
  }
  // Find() returns one range per number, so each lane must arrive whole.
  PERFETTO_DCHECK(std::adjacent_find(by_number_.begin(), by_number_.end(),
                                     [](const auto& a, const auto& b) {
                                       return a.number == b.number;
                                     }) == by_number_.end());
  return base::OkStatus();
}

PERFETTO_ALWAYS_INLINE void CollectedLanes::Add(uint32_t number,
                                                const Interval& interval) {
  if (ranges_.empty() || ranges_.back().number != number) {
    auto at = static_cast<uint32_t>(intervals_.size());
    ranges_.push_back({number, at, at, true});
  }
  Range& range = ranges_.back();
  // Intervals arrive sorted by start, so comparing with the previous one is
  // enough to detect overlap.
  if (range.end > range.begin && IsOverlapping(intervals_.back(), interval)) {
    range.nonoverlapping = false;
  }
  intervals_.push_back(interval);
  range.end++;
}

void CollectedLanes::EndRun(uint64_t kept) {
  reader_.Reset();
  Empty(&intervals_, kept);
  Empty(&ranges_, kept);
  Empty(&by_number_, kept);
  Empty(&rows_, kept);
}

void CollectedLanes::Clear() {
  EndRun(std::numeric_limits<uint64_t>::max());
}

base::Status LaneKeys::Hold(const RowBatch& in, Context& context) {
  rows_.Clear();
  // The open lane's keys may be in buffers the previous batch has since
  // given back for reuse, so they were kept by Carry().
  if (carried_.size()) {
    RETURN_IF_ERROR(rows_.Append(carried_, context));
  }
  first_ = rows_.size();
  retained_.Project(in, key_columns_);
  return rows_.Append(retained_, context);
}

void LaneKeys::Carry(uint32_t handle) {
  rows_.View(&carried_, handle, 1);
}

void LaneKeys::Gather(RowBatch* out,
                      base::Span<const uint32_t> handles,
                      Context& c) {
  rows_.Gather(out, handles, c);
}

void LaneKeys::EndRun(uint64_t kept) {
  Clear();
  Empty(&rows_, kept);
}

void LaneKeys::Clear() {
  rows_.Clear();
  retained_.Reset();
  carried_.Reset();
  first_ = 0;
}

void BoundsColumns::Take(Context& context) {
  ts_buffer_ = context.TakeBuffer(sizeof(int64_t));
  dur_buffer_ = context.TakeBuffer(sizeof(int64_t));
  ts = ts_buffer_.chunk().Values<int64_t>();
  dur = dur_buffer_.chunk().Values<int64_t>();
}

void BoundsColumns::AddTo(RowBatch* out) {
  out->AddColumn(ColumnView::Reference(StorageType{Int64{}}, ts),
                 std::move(ts_buffer_));
  out->AddColumn(ColumnView::Reference(StorageType{Int64{}}, dur),
                 std::move(dur_buffer_));
  ts = nullptr;
  dur = nullptr;
}

void BoundsColumns::AddTsTo(RowBatch* out) const {
  out->AddColumn(ColumnView::Reference(StorageType{Int64{}}, ts), ts_buffer_);
}

void BoundsColumns::AddDurTo(RowBatch* out) const {
  out->AddColumn(ColumnView::Reference(StorageType{Int64{}}, dur), dur_buffer_);
}

void BoundsColumns::EndRun(uint64_t) {
  Clear();
}

void BoundsColumns::Clear() {
  ts_buffer_ = ColumnBuffer();
  dur_buffer_ = ColumnBuffer();
  ts = nullptr;
  dur = nullptr;
}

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
  Selection::Local rows = in.selection().local();

  // Laid out as the batch's columns are, so it shares their selection.
  ColumnBuffer buffer = s.context().TakeBuffer(sizeof(int64_t));
  ColumnChunk& chunk = buffer.chunk();
  int64_t* dur = chunk.Values<int64_t>();
  bool nulls = false;
  for (uint32_t row = 0; row < n; ++row) {
    uint32_t at = rows[row];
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

namespace {

constexpr int64_t kNoKey = -1;

struct KeyState : OperatorState {
  explicit KeyState(Context& context) : OperatorState(context) {}

  // The span of the last interval read, and where it ends so far.
  int64_t& key = NewValue<int64_t>(kNoKey);
  int64_t& end = NewValue<int64_t>();
  uint32_t& lane = NewValue<uint32_t>();
};

}  // namespace

IntervalKeyOverlapping::IntervalKeyOverlapping(IntervalLaneSpec lanes)
    : lanes_(std::move(lanes)) {}

OperatorState* IntervalKeyOverlapping::MakeState(Context& context) const {
  return context.NewState<KeyState>();
}

bool IntervalKeyOverlapping::Process(RowBatch& batch,
                                     OperatorState& state) const {
  auto& s = state.Cast<KeyState>();
  const Selection& selection = batch.selection();
  uint32_t count = batch.size();
  ColumnBuffer buffer = s.context().TakeBuffer(sizeof(int64_t));
  ColumnChunk& chunk = buffer.chunk();
  int64_t* keys = chunk.Values<int64_t>();

  LaneBatch lanes(batch, lanes_, /*lanes=*/nullptr);
  int64_t key = s.key;
  int64_t span_end = s.end;
  uint32_t span_lane = s.lane;
  bool skipped = false;
  for (uint32_t row = 0; row < count; ++row) {
    int64_t start;
    int64_t end;
    LaneBatch::Result result = lanes.Read(row, &start, &end);
    if (result == LaneBatch::Result::kSkip) {
      keys[selection[row]] = kNoKey;
      skipped = true;
      continue;
    }
    if (result != LaneBatch::Result::kOk) {
      s.Fail(LaneBatch::ErrorOf(result,
                                {"INTERVAL KEY OVERLAPPING", "the input"}));
      return false;
    }
    uint32_t lane = lanes.lane(row);
    if (key == kNoKey || lane != span_lane || start > span_end) {
      ++key;
      span_lane = lane;
      span_end = end;
    } else {
      span_end = std::max(span_end, end);
    }
    keys[selection[row]] = key;
  }
  s.key = key;
  s.end = span_end;
  s.lane = span_lane;

  if (skipped) {
    chunk.SizeValidity();
    for (uint32_t row = 0; row < count; ++row) {
      uint32_t batch_row = selection[row];
      chunk.validity.change(batch_row, keys[batch_row] != kNoKey);
    }
  }
  batch.AddColumn(ColumnView::Reference(StorageType{Int64{}}, keys,
                                        skipped ? &chunk.validity : nullptr),
                  std::move(buffer));
  return true;
}

namespace {

constexpr char kName[] = "INTERVAL FILL GAPS";

}  // namespace

struct IntervalFillGaps::State : OperatorState {
  State(Context& c, const IntervalFillGapsSpec& spec)
      : OperatorState(c),
        background_input(*this, spec.background.pipeline),
        background(NewForRun<CollectedLanes>(
            spec.background,
            IntervalInputName{kName, "the background"})),
        input(NewForRun<LaneReader>(spec.input,
                                    IntervalInputName{kName, "the input"})),
        keys(NewForRun<LaneKeys>(spec.input.key_columns)) {}

  // The background, streamed in through the run's Context.
  PipelineUse background_input;

  // Numbers lanes by key on both sides, if both have PER columns.
  GroupTable& lanes = NewForRun<GroupTable>();

  // The background, read in full before any input.
  bool& background_read = NewValue<bool>(false);
  CollectedLanes& background;
  // Whether each background lane had any input.
  BitVector& visited = NewForRun<BitVector>();

  // The input, a lane at a time.
  bool& finished = NewValue<bool>(false);
  LaneReader& input;
  // If broadcasting, the PER values of the input batch's lanes, and the
  // handle of the current lane's.
  LaneKeys& keys;
  uint32_t& lane_key = NewValue<uint32_t>();
  // The current input lane.
  uint32_t& lane = NewValue<uint32_t>();
  IntervalGaps& gaps = NewForRun<IntervalGaps>();

  // The fillers served.
  // The shape of each output's input column, from the first input batch:
  // empty until then.
  FlexVector<ColumnShape>& shapes = NewForRun<FlexVector<ColumnShape>>();
  // How many gaps have been output, and whether the current input batch has
  // been output but its gaps have not.
  size_t& served = NewValue<size_t>();
  bool& serving = NewValue<bool>(false);
  RowBatch& gathered = NewForRun<RowBatch>();
  RowBatch& gathered_keys = NewForRun<RowBatch>();

  // Scratch for one call: the rows of a filler being gathered.
  FlexVector<uint32_t>& rows = NewScratch<FlexVector<uint32_t>>();
};

IntervalFillGaps::IntervalFillGaps(IntervalFillGapsSpec spec)
    : spec_(std::move(spec)) {
  const auto& keys = spec_.input.key_columns;
  const auto& background_keys = spec_.background.lanes.key_columns;
  PERFETTO_CHECK(background_keys.empty() ||
                 background_keys.size() == keys.size());
  broadcast_ = !keys.empty() && background_keys.empty();
  shared_ = !keys.empty() && !broadcast_;
  for (const IntervalFillGapsSpec::Output& output : spec_.outputs) {
    input_columns_.push_back(output.input);
    // ts and dur always come from the filler, not the background.
    auto key = std::find(keys.begin(), keys.end(), output.input);
    if (output.input == spec_.input.ts_column) {
      filler_columns_.push_back({FillTs{}, 0});
    } else if (output.input == spec_.input.dur_column) {
      filler_columns_.push_back({FillDur{}, 0});
    } else if (output.background != IntervalFillGapsSpec::Output::kNone) {
      filler_columns_.push_back({FillBackground{}, output.background});
    } else if (broadcast_ && key != keys.end()) {
      filler_columns_.push_back(
          {FillLaneKey{}, static_cast<uint32_t>(key - keys.begin())});
    } else {
      filler_columns_.push_back({FillNull{}, 0});
    }
  }
}

OperatorState* IntervalFillGaps::MakeState(Context& context) const {
  return context.NewState<State>(spec_);
}

bool IntervalFillGaps::EnsureBackgroundRead(State& s) const {
  if (!s.background_read) {
    s.Fail(ReadBackground(s));
    s.background_read = true;
  }
  return !s.failed();
}

base::Status IntervalFillGaps::ReadBackground(State& s) const {
  RETURN_IF_ERROR(s.background.Collect(s.background_input, s.context(),
                                       shared_ ? &s.lanes : nullptr,
                                       std::numeric_limits<uint32_t>::max()));
  for (uint32_t i = 0; i < s.background.size(); ++i) {
    // Intervals are sorted by start, so only the previous one with width can
    // overlap. Zero-width intervals cover nothing.
    std::optional<Ts> end;
    for (const Interval& interval : s.background.lane(i).intervals) {
      if (interval.start == interval.end) {
        continue;
      }
      if (end && interval.start < *end) {
        return base::ErrStatus("%s: background rows overlap within a lane",
                               kName);
      }
      end = interval.end;
    }
  }
  s.visited.clear();
  s.visited.resize(s.background.size(), false);
  return base::OkStatus();
}

void IntervalFillGaps::StartLane(uint32_t lane, uint32_t row, State& s) const {
  s.lane = lane;
  uint32_t tag = lane;
  if (broadcast_) {
    s.lane_key = s.keys.Of(row);
    tag = s.lane_key;
  }
  const uint32_t background_lane = broadcast_ ? 0 : lane;
  base::Span<const Interval> background;
  if (std::optional<uint32_t> i = s.background.Find(background_lane)) {
    s.visited.set(*i);
    background = s.background.lane(*i).intervals;
  }
  s.gaps.StartLane(tag, background);
}

base::Status IntervalFillGaps::Cover(const RowBatch& in, State& s) const {
  RETURN_IF_ERROR(s.input.Start(in, shared_ ? &s.lanes : nullptr));
  LaneBatch lanes = s.input.batch();
  if (broadcast_) {
    RETURN_IF_ERROR(s.keys.Hold(in, s.context()));
    // The open lane's keys are now carried.
    s.lane_key = LaneKeys::kCarried;
    s.gaps.set_lane(s.lane_key);
  }
  uint32_t n = in.size();
  for (uint32_t row = 0; row < n; ++row) {
    uint32_t lane = lanes.lane(row);
    if (!s.gaps.in_lane() || lane != s.lane) {
      StartLane(lane, row, s);
    }
    int64_t start;
    int64_t end;
    LaneBatch::Result result = lanes.Read(row, &start, &end);
    if (result != LaneBatch::Result::kOk) {
      if (result == LaneBatch::Result::kSkip) {
        continue;
      }
      return LaneBatch::ErrorOf(result, {kName, "the input"});
    }
    s.gaps.Cover(static_cast<Ts>(start), static_cast<Ts>(end));
  }
  if (broadcast_ && s.gaps.in_lane()) {
    s.keys.Carry(s.lane_key);
  }
  return base::OkStatus();
}

OpResult IntervalFillGaps::Execute(const RowBatch& in,
                                   RowBatch& out,
                                   OperatorState& state) const {
  auto& s = state.Cast<State>();
  out.Reset();
  if (s.serving) {
    return ServeFillers(out, s);
  }
  // Background lanes must be known before reading input.
  if (!EnsureBackgroundRead(s)) {
    return OpResult::kError;
  }
  s.Fail(Cover(in, s));
  if (s.failed()) {
    return OpResult::kError;
  }
  if (s.shapes.empty()) {
    for (const IntervalFillGapsSpec::Output& output : spec_.outputs) {
      s.shapes.push_back(ColumnShape::Of(in.column(output.input)));
    }
  }
  out.Project(in, input_columns_);
  s.serving = !s.gaps.gaps().empty();
  return s.serving ? OpResult::kHaveMoreOutput : OpResult::kNeedMoreInput;
}

OpResult IntervalFillGaps::Finish(RowBatch& out, OperatorState& state) const {
  auto& s = state.Cast<State>();
  out.Reset();
  if (!EnsureBackgroundRead(s)) {
    return OpResult::kError;
  }
  if (!s.finished) {
    s.gaps.EndLane();
    // Background lanes with no input are filled completely.
    for (uint32_t i = 0; i < s.visited.size() && !broadcast_; ++i) {
      if (!s.visited.is_set(i)) {
        s.gaps.StartLane(0, s.background.lane(i).intervals);
        s.gaps.EndLane();
      }
    }
    s.finished = true;
  }
  if (s.gaps.gaps().empty()) {
    return OpResult::kNeedMoreInput;
  }
  return ServeFillers(out, s);
}

OpResult IntervalFillGaps::ServeFillers(RowBatch& out, State& s) const {
  FlexVector<IntervalGaps::Gap>& gaps = s.gaps.gaps();
  auto count = static_cast<uint32_t>(
      std::min<size_t>(gaps.size() - s.served, kMaxBatchRows));
  const IntervalGaps::Gap* fillers = gaps.data() + s.served;

  BoundsColumns bounds;
  bounds.Take(s.context());
  s.rows.resize(count);
  // Strided reads from the gaps, which vector instructions do not speed up.
  PERFETTO_NO_VECTORIZE_LOOP
  for (uint32_t i = 0; i < count; ++i) {
    bounds.ts[i] = static_cast<int64_t>(fillers[i].start);
    bounds.dur[i] = static_cast<int64_t>(fillers[i].end - fillers[i].start);
    s.rows[i] = fillers[i].id;
  }
  const uint32_t* rows = s.rows.data();
  s.background.rows().Gather(&s.gathered, {rows, rows + count}, s.context());
  if (broadcast_) {
    PERFETTO_NO_VECTORIZE_LOOP
    for (uint32_t i = 0; i < count; ++i) {
      s.rows[i] = fillers[i].lane;
    }
    s.keys.Gather(&s.gathered_keys, {rows, rows + count}, s.context());
  }

  for (size_t i = 0; i < spec_.outputs.size(); ++i) {
    const FillerColumn& filler = filler_columns_[i];
    switch (filler.source.index()) {
      case FillerSource::GetTypeIndex<FillTs>():
        bounds.AddTsTo(&out);
        break;
      case FillerSource::GetTypeIndex<FillDur>():
        bounds.AddDurTo(&out);
        break;
      case FillerSource::GetTypeIndex<FillBackground>(): {
        const ColumnView& column = s.gathered.column(filler.index);
        // Lowering only converts typed columns, so untyped ones can still
        // differ between the input and the background.
        if (!s.shapes.empty() &&
            !SameLogicalType(ColumnShape::Of(column), s.shapes[i])) {
          s.Fail(base::ErrStatus(
              "%s: column '%s' holds a different type in the background than "
              "in the input",
              kName, spec_.outputs[i].name.c_str()));
          return OpResult::kError;
        }
        out.AddColumn(column, s.gathered.buffer(filler.index));
        break;
      }
      case FillerSource::GetTypeIndex<FillLaneKey>():
        out.AddColumn(s.gathered_keys.column(filler.index),
                      s.gathered_keys.buffer(filler.index));
        break;
      case FillerSource::GetTypeIndex<FillNull>():
        out.AddNullColumnLike(s.shapes.empty() ? nullptr : &s.shapes[i],
                              spec_.outputs[i].fallback, s.context());
        break;
      default:
        PERFETTO_FATAL("Unreachable");
    }
  }
  out.SetRowCount(count);
  s.served += count;
  if (s.served < gaps.size()) {
    return OpResult::kHaveMoreOutput;
  }
  gaps.clear();
  s.served = 0;
  s.serving = false;
  return OpResult::kNeedMoreInput;
}

}  // namespace perfetto::trace_processor::core::exec
