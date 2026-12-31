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

#ifndef SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_LITERAL_H_
#define SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_LITERAL_H_

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_or.h"
#include "perfetto/ext/base/type_set.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/filter.h"
#include "src/trace_processor/core/exec/functions.h"
#include "src/trace_processor/core/util/object_arena.h"

namespace perfetto::trace_processor {
class StringPool;
}  // namespace perfetto::trace_processor

namespace perfetto::trace_processor::pipeline {

class PlanCodec;

// A value given for a statement's whole execution by its caller.
struct ExternalLiteral {};
// A value bound for each run.
struct BoundLiteral {};

// A value written in a query: a number or a string; an external literal, a
// value fixed for a whole execution of the statement which its caller gives; or
// a bound param, which stands for one of the values a run binds.
struct Literal {
  using Type = base::TypeSet<core::Int64,
                             core::Double,
                             core::String,
                             core::Null,
                             ExternalLiteral,
                             BoundLiteral>;

  static Literal Int64(int64_t value) {
    Literal literal;
    literal.type = core::Int64{};
    literal.int_value = value;
    return literal;
  }

  static Literal Double(double value) {
    Literal literal;
    literal.type = core::Double{};
    literal.double_value = value;
    return literal;
  }

  static Literal String(std::string_view value) {
    Literal literal;
    literal.type = core::String{};
    literal.text = value;
    return literal;
  }

  static Literal Null() {
    Literal literal;
    literal.type = core::Null{};
    return literal;
  }

  // Value `index` of those the caller gives when it sets the statement's
  // external literals (see ParamBindings::SetExternalLiterals).
  static Literal External(uint32_t index) {
    Literal literal;
    literal.type = ExternalLiteral{};
    literal.bound = index;
    return literal;
  }

  // Value `index` of those bound per execution run (see ParamBindings::Bind).
  static Literal Bound(uint32_t index) {
    Literal literal;
    literal.type = BoundLiteral{};
    literal.bound = index;
    return literal;
  }

  // As Bound(index), of `type`, so that an expression can read it.
  static Literal Bound(uint32_t index, core::StorageType type) {
    Literal literal = Bound(index);
    literal.bound_type = type;
    return literal;
  }

  bool is_double() const { return type.Is<core::Double>(); }
  bool is_string() const { return type.Is<core::String>(); }
  bool is_null() const { return type.Is<core::Null>(); }
  bool is_external() const { return type.Is<ExternalLiteral>(); }
  bool is_bound() const { return type.Is<BoundLiteral>(); }
  // Whether the value is given by whoever runs the plan.
  bool is_given() const { return is_external() || is_bound(); }

  Type type{core::Int64{}};
  // For an external or bound literal, which of the given values it is.
  uint32_t bound = 0;
  // For a bound literal, the type it is bound as, if it is read other than by
  // comparing it with a column, which gives it the column's.
  std::optional<core::StorageType> bound_type;
  int64_t int_value = 0;
  double double_value = 0;
  std::string text;
};

// Checks that `literals` match the kind of a column of storage `type` when
// compared via `op`. Returns a short expected-value description on mismatch,
// or nullopt if valid (or if `op` does not compare values, or a given param).
std::optional<std::string> CheckLiteralTypes(core::Op op,
                                             base::Span<const Literal> literals,
                                             core::StorageType type);

// Casts the `count` literals `op` compares with for a column of storage `type`,
// as the dataframe's filters cast them.
core::exec::ParamValue CastLiterals(const core::Op& op,
                                    const Literal* literals,
                                    uint32_t count,
                                    core::StorageType type,
                                    const StringPool& pool);

// What comparing a value with a literal comes to, once the literal is of the
// value's type. Comparing an integer with 2.5, say, is decided without 2.5: `n
// = 2.5` is never true, and `n > 2.5` is `n > 2`.
struct ResolvedComparison {
  // Compare with `literal`.
  struct Compare {};
  // True or false for every value which is not null.
  struct AlwaysTrue {};
  struct AlwaysFalse {};
  using Kind = base::TypeSet<Compare, AlwaysTrue, AlwaysFalse>;
  Kind kind{Compare{}};
  Literal literal;
};

// Resolves comparing a number with the number `literal` by `op`, one of =, !=,
// <,
// <=, > and >=. The value is a double if `double_value`, else an integer. Means
// what a filter on a column of that type means.
ResolvedComparison ResolveLiteralComparison(const core::Op& op,
                                            const Literal& literal,
                                            bool double_value);

// Writes or reads `literal`.
void SerializeLiteral(PlanCodec&, Literal* literal);
void SerializeLiteral(PlanCodec&, std::optional<Literal>* literal);

// `literal` as a function is given it. It must be written in the query, and
// outlive the result.
core::exec::FunctionConstant ToFunctionConstant(const Literal& literal);

// The function to run for a call to `function` with `constant`, if it gives
// one. `arena` owns the function if it is not `function` itself.
template <typename T>
base::StatusOr<const T*> BindFunction(const T* function,
                                      const std::optional<Literal>& constant,
                                      core::ObjectArena* arena) {
  if (!constant) {
    return function;
  }
  base::StatusOr<const T*> bound =
      function->Bind(ToFunctionConstant(*constant), arena);
  if (!bound.ok()) {
    return base::ErrStatus("%s: expected %s",
                           std::string(function->name()).c_str(),
                           bound.status().c_message());
  }
  return bound;
}

}  // namespace perfetto::trace_processor::pipeline

#endif  // SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_LITERAL_H_
