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

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/string_utils.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/row_store.h"

namespace perfetto::trace_processor::core::exec {
namespace {

// A row past the end of every partition.
constexpr uint64_t kNoRow = std::numeric_limits<uint64_t>::max();

// LEAD and LAG: the row `offset` rows after or before.
class Shift final : public WindowFunction {
 public:
  Shift(WindowCall::Function id, const char* name, bool after)
      : WindowFunction(id, name, kArguments, 0, Order::kOrderBy),
        after_(after) {}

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

// For every row, of the partition's n non-null values in order, the first
// which at least `fraction` of them are at or below: the one at index
// max(ceil(fraction * n), 1) - 1, as in SQL's PERCENTILE_DISC.
class PercentileDisc final : public WindowFunction {
 public:
  PercentileDisc()
      : WindowFunction(WindowCall::Function::kPercentileDisc,
                       "PERCENTILE_DISC",
                       kArguments,
                       1,
                       Order::kValue) {}

  uint64_t Prepare(const WindowCall& call, RowStore& rows) const override {
    base::Span<const GatherSource> sources = rows.Sources(call.column);
    auto has_value = [&](uint32_t row) {
      uint32_t place = rows.RowPlace(row);
      const GatherSource& source = sources[place >> kPlaceRowBits];
      return !source.validity ||
             source.validity->is_set(source.start + (place & kPlaceRowMask));
    };
    uint32_t size = rows.size();
    uint32_t values = 0;
    for (uint32_t row = 0; row < size; ++row) {
      values += has_value(row);
    }
    if (values == 0) {
      return kNoRow;
    }
    double rank = std::ceil(call.fraction * static_cast<double>(values));
    uint32_t want = rank <= 1 ? 0 : static_cast<uint32_t>(rank) - 1;
    for (uint32_t row = 0;; ++row) {
      if (has_value(row) && want-- == 0) {
        return row;
      }
    }
  }

  void Rows(const WindowCall&,
            uint64_t prepared,
            uint32_t,
            uint32_t count,
            uint64_t* rows) const override {
    for (uint32_t i = 0; i < count; ++i) {
      rows[i] = prepared;
    }
  }

 private:
  static constexpr WindowArgument kArguments[] = {WindowArgument::kFraction};
};

base::Span<const WindowFunction* const> Registry() {
  static const Shift kLead(WindowCall::Function::kLead, "LEAD", true);
  static const Shift kLag(WindowCall::Function::kLag, "LAG", false);
  static const PercentileDisc kPercentileDisc;
  static const WindowFunction* const kAll[] = {&kLead, &kLag, &kPercentileDisc};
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
