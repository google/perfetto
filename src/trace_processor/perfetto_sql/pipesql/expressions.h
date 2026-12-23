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

#ifndef SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPESQL_EXPRESSIONS_H_
#define SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPESQL_EXPRESSIONS_H_

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_or.h"
#include "src/perfetto_sql/syntaqlite/syntaqlite_perfetto.h"
#include "src/trace_processor/core/exec/expression.h"
#include "src/trace_processor/core/exec/functions.h"
#include "src/trace_processor/perfetto_sql/pipeline/expression.h"
#include "src/trace_processor/perfetto_sql/pipeline/literal.h"

namespace perfetto::trace_processor::pipesql {

class Translator;

// Translates AST node `expr`, which must be one integer constant.
base::StatusOr<int64_t> TranslateInt64Literal(Translator*, uint32_t expr);

// Translates AST node `expr`, which must be one constant other than NULL.
base::StatusOr<pipeline::Literal> TranslateLiteral(Translator*, uint32_t expr);

// The AST nodes of the arguments of `call`, at AST node `at`, to the function
// called `name`. Refuses a call other than as it `takes`, whatever kind of
// function it is.
base::StatusOr<base::Span<const uint32_t>> CallArguments(
    Translator*,
    uint32_t at,
    const SyntaqliteFunctionCall& call,
    const std::string& name,
    const core::exec::FunctionArguments& takes);

// Whether AST node `expr` reads a column: TRUE and FALSE are values.
bool IsColumnRef(Translator*, uint32_t expr);

// Translates scalar expression AST node `expr` into `out` in the builder's
// arena.
base::Status TranslateExpr(Translator*, uint32_t expr, pipeline::Expr* out);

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
  const core::exec::FunctionArguments& arguments() const { return arguments_; }

  // Adds what it stands for to `steps`, the last of them its result, given the
  // step computing each argument.
  virtual void Expand(base::Span<const uint32_t> arguments,
                      std::vector<core::exec::ExprStep>* steps) const = 0;

 protected:
  BuiltinFunction(std::string_view name,
                  const core::exec::FunctionArguments& arguments)
      : name_(name), arguments_(arguments) {}
  ~BuiltinFunction() = default;

 private:
  // Defined in the .cc only so that the vtable is, for -Wweak-vtables.
  virtual void Anchor() const;

  std::string_view name_;
  core::exec::FunctionArguments arguments_;
};

// Every built-in.
base::Span<const BuiltinFunction* const> BuiltinFunctions();

}  // namespace perfetto::trace_processor::pipesql

#endif  // SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPESQL_EXPRESSIONS_H_
