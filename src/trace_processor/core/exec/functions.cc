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
#include <string>
#include <string_view>
#include <vector>

#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/string_utils.h"
#include "src/trace_processor/core/exec/expression.h"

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

}  // namespace perfetto::trace_processor::core::exec
