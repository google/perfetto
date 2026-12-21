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

#include "src/trace_processor/perfetto_sql/pipesql/builtin_function.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/string_utils.h"
#include "src/trace_processor/core/exec/expression.h"

namespace perfetto::trace_processor::pipesql {
namespace {

using core::exec::ExprStep;

// IIF: a CASE of its condition and two values.
class Iif final : public BuiltinFunction {
 public:
  Iif() : BuiltinFunction("IIF", 3, 3) {}

  void Expand(base::Span<const uint32_t> arguments,
              std::vector<ExprStep>* steps) const override {
    const CaseBranch branches[] = {{arguments[0], arguments[1]}};
    AddCase(branches, arguments[2], steps);
  }
};

// COALESCE and IFNULL: a CASE giving the first argument which is not null.
class Coalesce final : public BuiltinFunction {
 public:
  Coalesce(std::string_view name, std::optional<uint32_t> max_arguments)
      : BuiltinFunction(name, 2, max_arguments) {}

  void Expand(base::Span<const uint32_t> arguments,
              std::vector<ExprStep>* steps) const override {
    size_t last = arguments.size() - 1;
    std::vector<CaseBranch> branches;
    for (size_t i = 0; i < last; ++i) {
      branches.push_back({ExprStep::kPresent, arguments[i]});
    }
    AddCase(branches, arguments[last], steps);
  }
};

}  // namespace

void AddCase(base::Span<const CaseBranch> branches,
             uint32_t otherwise,
             std::vector<ExprStep>* steps) {
  // A kCase reads its kWhens from consecutive steps.
  auto first = static_cast<uint32_t>(steps->size());
  for (const CaseBranch& branch : branches) {
    steps->push_back(core::exec::MakeStep(ExprStep::Op::kWhen, branch.condition,
                                          branch.value));
  }
  ExprStep step = core::exec::MakeStep(ExprStep::Op::kCase, first,
                                       static_cast<uint32_t>(branches.size()));
  step.c = otherwise;
  steps->push_back(step);
}

void BuiltinFunction::Anchor() const {}

base::Span<const BuiltinFunction* const> BuiltinFunctions() {
  static const Coalesce kCoalesce("COALESCE", std::nullopt);
  static const Coalesce kIfnull("IFNULL", 2);
  static const Iif kIif{};
  static const BuiltinFunction* const kAll[] = {&kCoalesce, &kIfnull, &kIif};
  return kAll;
}

const BuiltinFunction* FindBuiltinFunction(std::string_view name) {
  for (const BuiltinFunction* function : BuiltinFunctions()) {
    if (base::CaseInsensitiveEqual(name, function->name())) {
      return function;
    }
  }
  return nullptr;
}

}  // namespace perfetto::trace_processor::pipesql
