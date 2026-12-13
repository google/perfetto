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

#include "src/trace_processor/perfetto_sql/pipeline/expression.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/status_macros.h"
#include "perfetto/ext/base/status_or.h"
#include "perfetto/ext/base/string_view.h"
#include "perfetto/ext/base/type_set.h"
#include "perfetto/ext/base/utils.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/functions.h"
#include "src/trace_processor/perfetto_sql/pipeline/literal.h"
#include "src/trace_processor/perfetto_sql/pipeline/logical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/physical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_serialization.h"

namespace perfetto::trace_processor::pipeline {
namespace {

namespace ex = core::exec;
using Op = ex::ExprStep::Op;

bool IsArithmetic(Op op) {
  return op == Op::kAdd || op == Op::kSub || op == Op::kMul || op == Op::kDiv ||
         op == Op::kMod;
}

bool IsLogic(Op op) {
  return op == Op::kAnd || op == Op::kOr || op == Op::kNot;
}

bool IsComparison(Op op) {
  return op == Op::kEq || op == Op::kNe || op == Op::kLt || op == Op::kLe ||
         op == Op::kGt || op == Op::kGe;
}

// The comparison which holds of `x y` when `op` holds of `y x`.
Op Flipped(Op op) {
  return op == Op::kLt   ? Op::kGt
         : op == Op::kLe ? Op::kGe
         : op == Op::kGt ? Op::kLt
         : op == Op::kGe ? Op::kLe
                         : op;
}

// The steps which test one value, and the operations WHERE answers them with.
struct PredicateOp {
  Op step;
  core::Op op;
};
constexpr PredicateOp kPredicateOps[] = {
    {Op::kEq, core::Eq{}},
    {Op::kNe, core::Ne{}},
    {Op::kLt, core::Lt{}},
    {Op::kLe, core::Le{}},
    {Op::kGt, core::Gt{}},
    {Op::kGe, core::Ge{}},
    {Op::kGlob, core::Glob{}},
    {Op::kRegexp, core::Regex{}},
    {Op::kIsNotNull, core::IsNotNull{}},
    {Op::kIsNull, core::IsNull{}},
    {Op::kIn, core::In{}},
};

std::optional<core::Op> OpOfStep(Op step) {
  for (const PredicateOp& p : kPredicateOps) {
    if (p.step == step) {
      return p.op;
    }
  }
  return std::nullopt;
}

Op StepOfOp(core::Op op) {
  for (const PredicateOp& p : kPredicateOps) {
    if (p.op == op) {
      return p.step;
    }
  }
  PERFETTO_FATAL("No step for this operation");
}

// -----------------------------------------------------------------------------
// Typing and lowering
// -----------------------------------------------------------------------------

// What a node computes. A bare NULL has no type of its own: it takes the type
// of whatever it meets.
struct UnknownKind {};
using Kind = base::
    TypeSet<core::Null, core::Int64, core::Double, core::String, UnknownKind>;

Kind KindOf(core::StorageType type) {
  return type.Is<core::Double>()   ? Kind(core::Double{})
         : type.Is<core::String>() ? Kind(core::String{})
                                   : Kind(core::Int64{});
}

Kind KindOf(const PlanType& type) {
  if (type.is_null()) {
    return Kind(core::Null{});
  }
  return type.storage() ? KindOf(*type.storage()) : Kind(UnknownKind{});
}

core::StorageType StorageOf(Kind kind) {
  return kind.Is<core::Double>()   ? core::StorageType(core::Double{})
         : kind.Is<core::String>() ? core::StorageType(core::String{})
                                   : core::StorageType(core::Int64{});
}

// Types an expression's nodes in order and, given the rows it reads, appends
// the steps computing them. Without them it only checks, as the compiler does
// before every column's type is known. An error is what was expected instead.
class Typer {
 public:
  explicit Typer(const LogicalPlan& plan) : plan_(&plan) {}
  Typer(const OutputProperties& rows,
        ex::ExprProgram* program,
        std::vector<PlannedParam>* values,
        StringPool* pool)
      : rows_(&rows), program_(program), values_(values), pool_(pool) {}

  // The kind of the expression's result.
  base::StatusOr<Kind> Run(const Expr& e) {
    expr_ = &e;
    for (const ex::ExprStep& node : e.nodes) {
      uint32_t reg = 0;
      ASSIGN_OR_RETURN(Kind kind, Type(node, &reg));
      kinds_.push_back(kind);
      regs_.push_back(reg);
    }
    return kinds_.back();
  }

  // Types `e` as a condition: its last step an integer, true unless zero.
  base::Status RunCondition(const Expr& e) {
    RETURN_IF_ERROR(Run(e).status());
    auto last = static_cast<uint32_t>(e.nodes.size() - 1);
    RETURN_IF_ERROR(CheckIsCondition(last));
    if (!rows_) {
      return base::OkStatus();
    }
    EndWith(AddCondition(last));
    return base::OkStatus();
  }

  // Makes register `reg` the program's result, which is its last step.
  void EndWith(uint32_t reg) {
    if (reg != program_->steps.size() - 1) {
      // An earlier step, such as a bare column: repeat it.
      ex::ExprStep step = program_->steps[reg];
      Add(step);
    }
  }

  // The register holding node `i` as `kind`: a null of that type for a bare
  // NULL, an integer widened for a double.
  uint32_t Materialize(uint32_t i, Kind kind) {
    ex::ExprStep step;
    if (kinds_[i].Is<core::Null>()) {
      step.op = Op::kNull;
      step.type = StorageOf(kind);
      return Add(step);
    }
    if (kinds_[i].Is<core::Int64>() && kind.Is<core::Double>()) {
      step.op = Op::kToDouble;
      step.type = core::Double{};
      step.a = regs_[i];
      return Add(step);
    }
    return regs_[i];
  }

 private:
  uint32_t Add(const ex::ExprStep& step) {
    program_->steps.push_back(step);
    return static_cast<uint32_t>(program_->steps.size() - 1);
  }

  base::StatusOr<Kind> Type(const ex::ExprStep& node, uint32_t* reg) {
    if (node.op == Op::kColumn) {
      ColumnId column = node.a;
      Kind kind =
          KindOf(rows_ ? rows_->TypeOf(column) : plan_->columns()[column].type);
      if (!rows_ || kind.Is<core::Null>()) {
        return kind;
      }
      if (kind.Is<UnknownKind>()) {
        return base::ErrStatus("columns of a known type");
      }
      ex::ExprStep step = ex::MakeStep(Op::kColumn, 0, 0);
      step.type = StorageOf(kind);
      step.a = *rows_->PositionOf(column);
      *reg = Add(step);
      return kind;
    }
    if (node.op == Op::kConstant) {
      const Literal& literal = expr_->literals[node.a];
      if (literal.is_given()) {
        return TypeBound(literal, reg);
      }
      if (rows_) {
        ex::ExprStep step = ex::MakeStep(Op::kConstant, 0, 0);
        step.int_value = literal.int_value;
        step.double_value = literal.double_value;
        if (literal.is_string()) {
          step.type = core::String{};
          step.int_value =
              pool_->InternString(base::StringView(literal.text)).raw_id();
        } else if (literal.is_double()) {
          step.type = core::Double{};
        }
        *reg = Add(step);
      }
      return literal.is_string()   ? Kind(core::String{})
             : literal.is_double() ? Kind(core::Double{})
                                   : Kind(core::Int64{});
    }
    if (node.op == Op::kNull) {
      return Kind(core::Null{});
    }
    if (IsComparison(node.op)) {
      return TypeComparison(node, reg);
    }
    if (node.op == Op::kGlob || node.op == Op::kRegexp) {
      return TypeMatch(node, reg);
    }
    if (IsLogic(node.op)) {
      return TypeLogic(node, reg);
    }
    if (node.op == Op::kIn) {
      return TypeIn(node, reg);
    }
    if (node.op == Op::kWhen) {
      // Its kCase types it.
      return Kind(core::Null{});
    }
    if (node.op == Op::kCase) {
      return TypeCase(node, reg);
    }
    if (node.op == Op::kArgument) {
      *reg = regs_[node.a];
      return kinds_[node.a];
    }
    if (node.op == Op::kCall) {
      return TypeCall(node, reg);
    }
    if (node.op == Op::kIsNull || node.op == Op::kIsNotNull) {
      if (rows_) {
        ex::ExprStep step = node;
        step.type = core::Int64{};
        step.a = Materialize(node.a, kinds_[node.a].Is<core::Null>()
                                         ? Kind(core::Int64{})
                                         : kinds_[node.a]);
        *reg = Add(step);
      }
      return Kind(core::Int64{});
    }
    PERFETTO_DCHECK(IsArithmetic(node.op));
    Kind a = kinds_[node.a];
    Kind b = kinds_[node.b];
    if (a.Is<core::String>() || b.Is<core::String>()) {
      return base::ErrStatus("numbers, not strings, in arithmetic");
    }
    if (node.op == Op::kMod && (a.Is<core::Double>() || b.Is<core::Double>())) {
      return base::ErrStatus("integers on both sides of %%");
    }
    if (a.Is<UnknownKind>() || b.Is<UnknownKind>()) {
      return Kind(UnknownKind{});
    }
    // Any arithmetic with NULL is NULL.
    if (a.Is<core::Null>() || b.Is<core::Null>()) {
      return Kind(core::Null{});
    }
    Kind kind = a.Is<core::Double>() || b.Is<core::Double>()
                    ? Kind(core::Double{})
                    : Kind(core::Int64{});
    if (rows_) {
      ex::ExprStep step = ex::MakeStep(node.op, Materialize(node.a, kind),
                                       Materialize(node.b, kind));
      step.type = StorageOf(kind);
      *reg = Add(step);
    }
    return kind;
  }

  base::StatusOr<Kind> TypeComparison(const ex::ExprStep& node, uint32_t* reg) {
    Kind a = kinds_[node.a];
    Kind b = kinds_[node.b];
    RETURN_IF_ERROR(CheckOneKind(a, b, "compare"));
    // A comparison with NULL is NULL.
    if (a.Is<core::Null>() || b.Is<core::Null>()) {
      return Kind(core::Null{});
    }
    if (a.Is<UnknownKind>() || b.Is<UnknownKind>()) {
      return Kind(core::Int64{});
    }
    const ex::ExprStep* left = &expr_->nodes[node.a];
    const ex::ExprStep* right = &expr_->nodes[node.b];
    // A bound value is not known until it runs: it is widened as any other.
    auto known = [this](const ex::ExprStep* s) {
      return s->op == Op::kConstant && !expr_->literals[s->a].is_given();
    };
    if (!(a == b) && (known(left) || known(right))) {
      if (rows_) {
        *reg = known(right)
                   ? AddLiteralComparison(node.op, node.a, *right)
                   : AddLiteralComparison(Flipped(node.op), node.b, *left);
      }
      return Kind(core::Int64{});
    }
    // An integer compared with a double is widened, as arithmetic does.
    if (rows_) {
      Kind kind = a == b ? a : Kind(core::Double{});
      ex::ExprStep step = ex::MakeStep(node.op, Materialize(node.a, kind),
                                       Materialize(node.b, kind));
      step.type = core::Int64{};
      *reg = Add(step);
    }
    return Kind(core::Int64{});
  }

  // Adds the steps comparing node `value` with a number literal of the other
  // type.
  uint32_t AddLiteralComparison(Op op,
                                uint32_t value,
                                const ex::ExprStep& constant) {
    bool double_value = kinds_[value].Is<core::Double>();
    ResolvedComparison resolved = ResolveLiteralComparison(
        *OpOfStep(op), expr_->literals[constant.a], double_value);
    if (!resolved.kind.Is<ResolvedComparison::Compare>()) {
      ex::ExprStep step =
          ex::MakeStep(Op::kConstantWherePresent, regs_[value], 0);
      step.int_value = resolved.kind.Is<ResolvedComparison::AlwaysTrue>();
      return Add(step);
    }
    ex::ExprStep literal = ex::MakeStep(Op::kConstant, 0, 0);
    literal.type = StorageOf(kinds_[value]);
    literal.int_value = resolved.literal.int_value;
    literal.double_value = resolved.literal.double_value;
    ex::ExprStep step = ex::MakeStep(op, regs_[value], Add(literal));
    step.type = core::Int64{};
    return Add(step);
  }

  // A CASE's values share one type, an integer widening to a double.
  base::StatusOr<Kind> TypeCase(const ex::ExprStep& node, uint32_t* reg) {
    const ex::ExprStep* whens = &expr_->nodes[node.a];
    for (uint32_t k = 0; k < node.b; ++k) {
      if (whens[k].a != ex::ExprStep::kPresent) {
        RETURN_IF_ERROR(CheckIsCondition(whens[k].a));
      }
    }
    Kind kind = core::Null{};
    bool unknown = false;
    for (uint32_t k = 0; k <= node.b; ++k) {
      Kind value = kinds_[k < node.b ? whens[k].b : node.c];
      if (value.Is<UnknownKind>()) {
        unknown = true;
        continue;
      }
      RETURN_IF_ERROR(CheckOneKind(kind, value, "choose from"));
      if (kind.Is<core::Null>()) {
        kind = value;
      } else if (!value.Is<core::Null>() && !(value == kind)) {
        kind = core::Double{};
      }
    }
    if (unknown && kind.Is<core::Null>()) {
      kind = UnknownKind{};
    }
    if (!rows_ || kind.Is<core::Null>()) {
      return kind;
    }
    std::vector<ex::ExprStep> branches;
    for (uint32_t k = 0; k < node.b; ++k) {
      ex::ExprStep when = ex::MakeStep(Op::kWhen, 0, 0);
      when.type = StorageOf(kind);
      when.a = whens[k].a == ex::ExprStep::kPresent ? ex::ExprStep::kPresent
                                                    : AddCondition(whens[k].a);
      when.b = Materialize(whens[k].b, kind);
      branches.push_back(when);
    }
    ex::ExprStep step = ex::MakeStep(Op::kCase, 0, 0);
    step.type = StorageOf(kind);
    step.c = Materialize(node.c, kind);
    step.b = node.b;
    for (const ex::ExprStep& when : branches) {
      uint32_t at = Add(when);
      if (&when == &branches.front()) {
        step.a = at;
      }
    }
    *reg = Add(step);
    return kind;
  }

  // Whether `function` can read the arguments of the kCall `node`, an integer
  // widening to a double.
  bool Takes(const ex::ScalarFunction& function,
             const ex::ExprStep& node) const {
    for (uint32_t k = 0; k < node.b; ++k) {
      Kind want = KindOf(function.argument(k));
      Kind got = kinds_[node.a + k];
      if (!(got == want) && !got.Is<core::Null>() && !got.Is<UnknownKind>() &&
          !(got.Is<core::Int64>() && want.Is<core::Double>())) {
        return false;
      }
    }
    return true;
  }

  // A call names any function of its name: the one called is the first which
  // takes its arguments.
  base::StatusOr<Kind> TypeCall(const ex::ExprStep& node, uint32_t* reg) {
    const ex::ScalarFunction* function = nullptr;
    for (const ex::ScalarFunction* f : ex::ScalarFunctions()) {
      if (f->name() == node.function->name() && Takes(*f, node)) {
        function = f;
        break;
      }
    }
    if (!function) {
      return base::ErrStatus("arguments of types %s takes",
                             std::string(node.function->name()).c_str());
    }
    const Kind* first = kinds_.data() + node.a;
    const Kind* last = first + node.b;
    if (std::find(first, last, Kind(UnknownKind{})) != last) {
      return Kind(UnknownKind{});
    }
    // A call with a NULL is NULL.
    if (std::find(first, last, Kind(core::Null{})) != last) {
      return Kind(core::Null{});
    }
    if (rows_) {
      std::vector<ex::ExprStep> arguments;
      for (uint32_t k = 0; k < node.b; ++k) {
        core::StorageType type = function->argument(k);
        arguments.push_back(ex::MakeStep(
            Op::kArgument, Materialize(node.a + k, KindOf(type)), 0));
        arguments.back().type = type;
      }
      auto at = static_cast<uint32_t>(program_->steps.size());
      for (const ex::ExprStep& argument : arguments) {
        Add(argument);
      }
      ex::ExprStep step = ex::MakeStep(Op::kCall, at, node.b);
      step.type = function->output();
      step.function = function;
      *reg = Add(step);
    }
    return KindOf(function->output());
  }

  // The register holding node `i` as an integer condition. A double is true
  // unless it is zero.
  uint32_t AddCondition(uint32_t i) {
    if (!kinds_[i].Is<core::Double>()) {
      return Materialize(i, Kind(core::Int64{}));
    }
    ex::ExprStep zero = ex::MakeStep(Op::kConstant, 0, 0);
    zero.type = core::Double{};
    ex::ExprStep step = ex::MakeStep(Op::kNe, regs_[i], Add(zero));
    return Add(step);
  }

  // AND, OR or NOT, of numbers taken as conditions. NULL is unknown rather
  // than making the result NULL: `NULL OR 1` is 1.
  base::StatusOr<Kind> TypeLogic(const ex::ExprStep& node, uint32_t* reg) {
    bool unary = node.op == Op::kNot;
    RETURN_IF_ERROR(CheckIsCondition(node.a));
    if (!unary) {
      RETURN_IF_ERROR(CheckIsCondition(node.b));
    }
    if (rows_) {
      uint32_t a = AddCondition(node.a);
      ex::ExprStep step =
          ex::MakeStep(node.op, a, unary ? 0 : AddCondition(node.b));
      step.type = core::Int64{};
      *reg = Add(step);
    }
    return Kind(core::Int64{});
  }

  // A number not of `a`'s type, such as 2.5 for an integer, is not listed.
  base::StatusOr<Kind> TypeIn(const ex::ExprStep& node, uint32_t* reg) {
    Kind a = kinds_[node.a];
    for (uint32_t i = 0; i < node.c; ++i) {
      bool string = expr_->literals[node.b + i].is_string();
      RETURN_IF_ERROR(CheckOneKind(
          a, string ? Kind(core::String{}) : Kind(core::Int64{}), "compare"));
    }
    // `NULL IN (...)` is NULL.
    if (a.Is<core::Null>()) {
      return Kind(core::Null{});
    }
    if (!rows_) {
      return Kind(core::Int64{});
    }
    ex::ExprStep step = ex::MakeStep(Op::kIn, regs_[node.a], 0);
    step.b = static_cast<uint32_t>(program_->values.size());
    for (uint32_t i = 0; i < node.c; ++i) {
      const Literal& literal = expr_->literals[node.b + i];
      if (a.Is<core::String>()) {
        program_->values.push_back(
            pool_->InternString(base::StringView(literal.text)).raw_id());
        continue;
      }
      bool doubles = a.Is<core::Double>();
      ResolvedComparison resolved =
          ResolveLiteralComparison(core::Eq{}, literal, doubles);
      if (!resolved.kind.Is<ResolvedComparison::Compare>()) {
        continue;
      }
      program_->values.push_back(
          doubles ? static_cast<int64_t>(
                        base::CanonicalFloatBits(resolved.literal.double_value))
                  : resolved.literal.int_value);
    }
    step.c = static_cast<uint32_t>(program_->values.size()) - step.b;
    *reg = Add(step);
    return Kind(core::Int64{});
  }

  // A bound value, read by each run as the type it is bound as.
  base::StatusOr<Kind> TypeBound(const Literal& literal, uint32_t* reg) {
    if (!literal.is_bound() || !literal.bound_type) {
      return base::ErrStatus("a value of a known type");
    }
    Kind kind = KindOf(*literal.bound_type);
    if (!rows_) {
      return kind;
    }
    PlannedParam value;
    value.state = PlannedParam::BoundValue{};
    value.literals = {literal};
    value.type = *literal.bound_type;
    ex::ExprStep step =
        ex::MakeStep(Op::kBound, static_cast<uint32_t>(values_->size()), 0);
    step.type = *literal.bound_type;
    values_->push_back(std::move(value));
    *reg = Add(step);
    return kind;
  }

  // GLOB or REGEXP.
  base::StatusOr<Kind> TypeMatch(const ex::ExprStep& node, uint32_t* reg) {
    Kind a = kinds_[node.a];
    if (IsNumber(a)) {
      return base::ErrStatus("a string to match with %s",
                             node.op == Op::kGlob ? "GLOB" : "REGEXP");
    }
    // Matching NULL is NULL.
    if (a.Is<core::Null>()) {
      return Kind(core::Null{});
    }
    // A condition on a column reads a bound pattern as a filter does.
    if (expr_->literals[node.b].is_given()) {
      return base::ErrStatus(
          "a parameter as the pattern of %s only to test a "
          "column",
          node.op == Op::kGlob ? "GLOB" : "REGEXP");
    }
    if (rows_) {
      ex::ExprStep step = node;
      step.type = core::Int64{};
      step.a = regs_[node.a];
      step.b = static_cast<uint32_t>(program_->patterns.size());
      program_->patterns.push_back(expr_->literals[node.b].text);
      program_->match_pool = rows_->ShouldMatchPool(*pool_);
      *reg = Add(step);
    }
    return Kind(core::Int64{});
  }

  static bool IsNumber(Kind kind) {
    return kind.Is<core::Int64>() || kind.Is<core::Double>();
  }

  base::Status CheckIsCondition(uint32_t i) const {
    return kinds_[i].Is<core::String>()
               ? base::ErrStatus("numbers, not strings, as conditions")
               : base::OkStatus();
  }

  // Fails if one of `a` and `b`, values to `use` together, is a number and
  // the other a string.
  static base::Status CheckOneKind(Kind a, Kind b, const char* use) {
    if ((a.Is<core::String>() && IsNumber(b)) ||
        (b.Is<core::String>() && IsNumber(a))) {
      return base::ErrStatus(
          "values of one kind to %s, but got a number and a string", use);
    }
    return base::OkStatus();
  }

  const LogicalPlan* plan_ = nullptr;
  const OutputProperties* rows_ = nullptr;
  ex::ExprProgram* program_ = nullptr;
  std::vector<PlannedParam>* values_ = nullptr;
  StringPool* pool_ = nullptr;
  const Expr* expr_ = nullptr;
  // By node, its kind and the register holding it.
  std::vector<Kind> kinds_;
  std::vector<uint32_t> regs_;
};

}  // namespace

base::StatusOr<PlanType> CheckExprType(const LogicalPlan& plan, const Expr& e) {
  ASSIGN_OR_RETURN(Kind kind, Typer(plan).Run(e));
  if (kind.Is<UnknownKind>()) {
    return PlanType::Unknown();
  }
  return PlanType(StorageOf(kind));
}

base::Status CheckCondition(const LogicalPlan& plan, const Expr& conjunct) {
  std::optional<WherePredicate> p = MatchPredicate(conjunct);
  if (!p) {
    return Typer(plan).RunCondition(conjunct);
  }
  std::optional<core::StorageType> type =
      plan.columns()[p->column].type.storage();
  std::optional<std::string> mismatch;
  if (type) {
    mismatch = CheckLiteralTypes(p->op, LiteralsOf(*p, conjunct), *type);
  }
  return mismatch ? base::ErrStatus("%s", mismatch->c_str()) : base::OkStatus();
}

std::vector<ColumnId> ExprColumns(const Expr& e) {
  std::vector<ColumnId> columns;
  for (const ex::ExprStep& node : e.nodes) {
    if (node.op == Op::kColumn) {
      columns.push_back(node.a);
    }
  }
  return columns;
}

void MarkExprColumns(const Expr& e, std::vector<bool>* needed) {
  for (ColumnId column : ExprColumns(e)) {
    (*needed)[column] = true;
  }
}

base::StatusOr<TypedExpr> TypeExpr(const OutputProperties& rows,
                                   const Expr& e,
                                   std::vector<PlannedParam>* values,
                                   StringPool* pool) {
  TypedExpr typed;
  Typer typer(rows, &typed.program, values, pool);
  base::StatusOr<Kind> kind = typer.Run(e);
  if (!kind.ok()) {
    return base::ErrStatus("expected %s", kind.status().c_message());
  }
  // A result which is only ever NULL is a column of Int64 nulls.
  Kind result = kind->Is<core::Null>() ? Kind(core::Int64{}) : *kind;
  typer.EndWith(
      typer.Materialize(static_cast<uint32_t>(e.nodes.size() - 1), result));
  typed.type = StorageOf(result);
  return typed;
}

namespace {

// The expression of `e`'s node `root`. The nodes it does not read become
// NULLs, which compute nothing, so every other node keeps its place.
Expr Subexpr(const Expr& e, uint32_t root) {
  Expr out = e;
  out.nodes.resize(root + 1);
  std::vector<bool> read(root + 1, false);
  read[root] = true;
  for (uint32_t i = root + 1; i-- > 0;) {
    if (read[i]) {
      ex::ForEachOperand(e.nodes[i], [&](uint32_t k) { read[k] = true; });
    } else {
      out.nodes[i] = ex::MakeStep(Op::kNull, 0, 0);
    }
  }
  return out;
}

void AddConjuncts(const Expr& e, uint32_t root, std::vector<Expr>* out) {
  const ex::ExprStep& node = e.nodes[root];
  if (node.op == Op::kAnd) {
    AddConjuncts(e, node.a, out);
    AddConjuncts(e, node.b, out);
    return;
  }
  if (node.op == Op::kOr && e.nodes[node.b].op == Op::kNull) {
    AddConjuncts(e, node.a, out);
    return;
  }
  out->push_back(root == e.nodes.size() - 1 ? e : Subexpr(e, root));
}

}  // namespace

std::vector<Expr> Conjuncts(const Expr& expr) {
  std::vector<Expr> out;
  AddConjuncts(expr, static_cast<uint32_t>(expr.nodes.size() - 1), &out);
  return out;
}

std::optional<WherePredicate> MatchPredicate(const Expr& conjunct) {
  const std::vector<ex::ExprStep>& nodes = conjunct.nodes;
  const ex::ExprStep& root = nodes.back();
  std::optional<core::Op> op = OpOfStep(root.op);
  if (!op) {
    return std::nullopt;
  }
  const ex::ExprStep& a = nodes[root.a];
  WherePredicate p;
  if (IsComparison(root.op)) {
    const ex::ExprStep& b = nodes[root.b];
    bool column_first = a.op == Op::kColumn && b.op == Op::kConstant;
    if (!column_first && !(a.op == Op::kConstant && b.op == Op::kColumn)) {
      return std::nullopt;
    }
    p.column = column_first ? a.a : b.a;
    p.op = column_first ? *op : *OpOfStep(Flipped(root.op));
    p.first_literal = column_first ? b.a : a.a;
    p.literal_count = 1;
    return p;
  }
  if (a.op != Op::kColumn) {
    return std::nullopt;
  }
  p.column = a.a;
  p.op = *op;
  p.first_literal = root.b;
  p.literal_count = op->IsAnyOf<core::NullOp>() ? 0
                    : root.op == Op::kIn        ? root.c
                                                : 1;
  return p;
}

std::vector<ColumnId> NullRejectingColumns(const Expr& conjunct) {
  if (std::optional<WherePredicate> p = MatchPredicate(conjunct)) {
    if (p->op.Is<core::IsNull>()) {
      return {};
    }
    return {p->column};
  }
  const ex::ExprStep& root = conjunct.nodes.back();
  std::vector<ColumnId> columns;
  if (!IsComparison(root.op)) {
    return columns;
  }
  for (uint32_t operand : {root.a, root.b}) {
    if (conjunct.nodes[operand].op == Op::kColumn) {
      columns.push_back(conjunct.nodes[operand].a);
    }
  }
  return columns;
}

base::Span<const Literal> LiteralsOf(const WherePredicate& p,
                                     const Expr& conjunct) {
  const Literal* first = conjunct.literals.data() + p.first_literal;
  return {first, first + p.literal_count};
}

Expr MakePredicate(ColumnId column,
                   core::Op op,
                   std::vector<Literal> literals) {
  Expr e;
  e.nodes.push_back(ex::MakeStep(Op::kColumn, column, 0));
  ex::ExprStep test = ex::MakeStep(StepOfOp(op), 0, 0);
  if (IsComparison(test.op)) {
    test.b = static_cast<uint32_t>(e.nodes.size());
    e.nodes.push_back(ex::MakeStep(Op::kConstant, 0, 0));
  } else if (test.op == Op::kIn) {
    test.c = static_cast<uint32_t>(literals.size());
  }
  e.nodes.push_back(test);
  e.literals = std::move(literals);
  return e;
}

base::StatusOr<ex::ExprProgram> TypeCondition(const OutputProperties& rows,
                                              const Expr& condition,
                                              std::vector<PlannedParam>* values,
                                              StringPool* pool) {
  ex::ExprProgram program;
  Typer typer(rows, &program, values, pool);
  RETURN_IF_ERROR(typer.RunCondition(condition));
  return program;
}

void SerializeExpr(PlanCodec& c, Expr* e) {
  // A step has padding, so its fields are copied one at a time.
  e->nodes.resize(c.Count(e->nodes.size()));
  for (ex::ExprStep& node : e->nodes) {
    c.Pod(&node.op);
    c.Pod(&node.a);
    c.Pod(&node.b);
    c.Pod(&node.c);
    if (node.op == Op::kCall) {
      c.OneOf(ex::ScalarFunctions(), &node.function);
    }
  }
  e->literals.resize(c.Count(e->literals.size()));
  for (Literal& literal : e->literals) {
    SerializeLiteral(c, &literal);
  }
}

}  // namespace perfetto::trace_processor::pipeline
