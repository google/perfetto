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

#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_or.h"
#include "src/trace_processor/core/exec/functions.h"
#include "src/trace_processor/core/exec/row_store.h"
#include "src/trace_processor/core/util/object_arena.h"

namespace perfetto::trace_processor::core::exec {
namespace {

// LEAD and LAG, of a value, an offset and a default: the row `offset` rows
// after or before.
class Shift final : public WindowFunction {
 public:
  Shift(std::string_view name, bool after, uint32_t offset)
      : WindowFunction(name, {1, 3, /*constant=*/1}),
        after_(after),
        offset_(offset) {}

  base::StatusOr<const WindowFunction*> Bind(
      const FunctionConstant& constant,
      ObjectArena* arena) const override {
    const auto* offset = std::get_if<int64_t>(&constant);
    if (!offset || *offset < 0 ||
        *offset > std::numeric_limits<uint32_t>::max()) {
      return base::ErrStatus("an offset which is an integer from 0 to %u",
                             std::numeric_limits<uint32_t>::max());
    }
    const WindowFunction* bound =
        arena->New<Shift>(name(), after_, static_cast<uint32_t>(*offset));
    return bound;
  }

  void Rows(const WindowCall&,
            uint64_t,
            uint32_t first,
            uint32_t count,
            uint64_t* rows) const override {
    // Before the first row wraps past the end.
    uint64_t row =
        after_ ? uint64_t{first} + offset_ : uint64_t{first} - offset_;
    for (uint32_t i = 0; i < count; ++i) {
      rows[i] = row + i;
    }
  }

 private:
  std::string ConstantToString() const override {
    return std::to_string(offset_);
  }

  const bool after_;
  const uint32_t offset_;
};

}  // namespace

base::StatusOr<const WindowFunction*> WindowFunction::Bind(
    const FunctionConstant&,
    ObjectArena*) const {
  PERFETTO_FATAL("Takes no constant");
}

std::string WindowFunction::ConstantToString() const {
  return std::string();
}

std::string WindowFunction::ToString(
    base::Span<const std::string> columns) const {
  return CallToString(name_, arguments_, columns, ConstantToString());
}

uint64_t WindowFunction::Prepare(const WindowCall&, RowStore&) const {
  return 0;
}

base::Span<const WindowFunction* const> WindowFunctions() {
  static const Shift kLead("LEAD", /*after=*/true, /*offset=*/1);
  static const Shift kLag("LAG", /*after=*/false, /*offset=*/1);
  static const WindowFunction* const kAll[] = {&kLead, &kLag};
  return kAll;
}

}  // namespace perfetto::trace_processor::core::exec
