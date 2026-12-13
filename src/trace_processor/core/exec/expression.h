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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_EXPRESSION_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_EXPRESSION_H_

#include <cstdint>
#include <string>
#include <vector>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/util/flex_vector.h"

namespace perfetto::trace_processor::core::exec {

class ScalarFunction;

// One step of an ExprProgram. Step `i` computes register `i` from the batch
// or from earlier registers.
struct ExprStep {
  enum class Op : uint8_t {
    // Reads batch column `a`. Integer columns of any width read as Int64.
    kColumn,
    // A constant: `int_value`, the raw id of a string for kString, or
    // `double_value`, by `type`.
    kConstant,
    // A null of `type`.
    kNull,
    // The run's param `a` (see Context::params()), bound as a value of
    // `type`: null unless it is valid.
    kBound,
    // Int64 to Double.
    kToDouble,
    kAdd,
    kSub,
    kMul,
    kDiv,
    kMod,
    // Compares `a` and `b`, which are of one type, as 0 or 1. Null if either
    // is.
    kEq,
    kNe,
    kLt,
    kLe,
    kGt,
    kGe,
    // `int_value` where `a` is present, else null.
    kConstantWherePresent,
    // Whether string `a` matches the program's pattern `b`, as SQL does.
    kGlob,
    kRegexp,
    // Whether `a` is null or not, as 0 or 1.
    kIsNull,
    kIsNotNull,
    // SQL's three-valued logic, over integers true where not zero.
    kAnd,
    kOr,
    kNot,
    // Whether `a` is one of the program's `c` values from `b`, of `a`'s type.
    kIn,
    // A kCase branch: condition `a`, or kPresent for `b` not null, and value
    // `b`.
    kWhen,
    // For each row, the value of the first of the `b` kWhens from step `a`
    // whose condition is not null or zero, else `c`.
    kCase,
    // An argument of a kCall: the value of `a`.
    kArgument,
    // `function` of the `b` kArguments from step `a`. Null if any of them is.
    kCall,
  };

  // A kWhen's condition for the rows where its value is not null.
  static constexpr uint32_t kPresent = 0xffffffff;

  Op op = Op::kColumn;
  // The type of the value computed: Int64, Double or String.
  StorageType type = Int64{};
  // The registers read, or for kColumn the batch column.
  uint32_t a = 0;
  uint32_t b = 0;
  uint32_t c = 0;
  int64_t int_value = 0;
  double double_value = 0;
  // The function a kCall calls.
  const ScalarFunction* function = nullptr;
};

inline ExprStep MakeStep(ExprStep::Op op, uint32_t a, uint32_t b) {
  ExprStep step;
  step.op = op;
  step.a = a;
  step.b = b;
  return step;
}

// A typed expression, flattened so that each step reads only steps before
// it. The last step is the result.
//
// Every step is typed when the plan is built, so evaluating one dispatches on
// its op and type once per batch and then runs one loop over every row of the
// batch. A row the batch no longer keeps costs no more to compute than to
// skip, and computing it keeps the loop free of branches. Only the rows kept
// count for failures.
//
// Any null operand gives null. Division or remainder by zero gives null, as in
// SQLite. An integer overflow, which SQLite would answer with a double, fails
// the run, at a row the batch keeps, possibly in a kCase branch it does not
// take.
struct ExprProgram {
  std::vector<ExprStep> steps;
  // The patterns the program's kGlob and kRegexp steps match.
  std::vector<std::string> patterns;
  // Whether to match each kGlob pattern with every string in the pool before
  // running (see GlobMatch).
  bool match_pool = false;
  // The values of the program's kIn lists: a double is its CanonicalFloatBits.
  std::vector<int64_t> values;
};

// Calls `f` with each step `step` reads.
template <typename F>
void ForEachOperand(const ExprStep& step, F f) {
  using Op = ExprStep::Op;
  switch (step.op) {
    case Op::kColumn:
    case Op::kConstant:
    case Op::kNull:
    case Op::kBound:
      return;
    case Op::kToDouble:
    case Op::kConstantWherePresent:
    case Op::kGlob:
    case Op::kRegexp:
    case Op::kIsNull:
    case Op::kIsNotNull:
    case Op::kNot:
    case Op::kIn:
    case Op::kArgument:
      f(step.a);
      return;
    case Op::kAdd:
    case Op::kSub:
    case Op::kMul:
    case Op::kDiv:
    case Op::kMod:
    case Op::kEq:
    case Op::kNe:
    case Op::kLt:
    case Op::kLe:
    case Op::kGt:
    case Op::kGe:
    case Op::kAnd:
    case Op::kOr:
      f(step.a);
      f(step.b);
      return;
    case Op::kWhen:
      if (step.a != ExprStep::kPresent) {
        f(step.a);
      }
      f(step.b);
      return;
    case Op::kCase:
      for (uint32_t k = 0; k < step.b; ++k) {
        f(step.a + k);
      }
      f(step.c);
      return;
    case Op::kCall:
      for (uint32_t k = 0; k < step.b; ++k) {
        f(step.a + k);
      }
      return;
  }
}

// Adds the batch columns `programs` read to `out`.
void DescribeReads(base::Span<const ExprProgram> programs, StepColumns* out);

// Computes a program for the rows a batch keeps.
class ExprEvaluator;

// An evaluator of `program` for the runs of `state`. `pool` holds the strings
// the program reads.
ExprEvaluator& NewExprEvaluator(OperatorState& state,
                                const ExprProgram& program,
                                Context& context,
                                const StringPool* pool);

// Narrows `batch`'s selection to the rows the integer program is true for.
// False if it failed, after failing `state`'s run.
bool KeepWhereTrue(ExprEvaluator&, RowBatch* batch, OperatorState* state);

// Appends one column to each batch for each program.
class Compute final : public Transform {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }
  void DescribeColumns(StepColumns* out) const override;

  // `pool` holds the strings the programs read, and must outlive this.
  Compute(std::vector<ExprProgram> programs, const StringPool* pool);

  OperatorState* MakeState(Context& context) const override;
  bool Process(RowBatch& batch, OperatorState& state) const override;

 private:
  friend class PipelineFormatter;

  std::vector<ExprProgram> programs_;
  const StringPool* pool_;
};

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_EXPRESSION_H_
