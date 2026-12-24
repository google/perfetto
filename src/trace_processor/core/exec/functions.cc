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

#include "src/trace_processor/core/exec/functions.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_or.h"
#include "perfetto/ext/base/string_utils.h"
#include "src/trace_processor/core/exec/expression.h"
#include "src/trace_processor/core/exec/row_store.h"
#include "src/trace_processor/core/util/object_arena.h"

namespace perfetto::trace_processor::core::exec {
namespace {

constexpr StorageType kTwoInt64s[] = {Int64{}, Int64{}};
constexpr StorageType kTwoDoubles[] = {Double{}, Double{}};

// MAX or MIN of two or more numbers.
template <typename T>
class ExtremeOf final : public ScalarFunction {
 public:
  ExtremeOf(std::string_view name,
            base::Span<const StorageType> arguments,
            bool max)
      : ScalarFunction(name, arguments, /*repeats_last=*/true, arguments[0]),
        max_(max) {}

  void Compute(const ScalarInput& in, void* out) const override {
    auto* o = static_cast<T*>(out);
    const T* first = in.Values<T>(0);
    std::copy(first, first + in.rows, o);
    for (size_t i = 1; i < in.arguments.size(); ++i) {
      const T* x = in.Values<T>(i);
      if (max_) {
        for (uint32_t r = 0; r < in.rows; ++r) {
          o[r] = std::max(o[r], x[r]);
        }
      } else {
        for (uint32_t r = 0; r < in.rows; ++r) {
          o[r] = std::min(o[r], x[r]);
        }
      }
    }
  }

 private:
  const bool max_;
};

}  // namespace

void ScalarFunction::Anchor() const {}

base::Span<const ScalarFunction* const> ScalarFunctions() {
  static const ExtremeOf<int64_t> kMax("MAX", kTwoInt64s, /*max=*/true);
  static const ExtremeOf<double> kDoubleMax("MAX", kTwoDoubles, /*max=*/true);
  static const ExtremeOf<int64_t> kMin("MIN", kTwoInt64s, /*max=*/false);
  static const ExtremeOf<double> kDoubleMin("MIN", kTwoDoubles, /*max=*/false);
  static const ScalarFunction* const kAll[] = {&kMax, &kDoubleMax, &kMin,
                                               &kDoubleMin};
  return kAll;
}

std::string FunctionArguments::ToString() const {
  std::string out = max ? "" : "at least ";
  out += std::to_string(min);
  if (max && *max != min) {
    out += " to " + std::to_string(*max);
  }
  return out + (min == 1 && max == min ? " argument" : " arguments");
}

std::string CallToString(std::string_view name,
                         const FunctionArguments& arguments,
                         base::Span<const std::string> columns,
                         const std::string& constant) {
  std::vector<std::string> all(columns.begin(), columns.end());
  if (arguments.constant) {
    size_t at = std::min<size_t>(*arguments.constant, all.size());
    all.insert(all.begin() + static_cast<ptrdiff_t>(at), constant);
  }
  if (arguments.star) {
    return std::string(name) + "(*)";
  }
  return std::string(name) + "(" + base::Join(all, ", ") + ")";
}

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
