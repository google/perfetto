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

#ifndef SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPESQL_BUILTIN_FUNCTION_H_
#define SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPESQL_BUILTIN_FUNCTION_H_

#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

#include "perfetto/ext/base/span.h"
#include "src/trace_processor/core/exec/expression.h"

namespace perfetto::trace_processor::pipesql {

// A branch of a CASE: the step computing its condition, or ExprStep::kPresent
// to take the rows where its value is not null, and that computing its value.
struct CaseBranch {
  uint32_t condition;
  uint32_t value;
};

// Adds the CASE of `branches`, else step `otherwise`, to `steps`.
void AddCase(base::Span<const CaseBranch> branches,
             uint32_t otherwise,
             std::vector<core::exec::ExprStep>* steps);

// One of the few functions which are another way to write SQL's own syntax,
// e.g. COALESCE for a CASE, so are compiled to it. Any other function is a
// core::exec::ScalarFunction, which only computes values. Functions hold
// nothing, so each is shared.
class BuiltinFunction {
 public:
  BuiltinFunction(const BuiltinFunction&) = delete;
  BuiltinFunction& operator=(const BuiltinFunction&) = delete;
  BuiltinFunction(BuiltinFunction&&) = delete;
  BuiltinFunction& operator=(BuiltinFunction&&) = delete;

  // As written in SQL, in upper case.
  std::string_view name() const { return name_; }
  // How many arguments it takes. No maximum if it takes any number from the
  // minimum.
  uint32_t min_arguments() const { return min_arguments_; }
  std::optional<uint32_t> max_arguments() const { return max_arguments_; }

  // Adds what it stands for to `steps`, the last of them its result, given the
  // step computing each argument.
  virtual void Expand(base::Span<const uint32_t> arguments,
                      std::vector<core::exec::ExprStep>* steps) const = 0;

 protected:
  BuiltinFunction(std::string_view name,
                  uint32_t min_arguments,
                  std::optional<uint32_t> max_arguments)
      : name_(name),
        min_arguments_(min_arguments),
        max_arguments_(max_arguments) {}
  ~BuiltinFunction() = default;

 private:
  // Defined in the .cc only so that the vtable is, for -Wweak-vtables.
  virtual void Anchor() const;

  std::string_view name_;
  uint32_t min_arguments_;
  std::optional<uint32_t> max_arguments_;
};

// Every built-in.
base::Span<const BuiltinFunction* const> BuiltinFunctions();

// The built-in called `name`, in any case, or null if there is none.
const BuiltinFunction* FindBuiltinFunction(std::string_view name);

}  // namespace perfetto::trace_processor::pipesql

#endif  // SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPESQL_BUILTIN_FUNCTION_H_
