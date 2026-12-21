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
#include "src/trace_processor/core/exec/window_function.h"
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

// A branch of a CASE: its condition, or ExprStep::kPresent to take the rows
// where its value is not null, and its value.
struct Branch {
  uint32_t condition;
  uint32_t value;
};

// The CASE of `branches`, else `otherwise`. Its kWhens come together, before
// it.
uint32_t PushCase(Draft* e,
                  base::Span<const Branch> branches,
                  uint32_t otherwise) {
  auto first = static_cast<uint32_t>(e->nodes.size());
  for (const Branch& branch : branches) {
    Push(e, ex::MakeStep(Op::kWhen, branch.condition, branch.value));
  }
  ex::ExprStep node =
      ex::MakeStep(Op::kCase, first, static_cast<uint32_t>(branches.size()));
  node.c = otherwise;
  return Push(e, node);
}

// `a IN (...)`, a list of literals. With a NULL too, it is never false, as in
// SQL: null where it is not true.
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
  ex::ExprStep in =
      ex::MakeStep(Op::kIn, operand, static_cast<uint32_t>(e->literals.size()));
  bool nulls = false;
  for (uint32_t i = 0; i < list.count; ++i) {
    ASSIGN_OR_RETURN(std::optional<Literal> literal,
                     TranslateConstant(t, list.children[i], depth + 1));
    if (!literal) {
      nulls = true;
      continue;
    }
    e->literals.push_back(*literal);
    ++in.c;
  }
  uint32_t tested;
  if (in.c == 0) {
    // NULL, whatever the operand is.
    tested = PushNull(e);
  } else {
    tested = Push(e, in);
    if (nulls) {
      tested = Push(e, ex::MakeStep(Op::kOr, tested, PushNull(e)));
    }
  }
  if (n.negated) {
    PushNot(e, tested);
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
  const ex::WindowFunction* function = ex::FindWindowFunction(name);
  // Every aggregate has a form which reads a column.
  bool aggregate = !function && ex::FindAggregateFunction(
                                    name, /*reads_columns=*/true) != nullptr;
  if (!function && !aggregate) {
    return t->Unsupported(at, "window function " + name);
  }
  if (syntaqlite_node_is_present(n.filter_clause)) {
    return t->Unsupported(n.filter_clause, "FILTER on a window function");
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
    ASSIGN_OR_RETURN(auto window,
                     t->builder().WindowAggregate(t->root(), rows.partition,
                                                  rows.order, item));
    PushWindow(t, window, e);
    return base::OkStatus();
  }
  const auto* args = syntaqlite_node_is_present(n.args)
                         ? Node<SyntaqliteExprList>(p, n.args)
                         : nullptr;
  base::Span<const ex::WindowArgument> arguments = function->arguments();
  uint32_t min = 1 + function->required_arguments();
  auto max = static_cast<uint32_t>(1 + arguments.size());
  if (n.flags.bits.distinct || !args || args->count < min ||
      args->count > max) {
    std::string counts = std::to_string(min);
    if (min != max) {
      counts += " to " + std::to_string(max);
    }
    return t->Expected(at, name + " with " + counts + " arguments");
  }
  ex::WindowCall item;
  item.function = function;
  // A default is converted to a type in common with the value, so both copy.
  bool copy = false;
  for (uint32_t i = 1; i < args->count; ++i) {
    copy = copy || arguments[i - 1] == ex::WindowArgument::kDefault;
  }
  ASSIGN_OR_RETURN(item.column, ColumnFor(t, syntaqlite_list_child_id(args, 0),
                                          value, copy));
  for (uint32_t i = 1; i < args->count; ++i) {
    uint32_t arg = syntaqlite_list_child_id(args, i);
    switch (arguments[i - 1]) {
      case ex::WindowArgument::kOffset: {
        base::StatusOr<int64_t> offset = TranslateInt64Literal(t, arg);
        if (!offset.ok() || *offset < 0 || *offset > UINT32_MAX) {
          return t->Expected(
              arg,
              "an offset which is an integer literal from 0 to 4294967295");
        }
        item.offset = static_cast<uint32_t>(*offset);
        break;
      }
      case ex::WindowArgument::kDefault: {
        ASSIGN_OR_RETURN(item.default_column,
                         ColumnFor(t, arg, t->Name("default"), copy));
        break;
      }
    }
  }
  ASSIGN_OR_RETURN(WindowRows rows, TranslateWindowRows(t, over));
  ASSIGN_OR_RETURN(auto window, t->builder().Window(t->root(), rows.partition,
                                                    rows.order, value, item));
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
  std::string name = base::ToLower(SpanText(t->parser(), n.func_name));
  bool iif = name == "iif";
  bool ifnull = name == "ifnull";
  if (!iif && !ifnull && name != "coalesce") {
    return t->Unsupported(at, "calling this function");
  }
  if (n.flags.bits.distinct || n.flags.bits.star ||
      syntaqlite_node_is_present(n.filter_clause) ||
      !syntaqlite_node_is_present(n.args)) {
    return t->Unsupported(at, "this form of " + name);
  }
  const auto& args = Node<SyntaqliteNode>(t->parser(), n.args)->expr_list;
  if (iif && args.count != 3) {
    return t->Expected(at, "iif to have 3 arguments");
  }
  if (ifnull && args.count != 2) {
    return t->Expected(at, "ifnull to have 2 arguments");
  }
  if (args.count < 2) {
    return t->Expected(at, "coalesce to have at least 2 arguments");
  }
  std::vector<uint32_t> values;
  for (uint32_t i = 0; i < args.count; ++i) {
    ASSIGN_OR_RETURN(uint32_t value,
                     TranslateOperand(t, args.children[i], depth, e));
    values.push_back(value);
  }
  // They choose between their arguments, so are CASEs, as in SQL: iif's
  // value after its condition, else the first argument which is not null.
  std::vector<Branch> branches;
  if (iif) {
    branches.push_back({values[0], values[1]});
  } else {
    for (uint32_t i = 0; i + 1 < args.count; ++i) {
      branches.push_back({ex::ExprStep::kPresent, values[i]});
    }
  }
  PushCase(e, branches, values.back());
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
  std::vector<Branch> branches;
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
  PushCase(e, branches, otherwise);
  return base::OkStatus();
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
      if (!IsColumnRef(t, at)) {
        std::string name =
            base::ToLower(SpanText(t->parser(), node->column_ref.column));
        PushConstant(e, Literal::Int64(name == "true"));
        return base::OkStatus();
      }
      ASSIGN_OR_RETURN(ColumnId column, t->ResolveColumnExpr(at));
      Push(e, ex::MakeStep(Op::kColumn, column, 0));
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
      if (!pattern || !pattern->is_string()) {
        return t->Expected(n.pattern, glob ? "a string as the pattern of GLOB"
                                           : "a string as the pattern of "
                                             "REGEXP");
      }
      if (!glob) {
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
  if (!value || value->type != Literal::Type::kInt64) {
    return t->Unsupported(expr, "a value other than an integer literal");
  }
  return value->int_value;
}

bool IsColumnRef(Translator* t, uint32_t expr) {
  const auto* node = Node<SyntaqliteNode>(t->parser(), expr);
  if (node->tag != SYNTAQLITE_NODE_COLUMN_REF) {
    return false;
  }
  const SyntaqliteColumnRef& ref = node->column_ref;
  if (IsSpanPresent(ref.table) || IsSpanPresent(ref.schema)) {
    return true;
  }
  std::string name = base::ToLower(SpanText(t->parser(), ref.column));
  return name != "true" && name != "false";
}

base::Status TranslateExpr(Translator* t, uint32_t expr, pipeline::Expr* out) {
  Draft draft;
  RETURN_IF_ERROR(TranslateExprNode(t, expr, 0, &draft));
  *out = t->builder().MakeExpr(draft.nodes, draft.literals);
  return base::OkStatus();
}

}  // namespace perfetto::trace_processor::pipesql
