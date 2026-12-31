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

#include "src/trace_processor/perfetto_sql/pipesql/expressions.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/regex.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_macros.h"
#include "perfetto/ext/base/status_or.h"
#include "perfetto/ext/base/string_utils.h"
#include "perfetto/ext/base/string_view.h"
#include "src/perfetto_sql/syntaqlite/syntaqlite_perfetto.h"
#include "src/trace_processor/core/exec/aggregate_function.h"
#include "src/trace_processor/core/exec/expression.h"
#include "src/trace_processor/core/exec/functions.h"
#include "src/trace_processor/perfetto_sql/pipeline/literal.h"
#include "src/trace_processor/perfetto_sql/pipesql/stages.h"

namespace perfetto::trace_processor::pipesql {
namespace {

namespace ex = core::exec;
using Op = ex::ExprStep::Op;
using pipeline::ColumnId;
using pipeline::Literal;

// Deeper expressions are refused so recursion cannot overflow the stack.
constexpr uint32_t kMaxDepth = 256;

struct Draft {
  std::vector<ex::ExprStep> nodes;
  std::vector<Literal> literals;
};

// Reads an integer literal's text, negated if `negate`, as SQLite does: hex is
// the bits of a 64-bit integer and must fit them, and a decimal past the
// int64 range is a double. Null if the text is not a number which fits.
std::optional<Literal> IntegerLiteral(std::string_view text, bool negate) {
  constexpr auto kMin = std::numeric_limits<int64_t>::min();
  bool hex = text.size() > 2 &&
             (base::StartsWith(text, "0x") || base::StartsWith(text, "0X"));
  std::optional<uint64_t> value = base::StringViewToNumber<uint64_t>(
      base::StringView(text).substr(hex ? 2 : 0), hex ? 16 : 10);
  if (hex) {
    if (!value) {
      return std::nullopt;
    }
    auto bits = static_cast<int64_t>(*value);
    if (negate && bits == kMin) {
      return std::nullopt;
    }
    return Literal::Int64(negate ? -bits : bits);
  }
  if (value && *value <= uint64_t{std::numeric_limits<int64_t>::max()}) {
    auto v = static_cast<int64_t>(*value);
    return Literal::Int64(negate ? -v : v);
  }
  if (value && negate && *value == uint64_t{1} << 63) {
    return Literal::Int64(kMin);
  }
  std::optional<double> d = base::StringToDouble(std::string(text));
  if (!d) {
    return std::nullopt;
  }
  return Literal::Double(negate ? -*d : *d);
}

std::string StringLiteralText(std::string_view source) {
  PERFETTO_CHECK(source.size() >= 2 && source.front() == '\'' &&
                 source.back() == '\'');
  return base::ReplaceAll(std::string(source.substr(1, source.size() - 2)),
                          "''", "'");
}

uint32_t Push(Draft* e, ex::ExprStep node) {
  e->nodes.push_back(node);
  return static_cast<uint32_t>(e->nodes.size() - 1);
}

uint32_t PushConstant(Draft* e, Literal literal) {
  ex::ExprStep node =
      ex::MakeStep(Op::kConstant, static_cast<uint32_t>(e->literals.size()), 0);
  e->literals.push_back(literal);
  return Push(e, node);
}

std::optional<Op> BinaryOp(SyntaqliteBinaryOp op) {
  switch (static_cast<int>(op)) {
    case SYNTAQLITE_BINARY_OP_PLUS:
      return Op::kAdd;
    case SYNTAQLITE_BINARY_OP_MINUS:
      return Op::kSub;
    case SYNTAQLITE_BINARY_OP_STAR:
      return Op::kMul;
    case SYNTAQLITE_BINARY_OP_SLASH:
      return Op::kDiv;
    case SYNTAQLITE_BINARY_OP_REM:
      return Op::kMod;
    case SYNTAQLITE_BINARY_OP_EQ:
    case SYNTAQLITE_BINARY_OP_EQ_DOUBLE:
      return Op::kEq;
    case SYNTAQLITE_BINARY_OP_NE:
    case SYNTAQLITE_BINARY_OP_NE_ANGLE:
      return Op::kNe;
    case SYNTAQLITE_BINARY_OP_LT:
      return Op::kLt;
    case SYNTAQLITE_BINARY_OP_LE:
      return Op::kLe;
    case SYNTAQLITE_BINARY_OP_GT:
      return Op::kGt;
    case SYNTAQLITE_BINARY_OP_GE:
      return Op::kGe;
    case SYNTAQLITE_BINARY_OP_AND:
      return Op::kAnd;
    case SYNTAQLITE_BINARY_OP_OR:
      return Op::kOr;
    default:
      return std::nullopt;
  }
}

base::Status TranslateExprNode(Translator* t,
                               uint32_t at,
                               uint32_t depth,
                               Draft* e);

// Translates an operand of an expression at `depth`. Returns its node.
base::StatusOr<uint32_t> TranslateOperand(Translator* t,
                                          uint32_t at,
                                          uint32_t depth,
                                          Draft* e) {
  RETURN_IF_ERROR(TranslateExprNode(t, at, depth + 1, e));
  return static_cast<uint32_t>(e->nodes.size() - 1);
}

// A column read, unless `copy`, else a column computed in a stage of its own.
base::StatusOr<ColumnId> ColumnFor(Translator* t,
                                   uint32_t expr,
                                   pipeline::NameId name,
                                   bool copy) {
  if (!copy && IsColumnRef(t, expr)) {
    return t->ResolveColumnExpr(expr);
  }
  pipeline::Expr e;
  RETURN_IF_ERROR(TranslateExpr(t, expr, &e));
  base::StatusOr<pipeline::PlanType> type = t->builder().CheckExprType(e);
  if (!type.ok()) {
    return t->Expected(expr, type.status().message());
  }
  auto computed = t->builder().Compute(t->root(), {{name, *type, e}});
  t->SetRoot(computed.relation);
  return computed.columns[0];
}

// The rows an OVER reads, and their order.
struct WindowRows {
  std::vector<ColumnId> partition;
  std::vector<pipeline::SortKey> order;
};

base::StatusOr<WindowRows> TranslateWindowRows(
    Translator* t,
    const SyntaqliteWindowDef* over) {
  SyntaqliteParser* p = t->parser();
  WindowRows rows;
  if (syntaqlite_node_is_present(over->partition_by)) {
    const auto* keys = Node<SyntaqliteExprList>(p, over->partition_by);
    for (uint32_t i = 0; i < keys->count; ++i) {
      ASSIGN_OR_RETURN(ColumnId key,
                       t->ResolveColumnExpr(syntaqlite_list_child_id(keys, i)));
      rows.partition.push_back(key);
    }
  }
  if (syntaqlite_node_is_present(over->orderby)) {
    const auto* terms = Node<SyntaqliteOrderByList>(p, over->orderby);
    for (uint32_t i = 0; i < terms->count; ++i) {
      uint32_t id = syntaqlite_list_child_id(terms, i);
      const auto* term = Node<SyntaqliteOrderingTerm>(p, id);
      if (term->nulls_order != SYNTAQLITE_NULLS_ORDER_NONE) {
        return t->Unsupported(id, "NULLS FIRST or LAST");
      }
      ASSIGN_OR_RETURN(ColumnId key, t->ResolveColumnExpr(term->expr));
      rows.order.push_back(
          {key, term->sort_order == SYNTAQLITE_SORT_ORDER_DESC});
    }
  }
  return rows;
}

// Reads the column a window stage added.
void PushWindow(Translator* t,
                const pipeline::Builder::RelationWithColumns& window,
                Draft* e) {
  t->SetRoot(window.relation);
  Push(e, ex::MakeStep(Op::kColumn, window.columns[0], 0));
}

uint32_t PushNot(Draft* e, uint32_t a) {
  return Push(e, ex::MakeStep(Op::kNot, a, 0));
}

uint32_t PushNull(Draft* e) {
  return Push(e, ex::MakeStep(Op::kNull, 0, 0));
}

// Reads a number or string token, negated if `negate`.
base::StatusOr<Literal> ReadLiteral(Translator* t,
                                    uint32_t at,
                                    const SyntaqliteLiteral& literal,
                                    bool negate) {
  std::string text = SpanText(t->parser(), literal.source);
  switch (static_cast<int>(literal.literal_type)) {
    case SYNTAQLITE_LITERAL_TYPE_INTEGER: {
      std::optional<Literal> value = IntegerLiteral(text, negate);
      if (!value) {
        return t->Unsupported(at, "a number which does not fit an integer");
      }
      return *value;
    }
    case SYNTAQLITE_LITERAL_TYPE_FLOAT: {
      std::optional<double> value = base::StringToDouble(text);
      if (!value) {
        return t->Unsupported(at, "a malformed number");
      }
      return Literal::Double(negate ? -*value : *value);
    }
    case SYNTAQLITE_LITERAL_TYPE_STRING:
      return t->builder().StringLiteral(StringLiteralText(text));
    default:
      return t->Unsupported(at, "a literal other than a number or string");
  }
}

// Translates an expression which must be one constant. No value is NULL.
// `?` is numbered by where it is in the statement, which the pipeline's text,
// taken out of it, would change, so only named parameters are read.
base::StatusOr<Literal> ReadParam(Translator* t,
                                  uint32_t at,
                                  const SyntaqliteVariable& variable) {
  std::string param = SpanText(t->parser(), variable.source);
  if (param == "?") {
    return t->Expected(at, "a named parameter, like $name");
  }
  const pipeline::PipelineParam* bound = t->Param(param);
  if (!bound) {
    return t->SourceForNode(at).AddTraceback(
        0, base::ErrStatus("%s is not bound: a pipeline can only read the "
                           "arguments of the function it is in",
                           param.c_str()));
  }
  if (!bound->type) {
    return t->Expected(at, "an argument of type INT, BOOL, DOUBLE or STRING");
  }
  return Literal::Bound(t->ParamIndex(bound), *bound->type);
}

base::StatusOr<std::optional<Literal>> TranslateConstant(Translator* t,
                                                         uint32_t at,
                                                         uint32_t depth) {
  Draft draft;
  RETURN_IF_ERROR(TranslateExprNode(t, at, depth, &draft));
  if (draft.nodes.size() == 1 && draft.nodes[0].op == Op::kNull) {
    return std::optional<Literal>();
  }
  if (draft.nodes.size() == 1 && draft.nodes[0].op == Op::kConstant) {
    return std::optional<Literal>(draft.literals[0]);
  }
  return t->Unsupported(at, "a value other than a literal");
}

// Returns true for IS NULL, false for IS NOT NULL; rejects other IS forms.
base::StatusOr<bool> TranslateIsNull(Translator* t,
                                     uint32_t expr,
                                     const SyntaqliteIsExpr& node,
                                     uint32_t depth) {
  switch (static_cast<int>(node.op)) {
    case SYNTAQLITE_IS_OP_IS_NULL:
      return true;
    case SYNTAQLITE_IS_OP_NOT_NULL:
    case SYNTAQLITE_IS_OP_NOT_NULL_SPACED:
      return false;
    case SYNTAQLITE_IS_OP_IS:
    case SYNTAQLITE_IS_OP_IS_NOT: {
      base::StatusOr<std::optional<Literal>> right =
          TranslateConstant(t, node.right, depth + 1);
      if (!right.ok() || *right) {
        return t->Unsupported(expr, "IS other than IS [NOT] NULL");
      }
      return node.op == SYNTAQLITE_IS_OP_IS;
    }
    default:
      return t->Unsupported(expr, "IS other than IS [NOT] NULL");
  }
}

// `a IN (...)`, a list of literals. With a NULL too, it is never false, as in
// SQL: null where it is not true. A parameter in the list is an equality ORed
// with the rest, which is the same in SQL's three-valued logic.
base::Status TranslateIn(Translator* t,
                         uint32_t at,
                         const SyntaqliteInExpr& n,
                         uint32_t depth,
                         Draft* e) {
  const auto* source = syntaqlite_node_is_present(n.source)
                           ? Node<SyntaqliteNode>(t->parser(), n.source)
                           : nullptr;
  if (source && (n.bare_source || source->tag != SYNTAQLITE_NODE_EXPR_LIST)) {
    return t->Unsupported(at, "IN other than a list of literals");
  }
  if (!source || source->expr_list.count == 0) {
    // An empty list, which no value is in, not even NULL. The operand still has
    // to be valid.
    Draft unused;
    RETURN_IF_ERROR(TranslateExprNode(t, n.operand, depth + 1, &unused));
    PushConstant(e, Literal::Int64(n.negated));
    return base::OkStatus();
  }
  const SyntaqliteExprList& list = source->expr_list;
  ASSIGN_OR_RETURN(uint32_t operand, TranslateOperand(t, n.operand, depth, e));
  std::vector<Literal> constants;
  std::vector<Literal> params;
  bool nulls = false;
  for (uint32_t i = 0; i < list.count; ++i) {
    ASSIGN_OR_RETURN(std::optional<Literal> literal,
                     TranslateConstant(t, list.children[i], depth + 1));
    if (!literal) {
      nulls = true;
      continue;
    }
    (literal->is_given() ? params : constants).push_back(*literal);
  }
  std::optional<uint32_t> tested;
  auto either = [e, &tested](uint32_t test) {
    tested = tested ? Push(e, ex::MakeStep(Op::kOr, *tested, test)) : test;
  };
  if (!constants.empty()) {
    ex::ExprStep in = ex::MakeStep(Op::kIn, operand,
                                   static_cast<uint32_t>(e->literals.size()));
    in.c = static_cast<uint32_t>(constants.size());
    e->literals.insert(e->literals.end(), constants.begin(), constants.end());
    either(Push(e, in));
  }
  for (const Literal& param : params) {
    either(Push(e, ex::MakeStep(Op::kEq, operand, PushConstant(e, param))));
  }
  // NULL, whatever the operand is, when nothing else is in the list.
  if (nulls || !tested) {
    either(PushNull(e));
  }
  if (n.negated) {
    PushNot(e, *tested);
  }
  return base::OkStatus();
}

// `NAME(arguments...) OVER (...)` for a window function, with arguments as it
// declares them, or an aggregate, read from a stage of its own.
base::Status TranslateWindowCall(Translator* t,
                                 uint32_t at,
                                 const SyntaqliteFunctionCall& n,
                                 Draft* e) {
  SyntaqliteParser* p = t->parser();
  std::string name = base::ToUpper(SpanText(p, n.func_name));
  const auto* over = Node<SyntaqliteWindowDef>(p, n.over_clause);
  if (!t->window_functions_allowed()) {
    return t->Unsupported(at, "a window function outside SELECT and EXTEND");
  }
  const ex::WindowFunction* function =
      ex::FindFunction(ex::WindowFunctions(), name);
  // Every aggregate has a form which reads a column.
  bool aggregate = !function && ex::FindAggregateFunction(
                                    name, /*reads_columns=*/true) != nullptr;
  if (!function && !aggregate) {
    return t->Unsupported(at, "window function " + name);
  }
  if (IsSpanPresent(over->ref_window_name) ||
      IsSpanPresent(over->base_window_name)) {
    return t->Unsupported(n.over_clause, "a named window");
  }
  if (syntaqlite_node_is_present(over->frame)) {
    return t->Unsupported(over->frame, "a window frame");
  }
  pipeline::NameId value = t->Name(base::ToLower(name));
  if (aggregate) {
    ASSIGN_OR_RETURN(pipeline::Builder::AggregateItem item,
                     t->TranslateAggregateCall(at, n, value));
    ASSIGN_OR_RETURN(WindowRows rows, TranslateWindowRows(t, over));
    ASSIGN_OR_RETURN(
        auto window,
        t->builder().WindowAggregate(t->root(), rows.partition, rows.order,
                                     {&item, &item + 1}));
    PushWindow(t, window, e);
    return base::OkStatus();
  }
  const ex::FunctionArguments& takes = function->arguments();
  ASSIGN_OR_RETURN(base::Span<const uint32_t> args,
                   CallArguments(t, at, n, name, takes));
  std::optional<Literal> constant;
  std::vector<uint32_t> values;
  for (uint32_t i = 0; i < args.size(); ++i) {
    if (i == takes.constant) {
      ASSIGN_OR_RETURN(constant, TranslateLiteral(t, args[i]));
    } else {
      values.push_back(args[i]);
    }
  }
  // A default is converted to a type in common with the value, so both copy.
  bool copy = values.size() > 1;
  ex::WindowCall item;
  item.function = function;
  ASSIGN_OR_RETURN(item.column, ColumnFor(t, values[0], value, copy));
  if (copy) {
    ASSIGN_OR_RETURN(item.default_column,
                     ColumnFor(t, values[1], t->Name("default"), copy));
  }
  ASSIGN_OR_RETURN(WindowRows rows, TranslateWindowRows(t, over));
  ASSIGN_OR_RETURN(auto window,
                   t->builder().Window(t->root(), rows.partition, rows.order,
                                       value, item, constant));
  PushWindow(t, window, e);
  return base::OkStatus();
}

base::Status TranslateFunction(Translator* t,
                               uint32_t at,
                               const SyntaqliteFunctionCall& n,
                               uint32_t depth,
                               Draft* e) {
  if (syntaqlite_node_is_present(n.over_clause)) {
    return TranslateWindowCall(t, at, n, e);
  }
  std::string name = base::ToUpper(SpanText(t->parser(), n.func_name));
  const auto* builtin = ex::FindFunction(BuiltinFunctions(), name);
  const auto* scalar = ex::FindFunction(ex::ScalarFunctions(), name);
  if (!builtin && !scalar) {
    return t->Unsupported(at, "calling this function");
  }
  ASSIGN_OR_RETURN(
      base::Span<const uint32_t> args,
      CallArguments(t, at, n, name,
                    builtin ? builtin->arguments() : scalar->arguments()));
  std::vector<uint32_t> values;
  for (uint32_t arg : args) {
    ASSIGN_OR_RETURN(uint32_t value, TranslateOperand(t, arg, depth, e));
    values.push_back(value);
  }
  if (builtin) {
    builtin->Expand(values, &e->nodes);
    return base::OkStatus();
  }
  // A kCall reads its kArguments from consecutive steps.
  auto first = static_cast<uint32_t>(e->nodes.size());
  for (uint32_t value : values) {
    Push(e, ex::MakeStep(Op::kArgument, value, 0));
  }
  ex::ExprStep call =
      ex::MakeStep(Op::kCall, first, static_cast<uint32_t>(values.size()));
  call.function = scalar;
  Push(e, call);
  return base::OkStatus();
}

// CASE [subject] WHEN ... THEN ... [ELSE ...] END. With a subject, each WHEN
// compares it with its value.
base::Status TranslateCase(Translator* t,
                           const SyntaqliteCaseExpr& n,
                           uint32_t depth,
                           Draft* e) {
  std::optional<uint32_t> subject;
  if (syntaqlite_node_is_present(n.operand)) {
    ASSIGN_OR_RETURN(subject, TranslateOperand(t, n.operand, depth, e));
  }
  const auto& whens =
      Node<SyntaqliteNode>(t->parser(), n.whens)->case_when_list;
  std::vector<CaseBranch> branches;
  for (uint32_t i = 0; i < whens.count; ++i) {
    const auto& when =
        Node<SyntaqliteNode>(t->parser(), whens.children[i])->case_when;
    ASSIGN_OR_RETURN(uint32_t condition,
                     TranslateOperand(t, when.when_expr, depth, e));
    if (subject) {
      condition = Push(e, ex::MakeStep(Op::kEq, *subject, condition));
    }
    ASSIGN_OR_RETURN(uint32_t value,
                     TranslateOperand(t, when.then_expr, depth, e));
    branches.push_back({condition, value});
  }
  uint32_t otherwise;
  if (syntaqlite_node_is_present(n.else_expr)) {
    ASSIGN_OR_RETURN(otherwise, TranslateOperand(t, n.else_expr, depth, e));
  } else {
    otherwise = PushNull(e);
  }
  AddCase(branches, otherwise, &e->nodes);
  return base::OkStatus();
}

// TRUE or FALSE, which parse as a column's name. None for a column.
std::optional<bool> BoolConstant(Translator* t,
                                 const SyntaqliteColumnRef& ref) {
  if (IsSpanPresent(ref.table) || IsSpanPresent(ref.schema)) {
    return std::nullopt;
  }
  std::string word = base::ToLower(SpanText(t->parser(), ref.column));
  if (word == "true") {
    return true;
  }
  if (word == "false") {
    return false;
  }
  return std::nullopt;
}

base::Status TranslateExprNode(Translator* t,
                               uint32_t at,
                               uint32_t depth,
                               Draft* e) {
  if (depth > kMaxDepth) {
    return t->Unsupported(at, "an expression this deeply nested");
  }
  const auto* node = Node<SyntaqliteNode>(t->parser(), at);
  switch (static_cast<int>(node->tag)) {
    case SYNTAQLITE_NODE_COLUMN_REF: {
      // TRUE and FALSE are 1 and 0, as comparisons make them.
      if (std::optional<bool> value = BoolConstant(t, node->column_ref)) {
        PushConstant(e, Literal::Int64(*value));
        return base::OkStatus();
      }
      ASSIGN_OR_RETURN(ColumnId column, t->ResolveColumnExpr(at));
      Push(e, ex::MakeStep(Op::kColumn, column, 0));
      return base::OkStatus();
    }
    // A parameter's value is put in the plan before it runs.
    case SYNTAQLITE_NODE_VARIABLE: {
      ASSIGN_OR_RETURN(Literal literal, ReadParam(t, at, node->variable));
      PushConstant(e, literal);
      return base::OkStatus();
    }
    case SYNTAQLITE_NODE_LITERAL: {
      if (node->literal.literal_type == SYNTAQLITE_LITERAL_TYPE_NULL) {
        PushNull(e);
        return base::OkStatus();
      }
      ASSIGN_OR_RETURN(Literal literal,
                       ReadLiteral(t, at, node->literal, /*negate=*/false));
      PushConstant(e, literal);
      return base::OkStatus();
    }
    case SYNTAQLITE_NODE_PAREN_EXPR:
      return TranslateExprNode(t, node->paren_expr.expr, depth + 1, e);
    case SYNTAQLITE_NODE_UNARY_EXPR: {
      const SyntaqliteUnaryExpr& n = node->unary_expr;
      if (n.op == SYNTAQLITE_UNARY_OP_NOT) {
        ASSIGN_OR_RETURN(uint32_t operand,
                         TranslateOperand(t, n.operand, depth, e));
        PushNot(e, operand);
        return base::OkStatus();
      }
      if (n.op != SYNTAQLITE_UNARY_OP_PLUS &&
          n.op != SYNTAQLITE_UNARY_OP_MINUS) {
        return t->Unsupported(at, "this operator");
      }
      const auto* operand = Node<SyntaqliteNode>(t->parser(), n.operand);
      if (n.op == SYNTAQLITE_UNARY_OP_MINUS &&
          operand->tag == SYNTAQLITE_NODE_LITERAL &&
          (operand->literal.literal_type == SYNTAQLITE_LITERAL_TYPE_INTEGER ||
           operand->literal.literal_type == SYNTAQLITE_LITERAL_TYPE_FLOAT)) {
        // Read as one literal: -9223372036854775808 only fits with its sign.
        ASSIGN_OR_RETURN(Literal literal,
                         ReadLiteral(t, at, operand->literal, /*negate=*/true));
        PushConstant(e, literal);
        return base::OkStatus();
      }
      ASSIGN_OR_RETURN(uint32_t x, TranslateOperand(t, n.operand, depth, e));
      if (n.op == SYNTAQLITE_UNARY_OP_PLUS) {
        return base::OkStatus();
      }
      // As in SQLite, -x is x * -1 (overflows only at INT64_MIN, -0.0 kept).
      Push(e, ex::MakeStep(Op::kMul, x, PushConstant(e, Literal::Int64(-1))));
      return base::OkStatus();
    }
    case SYNTAQLITE_NODE_LIKE_EXPR: {
      const SyntaqliteLikeExpr& n = node->like_expr;
      bool glob = n.keyword == SYNTAQLITE_LIKE_KEYWORD_GLOB;
      if (!glob && n.keyword != SYNTAQLITE_LIKE_KEYWORD_REGEXP) {
        return t->Unsupported(at, "this operator");
      }
      ASSIGN_OR_RETURN(uint32_t operand,
                       TranslateOperand(t, n.operand, depth, e));
      ASSIGN_OR_RETURN(std::optional<Literal> pattern,
                       TranslateConstant(t, n.pattern, depth + 1));
      if (!pattern || (!pattern->is_string() && !pattern->is_bound())) {
        return t->Expected(n.pattern, glob ? "a string as the pattern of GLOB"
                                           : "a string as the pattern of "
                                             "REGEXP");
      }
      if (!glob && pattern->is_string()) {
        // As SQLite does, an invalid pattern fails before any row is read.
        base::StatusOr<base::Regex> regex = base::Regex::Create(pattern->text);
        if (!regex.ok()) {
          return t->Expected(n.pattern,
                             std::string("a regular expression which "
                                         "compiles: ") +
                                 regex.status().c_message());
        }
      }
      auto index = static_cast<uint32_t>(e->literals.size());
      e->literals.push_back(*pattern);
      uint32_t match =
          Push(e, ex::MakeStep(glob ? Op::kGlob : Op::kRegexp, operand, index));
      if (n.negated) {
        PushNot(e, match);
      }
      return base::OkStatus();
    }
    case SYNTAQLITE_NODE_IS_EXPR: {
      const SyntaqliteIsExpr& n = node->is_expr;
      ASSIGN_OR_RETURN(bool null, TranslateIsNull(t, at, n, depth));
      ASSIGN_OR_RETURN(uint32_t operand, TranslateOperand(t, n.left, depth, e));
      Push(e, ex::MakeStep(null ? Op::kIsNull : Op::kIsNotNull, operand, 0));
      return base::OkStatus();
    }
    case SYNTAQLITE_NODE_BINARY_EXPR: {
      const SyntaqliteBinaryExpr& n = node->binary_expr;
      std::optional<Op> op = BinaryOp(n.op);
      if (!op) {
        return t->Unsupported(at, "this operator");
      }
      ASSIGN_OR_RETURN(uint32_t a, TranslateOperand(t, n.left, depth, e));
      ASSIGN_OR_RETURN(uint32_t b, TranslateOperand(t, n.right, depth, e));
      Push(e, ex::MakeStep(*op, a, b));
      return base::OkStatus();
    }
    case SYNTAQLITE_NODE_IN_EXPR:
      return TranslateIn(t, at, node->in_expr, depth, e);
    case SYNTAQLITE_NODE_BETWEEN_EXPR: {
      // `x >= low AND x <= high`, reading x once.
      const SyntaqliteBetweenExpr& n = node->between_expr;
      ASSIGN_OR_RETURN(uint32_t x, TranslateOperand(t, n.operand, depth, e));
      ASSIGN_OR_RETURN(uint32_t low, TranslateOperand(t, n.low, depth, e));
      uint32_t above = Push(e, ex::MakeStep(Op::kGe, x, low));
      ASSIGN_OR_RETURN(uint32_t high, TranslateOperand(t, n.high, depth, e));
      uint32_t below = Push(e, ex::MakeStep(Op::kLe, x, high));
      uint32_t both = Push(e, ex::MakeStep(Op::kAnd, above, below));
      if (n.negated) {
        PushNot(e, both);
      }
      return base::OkStatus();
    }
    case SYNTAQLITE_NODE_FUNCTION_CALL:
      return TranslateFunction(t, at, node->function_call, depth, e);
    case SYNTAQLITE_NODE_CASE_EXPR:
      return TranslateCase(t, node->case_expr, depth, e);
    default:
      return t->Unsupported(at, "this expression");
  }
}

}  // namespace

base::StatusOr<int64_t> TranslateInt64Literal(Translator* t, uint32_t expr) {
  ASSIGN_OR_RETURN(std::optional<Literal> value, TranslateConstant(t, expr, 0));
  if (!value || !value->type.Is<core::Int64>()) {
    return t->Unsupported(expr, "a value other than an integer literal");
  }
  return value->int_value;
}

base::StatusOr<Literal> TranslateLiteral(Translator* t, uint32_t expr) {
  ASSIGN_OR_RETURN(std::optional<Literal> value, TranslateConstant(t, expr, 0));
  if (!value) {
    return t->Unsupported(expr, "NULL here");
  }
  return *value;
}

base::StatusOr<base::Span<const uint32_t>> CallArguments(
    Translator* t,
    uint32_t at,
    const SyntaqliteFunctionCall& call,
    const std::string& name,
    const ex::FunctionArguments& takes) {
  if (call.flags.bits.distinct) {
    return t->Unsupported(at, "DISTINCT");
  }
  if (syntaqlite_node_is_present(call.filter_clause)) {
    return t->Unsupported(call.filter_clause, "FILTER");
  }
  if (call.flags.bits.star != takes.star) {
    return t->Expected(at, takes.star ? name + "(*)"
                                      : name + " to have " + takes.ToString());
  }
  base::Span<const uint32_t> args;
  if (syntaqlite_node_is_present(call.args)) {
    const auto& list = Node<SyntaqliteNode>(t->parser(), call.args)->expr_list;
    args = {list.children, list.children + list.count};
  }
  if (!takes.Allows(static_cast<uint32_t>(args.size()))) {
    return t->Expected(at, name + " to have " + takes.ToString());
  }
  return args;
}

bool IsColumnRef(Translator* t, uint32_t expr) {
  const auto* node = Node<SyntaqliteNode>(t->parser(), expr);
  return node->tag == SYNTAQLITE_NODE_COLUMN_REF &&
         !BoolConstant(t, node->column_ref);
}

base::Status TranslateExpr(Translator* t, uint32_t expr, pipeline::Expr* out) {
  Draft draft;
  RETURN_IF_ERROR(TranslateExprNode(t, expr, 0, &draft));
  *out = t->builder().MakeExpr(draft.nodes, draft.literals);
  return base::OkStatus();
}

namespace {

using core::exec::ExprStep;

// IIF: a CASE of its condition and two values.
class Iif final : public BuiltinFunction {
 public:
  Iif() : BuiltinFunction("IIF", {3, 3, std::nullopt}) {}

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
      : BuiltinFunction(name, {2, max_arguments, std::nullopt}) {}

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

}  // namespace perfetto::trace_processor::pipesql
