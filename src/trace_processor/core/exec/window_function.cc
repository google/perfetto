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

#include "src/trace_processor/core/exec/window_function.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/string_utils.h"
#include "src/trace_processor/core/exec/row_store.h"

namespace perfetto::trace_processor::core::exec {
namespace {

// LEAD and LAG: the row `offset` rows after or before.
class Shift final : public WindowFunction {
 public:
  Shift(WindowCall::Function id, std::string_view name, bool after)
      : WindowFunction(id, name, kArguments, 0), after_(after) {}

  void Rows(const WindowCall& call,
            uint64_t,
            uint32_t first,
            uint32_t count,
            uint64_t* rows) const override {
    // Before the first row wraps past the end.
    uint64_t row =
        after_ ? uint64_t{first} + call.offset : uint64_t{first} - call.offset;
    for (uint32_t i = 0; i < count; ++i) {
      rows[i] = row + i;
    }
  }

 private:
  static constexpr WindowArgument kArguments[] = {WindowArgument::kOffset,
                                                  WindowArgument::kDefault};
  const bool after_;
};

base::Span<const WindowFunction* const> Registry() {
  static const Shift kLead(WindowCall::Function::kLead, "LEAD",
                           /*after=*/true);
  static const Shift kLag(WindowCall::Function::kLag, "LAG",
                          /*after=*/false);
  static const WindowFunction* const kAll[] = {&kLead, &kLag};
  return kAll;
}

}  // namespace

uint64_t WindowFunction::Prepare(const WindowCall&, RowStore&) const {
  return 0;
}

const WindowFunction& GetWindowFunction(WindowCall::Function function) {
  const WindowFunction* found = Registry()[static_cast<size_t>(function)];
  PERFETTO_DCHECK(found->id() == function);
  return *found;
}

const WindowFunction* FindWindowFunction(std::string_view name) {
  for (const WindowFunction* function : Registry()) {
    if (base::CaseInsensitiveEqual(name, function->name())) {
      return function;
    }
  }
  return nullptr;
}

}  // namespace perfetto::trace_processor::core::exec
