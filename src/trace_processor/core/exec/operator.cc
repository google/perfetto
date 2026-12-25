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

#include "src/trace_processor/core/exec/operator.h"

#include <cstdint>
#include <string_view>
#include <utility>

#include "perfetto/base/status.h"
#include "src/trace_processor/core/exec/row_batch.h"

namespace perfetto::trace_processor::core::exec {

OperatorState::OperatorState(Context& context) : context_(&context) {}

OperatorState* Transform::MakeState(Context& context) const {
  return context.NewState<OperatorState>();
}

OperatorState* Operator::MakeState(Context& context) const {
  return context.NewState<OperatorState>();
}

void OperatorState::Fail(base::Status status) {
  if (!status.ok()) {
    context_->Fail(std::move(status));
  }
}

bool OperatorState::failed() const {
  return context_->failed();
}

void Restart(const Source& source, OperatorState& state) {
  Context& context = state.context();
  context.EndRun();
  context.StartRun();
  source.Rewind(state);
}

RowBatch* Source::NextOwnBatch(OperatorState&) const {
  PERFETTO_FATAL("Source has no batches of its own");
}

// Defined out of line so that Source's vtable is emitted in one object file.
bool Source::HasInPlace() const {
  return false;
}

base::Status KeyTypeError(std::string_view stage, uint32_t key) {
  return base::ErrStatus("%.*s: key %u must be a column holding one type",
                         static_cast<int>(stage.size()), stage.data(), key + 1);
}

base::Status OverflowError(std::string_view stage) {
  return base::ErrStatus("%.*s: integer overflow",
                         static_cast<int>(stage.size()), stage.data());
}

}  // namespace perfetto::trace_processor::core::exec
