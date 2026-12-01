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

#include "src/trace_processor/core/exec/sink.h"

#include <cstdint>
#include <memory>
#include <utility>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/status_or.h"
#include "src/trace_processor/core/exec/breaker.h"
#include "src/trace_processor/core/exec/context.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"

namespace perfetto::trace_processor::core::exec {

Sink::~Sink() = default;

Pipelines::Pipelines() = default;
Pipelines::~Pipelines() = default;

uint32_t Pipelines::Add(std::unique_ptr<Source> input,
                        std::unique_ptr<Pipeline> pipeline,
                        std::unique_ptr<Sink> sink) {
  auto id = static_cast<uint32_t>(entries_.size());
  entries_.push_back({std::move(input), std::move(pipeline), std::move(sink)});
  return id;
}

PipelineUse::PipelineUse(OperatorState& owner, uint32_t id)
    : context_(&owner.context()), id_(id) {
  owner.memory().uses.push_back(id);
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

Served::~Served() = default;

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
    s.context().Fail(sink.status());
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

}  // namespace perfetto::trace_processor::core::exec
