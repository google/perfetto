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

#include "src/trace_processor/perfetto_sql/pipeline/literal.h"

#include <cstdint>
#include <string>
#include <string_view>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/variant.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/filter_value_cast.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/common/value_fetcher.h"
#include "src/trace_processor/core/exec/filter.h"
#include "src/trace_processor/core/exec/functions.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_serialization.h"

namespace perfetto::trace_processor::pipeline {
namespace ex = core::exec;
namespace {

// Hands literals to the shared param casts, so they mean for each column
// type what any other param means. A scalar is the first literal; IN
// iterates them all.
struct LiteralFetcher : core::ValueFetcher {
  static constexpr Type kInt64 = 0;
  static constexpr Type kDouble = 1;
  static constexpr Type kString = 2;
  static constexpr Type kNull = 3;

  LiteralFetcher(const Literal* l, uint32_t n) : literals(l), count(n) {}

  Type GetValueType(uint32_t) const {
    const Literal& literal = literals[at];
    PERFETTO_CHECK(!literal.is_given());
    return literal.is_double()   ? kDouble
           : literal.is_string() ? kString
           : literal.is_null()   ? kNull
                                 : kInt64;
  }
  int64_t GetInt64Value(uint32_t) const { return literals[at].int_value; }
  double GetDoubleValue(uint32_t) const { return literals[at].double_value; }
  const char* GetStringValue(uint32_t) const {
    return literals[at].text.c_str();
  }
  bool IteratorInit(uint32_t) {
    at = 0;
    return count != 0;
  }
  bool IteratorNext(uint32_t) { return ++at < count; }

  const Literal* literals;
  uint32_t count;
  uint32_t at = 0;
};

}  // namespace

std::optional<std::string> CheckLiteralTypes(core::Op op,
                                             base::Span<const Literal> literals,
                                             core::StorageType type) {
  bool string_column = type.Is<core::String>();
  if (op.IsAnyOf<core::OnlyStringOp>() && !string_column) {
    return std::string(
        "a string column to match with GLOB or REGEXP, but got a numeric "
        "column");
  }
  if (literals.size() == 1 &&
      (literals[0].is_given() || literals[0].is_null())) {
    return std::nullopt;
  }
  if (op.IsAnyOf<core::NullOp>()) {
    return std::nullopt;
  }
  for (const Literal& literal : literals) {
    // A parameter's value, and so its type, is only known when the plan runs.
    if (literal.is_given() || literal.is_null()) {
      continue;
    }
    if (string_column != literal.is_string()) {
      return std::string(string_column ? "a string to compare with a string "
                                         "column, but got a number"
                                       : "a number to compare with a numeric "
                                         "column, but got a string");
    }
  }
  return std::nullopt;
}

ex::ParamValue CastLiterals(const core::Op& op,
                            const Literal* literals,
                            uint32_t count,
                            core::StorageType type,
                            const StringPool& pool) {
  LiteralFetcher fetcher(literals, count);
  ex::ParamValue value;
  if (op.Is<core::In>()) {
    ex::GetParamListCaster<LiteralFetcher>(type)(fetcher, 0, pool, &value);
  } else {
    ex::GetParamCaster<LiteralFetcher>(type, op)(fetcher, 0, pool, &value);
  }
  return value;
}

ResolvedComparison ResolveLiteralComparison(const core::Op& op,
                                            const Literal& literal,
                                            bool double_value) {
  LiteralFetcher fetcher(&literal, 1);
  core::NonNullOp non_null = *op.TryDowncast<core::NonNullOp>();
  core::filter::CastFilterValueResult cast =
      double_value
          ? core::filter::CastFilterValue<core::Double>(0, fetcher, non_null)
          : core::filter::CastFilterValue<core::Int64>(0, fetcher, non_null);
  ResolvedComparison resolved;
  switch (cast.validity) {
    case core::filter::CastFilterValueResult::kAllMatch:
      resolved.kind = ResolvedComparison::AlwaysTrue{};
      return resolved;
    case core::filter::CastFilterValueResult::kNoneMatch:
      resolved.kind = ResolvedComparison::AlwaysFalse{};
      return resolved;
    case core::filter::CastFilterValueResult::kValid:
      break;
  }
  if (double_value) {
    resolved.literal.type = core::Double{};
    resolved.literal.double_value = base::unchecked_get<double>(cast.value);
  } else {
    resolved.literal.int_value = base::unchecked_get<int64_t>(cast.value);
  }
  return resolved;
}

void SerializeLiteral(PlanCodec& c, Literal* literal) {
  c.Pod(&literal->type);
  if (literal->is_given()) {
    c.Pod(&literal->bound);
    bool typed = literal->bound_type.has_value();
    c.Pod(&typed);
    if (typed) {
      if (!literal->bound_type) {
        literal->bound_type.emplace(core::Int64{});
      }
      c.Pod(&*literal->bound_type);
    }
  } else if (literal->is_double()) {
    c.Pod(&literal->double_value);
  } else if (literal->is_string()) {
    c.Str(&literal->text);
  } else if (!literal->is_null()) {
    c.Pod(&literal->int_value);
  }
}

void SerializeLiteral(PlanCodec& c, std::optional<Literal>* literal) {
  bool present = literal->has_value();
  c.Pod(&present);
  if (!present) {
    return;
  }
  if (!*literal) {
    literal->emplace();
  }
  SerializeLiteral(c, &**literal);
}

core::exec::FunctionConstant ToFunctionConstant(const Literal& literal) {
  PERFETTO_CHECK(!literal.is_given());
  if (literal.is_string()) {
    return std::string_view(literal.text);
  }
  if (literal.is_double()) {
    return literal.double_value;
  }
  return literal.int_value;
}

}  // namespace perfetto::trace_processor::pipeline
