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

#include "src/trace_processor/core/exec/pipeline.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <utility>
#include <variant>
#include <vector>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/status_or.h"
#include "perfetto/ext/base/variant.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/util/flex_vector.h"

namespace perfetto::trace_processor::core::exec {
namespace {

constexpr size_t kTransformStep =
    base::variant_index<Pipeline::Step, const Transform*>();

}  // namespace

Pipeline::Pipeline(const Source& source, FlexVector<Step> steps)
    : source_(source), steps_(std::move(steps)) {
  has_own_batches_ = true;
  segments_.push_back({-1, nullptr, 0, 0});
  for (uint32_t i = 0; i < steps_.size(); ++i) {
    if (steps_[i].index() == kTransformStep) {
      segments_.back().end = i + 1;
      continue;
    }
    const Operator* op = base::unchecked_get<const Operator*>(steps_[i]);
    segments_.push_back({static_cast<int32_t>(i), op, i + 1, i + 1});
  }
  last_segment_ = static_cast<uint32_t>(segments_.size() - 1);
  if (segments_.size() > 1) {
    plan_flags_ |= State::kSegmented;
  }
}

OperatorState* Pipeline::MakeState(Context& context) const {
  auto state = context.NewState<State>();
  state->source = &source_;
  state->source_state = source_.MakeState(context);
  // Built at its size, the vector needs no code to grow.
  auto& starts =
      state->NewForState<std::vector<State::Start>>(segments_.size());
  state->starts = {starts.data(), starts.data() + starts.size()};
  state->output = &state->NewForState<RowBatch>();
  MakeStepStates(*state);
  base::Span<const State::Link> output_links =
      last_segment_ == 0 ? state->source_links
                         : state->starts[last_segment_].links.span();
  state->output_links = output_links.data();
  state->output_link_count = static_cast<uint32_t>(output_links.size());
  state->flags = plan_flags_;
  return state;
}

void Pipeline::MakeStepStates(State& s) const {
  auto& operators = s.NewForState<FlexVector<OperatorState*>>();
  operators.reserve(steps_.size());
  for (const Step& step : steps_) {
    const auto* transform = std::get_if<const Transform*>(&step);
    operators.push_back(
        transform ? (*transform)->MakeState(s.context())
                  : base::unchecked_get<const Operator*>(step)->MakeState(
                        s.context()));
  }
  s.operators = operators.span();
  auto& source_links = s.NewForState<FlexVector<State::Link>>();
  for (size_t seg = 0; seg < segments_.size(); ++seg) {
    const Segment& segment = segments_[seg];
    auto& links = seg == 0 ? source_links : s.starts[seg].links;
    for (uint32_t t = segment.first; t < segment.end; ++t) {
      links.push_back(
          {base::unchecked_get<const Transform*>(steps_[t]), operators[t]});
    }
  }
  s.source_links = source_links.span();
}

void Pipeline::Rewind(OperatorState& state) const {
  auto& s = state.Cast<State>();
  ++s.run;
  s.flags = plan_flags_;
  source_.Rewind(*s.source_state);
}

// A batch is one pull, from the source or the operator starting the last
// segment, and that segment's transforms. Limits, combining, cancellation and
// failure are NextSlow()'s.
// Out of line, so GetData calls it rather than holding a copy.
RowBatch* Pipeline::NextOwnBatch(OperatorState& state) const {
  return Next(state);
}

PERFETTO_NO_INLINE RowBatch* Pipeline::Next(OperatorState& state) const {
  auto& s = state.Cast<State>();
  uint8_t flags = s.flags;
  if (PERFETTO_UNLIKELY(flags & State::kNextSlow)) {
    return NextSlow(s);
  }
  RowBatch* batch;
  if (!(flags & State::kSegmented)) {
    // Holding nothing, the run ends with its source: nothing to stop.
    if (PERFETTO_UNLIKELY(flags & State::kSourceDone)) {
      return nullptr;
    }
    batch = s.source->Next(*s.output, *s.source_state);
    if (PERFETTO_UNLIKELY(!batch)) {
      SourceDone(s);
      return nullptr;
    }
  } else {
    batch = StartNext(last_segment_, s);
    if (PERFETTO_UNLIKELY(!batch)) {
      Stop(s);
      return nullptr;
    }
  }
  const State::Link* end = s.output_links + s.output_link_count;
  for (const State::Link* link = s.output_links; link != end; ++link) {
    if (PERFETTO_UNLIKELY(!link->op->Process(*batch, *link->state))) {
      StepFailed(s);
      return nullptr;
    }
    // A batch with no rows left has nothing for later transforms to do.
    if (PERFETTO_UNLIKELY(!batch->size())) {
      // Nor is there a next batch to pull, if the source said this was its
      // last.
      if (batch->last() && !(flags & State::kSegmented)) {
        SourceDone(s);
        return nullptr;
      }
      return NextSlow(s);
    }
  }
  return batch;
}

PERFETTO_NO_INLINE RowBatch* Pipeline::NextSlow(State& s) const {
  auto last = static_cast<uint32_t>(segments_.size() - 1);
  RowBatch* batch = SegmentNext(last, *s.output, s);
  if (!batch) {
    Stop(s);
  } else {
    // The slow path may be holding rows, which only a pull finding the end
    // stops.
    batch->SetLast(false);
  }
  return batch;
}

PERFETTO_ALWAYS_INLINE RowBatch* Pipeline::SegmentNext(uint32_t segment,
                                                       RowBatch& scratch,
                                                       State& s) const {
  base::Span<const State::Link> links =
      segment == 0 ? s.source_links : s.starts[segment].links.span();
  for (;;) {
    RowBatch* batch;
    if (PERFETTO_LIKELY(segment == 0 && !(s.flags & State::kAttention))) {
      batch = source_.Next(scratch, *s.source_state);
      if (PERFETTO_UNLIKELY(!batch)) {
        SourceDone(s);
        return nullptr;
      }
    } else {
      batch = PullSlow(segment, scratch, s);
      if (!batch) {
        return nullptr;
      }
    }
    for (const State::Link& link : links) {
      if (PERFETTO_UNLIKELY(!link.op->Process(*batch, *link.state))) {
        StepFailed(s);
        return nullptr;
      }
      // A batch with no rows left has nothing for later transforms to do.
      if (PERFETTO_UNLIKELY(!batch->size())) {
        break;
      }
    }
    if (PERFETTO_LIKELY(batch->size())) {
      return batch;
    }
  }
}

PERFETTO_NO_INLINE RowBatch* Pipeline::PullSlow(uint32_t segment,
                                                RowBatch& scratch,
                                                State& s) const {
  if (!CanContinue(s)) {
    return nullptr;
  }
  if (segment != 0) {
    return StartNext(segment, s);
  }
  if (s.flags & State::kSourceDone) {
    return nullptr;
  }
  RowBatch* batch = source_.Next(scratch, *s.source_state);
  if (!batch) {
    SourceDone(s);
  }
  return batch;
}

RowBatch* Pipeline::StartNext(uint32_t segment, State& s) const {
  auto& start = s.starts[segment];
  if (start.run != s.run) {
    start.current = nullptr;
    start.continuation = false;
    start.input_done = false;
    start.finished = false;
    start.run = s.run;
  }
  auto index = static_cast<uint32_t>(segments_[segment].start);
  const Operator& op = *segments_[segment].start_op;
  OperatorState& op_state = *s.operators[index];
  for (;;) {
    if (!CanContinue(s) || start.finished) {
      return nullptr;
    }
    bool has_input = start.continuation;
    if (!has_input && !start.input_done) {
      start.current = SegmentNext(segment - 1, start.input, s);
      if (start.current) {
        has_input = true;
      } else if (s.flags & (State::kStopped | State::kFailed)) {
        return nullptr;
      } else {
        start.input_done = true;
      }
    }
    start.out.Reset();
    OpResult result = has_input
                          ? op.Execute(*start.current, start.out, op_state)
                          : op.Finish(start.out, op_state);
    if (result == OpResult::kError) {
      StepFailed(s);
      return nullptr;
    }
    start.continuation = has_input && result == OpResult::kHaveMoreOutput;
    if (result == OpResult::kFinished ||
        (!has_input && result != OpResult::kHaveMoreOutput)) {
      start.finished = true;
    }
    if (start.out.size()) {
      return &start.out;
    }
    if (start.finished) {
      return nullptr;
    }
  }
}

bool Pipeline::GetData(RowBatch& out, OperatorState& state) const {
  // Releases the caller's last batch first, so its storage can be reused.
  out.Reset();
  RowBatch* batch = Next(state);
  if (!batch) {
    out.Reset();
    return false;
  }
  if (batch != &out) {
    out.CopyFrom(*batch);
  }
  return true;
}

PERFETTO_ALWAYS_INLINE bool Pipeline::CanContinue(State& state) const {
  return PERFETTO_LIKELY(!(state.flags & (State::kStopped | State::kFailed)));
}

PERFETTO_NO_INLINE void Pipeline::Stop(State& state) const {
  for (auto& start : state.starts) {
    start.current = nullptr;
  }
  state.flags |= State::kStopped;
}

PERFETTO_NO_INLINE void Pipeline::SourceDone(State& s) const {
  s.flags |= State::kSourceDone;
  if (s.context().failed()) {
    s.flags |= State::kFailed;
  }
}

PERFETTO_NO_INLINE void Pipeline::StepFailed(State& s) {
  s.flags |= State::kFailed;
  if (!s.context().failed()) {
    s.context().Fail(base::ErrStatus("a step failed without saying why"));
  }
}

bool Pipeline::HasInPlace() const {
  const Segment& last = segments_[last_segment_];
  if (last.first != last.end) {
    return false;
  }
  return last.start_op != nullptr || source_.HasInPlace();
}

const RowsInPlace* Pipeline::InPlace(const OperatorState& state) const {
  const Segment& last = segments_[last_segment_];
  if (last.first != last.end) {
    return nullptr;
  }
  const auto& s = state.Cast<State>();
  if (!last.start_op) {
    return source_.InPlace(*s.source_state);
  }
  return last.start_op->InPlace(
      *s.operators[static_cast<uint32_t>(last.start)]);
}

// Defined out of line so that Sink's vtable is emitted in one object file.
base::Status Sink::FinalizeSink(OperatorState&) const {
  return base::OkStatus();
}

Pipelines::Pipelines() = default;
Pipelines::~Pipelines() = default;

uint32_t Pipelines::Add(const Pipeline* pipeline, const Sink* sink) {
  auto id = static_cast<uint32_t>(entries_.size());
  entries_.push_back({pipeline, sink});
  return id;
}

PipelineUse::PipelineUse(OperatorState& owner, uint32_t id)
    : context_(&owner.context()), id_(id) {
  context_->AddUse(id);
}

base::StatusOr<OperatorState*> PipelineUse::Built() {
  return context_->BuildSink(id_);
}

RowBatch* PipelineUse::Next() {
  return context_->NextBatch(id_);
}

OperatorState* PipelineUse::IfBuilt() const {
  return context_->IfBuilt(id_);
}

void PipelineUse::End() {
  context_->EndPipelineRun(id_);
}

struct Served::State : OperatorState {
  State(Context& c, uint32_t id) : OperatorState(c), use(*this, id) {}

  PipelineUse use;
  // Reset by Rewind().
  bool done = false;
};

Served::Served(uint32_t id, const Breaker& breaker)
    : id_(id), breaker_(breaker) {}

OperatorState* Served::MakeState(Context& context) const {
  return context.NewState<State>(id_);
}

bool Served::GetData(RowBatch& out, OperatorState& state) const {
  State& s = state.Cast<State>();
  out.Reset();
  if (s.done) {
    return false;
  }
  // Built the first time, and then only looked up.
  base::StatusOr<OperatorState*> sink = s.use.Built();
  if (!sink.ok()) {
    s.Fail(sink.status());
    s.done = true;
    return false;
  }
  if (breaker_.Serve(out, (*sink)->Cast<Breaker::State>())) {
    return true;
  }
  // Served whole: what the breaker holds goes now, not when the run ends.
  s.done = true;
  s.use.End();
  return false;
}

void Served::Rewind(OperatorState& state) const {
  state.Cast<State>().done = false;
}

const RowsInPlace* Served::InPlace(const OperatorState& state) const {
  const State& s = state.Cast<const State>();
  OperatorState* built = s.use.IfBuilt();
  return built ? breaker_.InPlace(*built) : nullptr;
}

OperatorState* Breaker::MakeSinkState(Context& context) const {
  return CreateState(context);
}

base::Status Breaker::ConsumeBatch(const RowBatch& in,
                                   OperatorState& state) const {
  auto& s = state.Cast<State>();
  if (!s.context().failed() && Consume(in, s)) {
    return base::OkStatus();
  }
  return s.context().error();
}

base::Status Breaker::FinalizeSink(OperatorState& state) const {
  auto& s = state.Cast<State>();
  if (Finalize(s)) {
    return base::OkStatus();
  }
  return s.context().error();
}

RowCursor::RowCursor(const Source& source)
    : source_(source),
      state_(source.MakeState(context_)),
      may_be_in_place_(source.HasInPlace()) {}

RowCursor::RowCursor(const Source& source, const Pipelines& pipelines)
    : RowCursor(source, pipelines, nullptr) {}

RowCursor::RowCursor(const Source& source,
                     const Pipelines& pipelines,
                     MemoryBudget* memory_budget)
    : source_(source), may_be_in_place_(source.HasInPlace()) {
  context_.SetMemoryBudget(memory_budget);
  context_.SetPipelines(&pipelines);
  state_ = source.MakeState(context_);
}

RowCursor::~RowCursor() = default;

bool RowCursor::Pull() {
  placed_ += size_;
  for (;;) {
    batch_ = source_.Next(scratch_, *state_);
    if (!batch_) {
      break;
    }
    exhausted_ = batch_->last();
    if (batch_->size()) {
      index_ = 0;
      size_ = batch_->size();
      if (PERFETTO_UNLIKELY(may_be_in_place_)) {
        in_place_ = source_.InPlace(*state_);
      }
      // Locate() moves these only for rows read in place.
      current_ = batch_;
      columns_ = batch_->columns();
      Locate();
      return true;
    }
    if (exhausted_) {
      break;
    }
  }
  index_ = 0;
  size_ = 0;
  current_ = nullptr;
  context_.EndRun();
  return false;
}

CombineBatches::CombineBatches() = default;

OperatorState* CombineBatches::MakeState(Context& context) const {
  return context.NewState<State>();
}

OpResult CombineBatches::Execute(const RowBatch& in,
                                 RowBatch& out,
                                 OperatorState& state) const {
  State& s = state.Cast<State>();
  bool large = in.size() > kSmallBatchRows;
  if (large || s.buffered.size() + in.size() > kTargetBatchRows) {
    // Output the buffered rows first to keep the row order.
    if (s.buffered.size()) {
      s.buffered.Take(out);
      return OpResult::kHaveMoreOutput;
    }
    if (large) {
      out.CopyFrom(in);
      return OpResult::kNeedMoreInput;
    }
  }
  s.buffered.Append(in, s.context());
  if (s.buffered.size() >= kTargetBatchRows) {
    s.buffered.Take(out);
  } else {
    out.Reset();
  }
  return OpResult::kNeedMoreInput;
}

OpResult CombineBatches::Finish(RowBatch& out, OperatorState& state) const {
  State& s = state.Cast<State>();
  if (s.buffered.size()) {
    s.buffered.Take(out);
  } else {
    out.Reset();
  }
  return OpResult::kNeedMoreInput;
}

EmptySource::EmptySource() = default;

OperatorState* EmptySource::MakeState(Context& context) const {
  return context.NewState<OperatorState>();
}

bool EmptySource::GetData(RowBatch& out, OperatorState&) const {
  out.Reset();
  return false;
}

void EmptySource::Rewind(OperatorState&) const {}

}  // namespace perfetto::trace_processor::core::exec
