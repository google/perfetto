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

#include "src/trace_processor/perfetto_sql/pipeline/operations/where.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/expression.h"
#include "src/trace_processor/core/exec/filter.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/perfetto_sql/pipeline/cost.h"
#include "src/trace_processor/perfetto_sql/pipeline/expression.h"
#include "src/trace_processor/perfetto_sql/pipeline/literal.h"
#include "src/trace_processor/perfetto_sql/pipeline/logical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/operations/scan.h"
#include "src/trace_processor/perfetto_sql/pipeline/physical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_serialization.h"

namespace perfetto::trace_processor::pipeline {
namespace ex = core::exec;
namespace {

// The value `p` compares with, if whoever runs the plan gives it: an external
// literal or a bound param.
const Literal* GivenOf(const WherePredicate& p, const Expr& e) {
  if (p.literal_count != 1 || !e.literals[p.first_literal].is_given()) {
    return nullptr;
  }
  return &e.literals[p.first_literal];
}

// The type a column of no known type is converted to, for Filter to read it:
// the type its literals have. Strings win, as SQL compares a number with a
// string by type. None for IS [NOT] NULL, which reads any column, or for a
// given value, which has none yet. GLOB and REGEXP match only strings,
// whatever is given.
std::optional<core::StorageType> TypeForLiterals(const WherePredicate& p,
                                                 const Expr& e) {
  if (p.op.IsAnyOf<core::NullOp>()) {
    return std::nullopt;
  }
  if (p.op.IsAnyOf<core::OnlyStringOp>()) {
    return core::String{};
  }
  if (GivenOf(p, e)) {
    return std::nullopt;
  }
  core::StorageType type = core::Int64{};
  for (const Literal& literal : LiteralsOf(p, e)) {
    if (literal.is_string()) {
      return core::String{};
    }
    if (literal.is_double()) {
      type = core::Double{};
    }
  }
  return type;
}

// The value `p` tests a column of storage `type` with: its literals, cast now
// unless they are a bound param.
PlannedParam PlanValue(const WherePredicate& p,
                       const Expr& e,
                       core::StorageType type,
                       const StringPool& pool) {
  base::Span<const Literal> literals = LiteralsOf(p, e);
  PlannedParam value;
  value.literals.assign(literals.begin(), literals.end());
  value.type = type;
  value.op = p.op;
  if (const Literal* given = GivenOf(p, e)) {
    value.state = given->is_bound() ? PlannedParam::State::kBound
                                    : PlannedParam::State::kExternal;
  } else {
    value.state = PlannedParam::State::kConstant;
    value.value =
        CastLiterals(p.op, value.literals.data(), p.literal_count, type, pool);
  }
  return value;
}

}  // namespace

constexpr OperationRegistration Where::kRegistration{8, &MakeOperation<Where>};

void Where::AddToPlan(LogicalPlan* plan, std::vector<Expr> conjuncts) {
  Where where;
  where.conjuncts_ = std::move(conjuncts);
  plan->AddNode(std::move(where), {plan->root()});
}

Where Where::Take(const std::function<bool(const Expr&)>& take) {
  Where taken;
  std::vector<Expr> kept;
  for (Expr& conjunct : conjuncts_) {
    (take(conjunct) ? taken.conjuncts_ : kept).push_back(std::move(conjunct));
  }
  conjuncts_ = std::move(kept);
  return taken;
}

void Where::Append(Where other) {
  for (Expr& conjunct : other.conjuncts_) {
    conjuncts_.push_back(std::move(conjunct));
  }
}

std::optional<uint32_t> Where::Prune(std::vector<bool>* needed) {
  for (const Expr& conjunct : conjuncts_) {
    MarkExprColumns(conjunct, needed);
  }
  return std::nullopt;
}

std::vector<ColumnId> Where::RejectedNulls() const {
  std::vector<ColumnId> out;
  for (const Expr& conjunct : conjuncts_) {
    for (ColumnId column : NullRejectingColumns(conjunct)) {
      out.push_back(column);
    }
  }
  return out;
}

InputNeeds Where::Needs(uint32_t) const {
  // Filter reads only columns of one type, but for IS [NOT] NULL. A column of
  // no known type carries a type per row, so it is converted to the literals'
  // type. GLOB and REGEXP match only strings.
  InputNeeds needs;
  for (const Expr& conjunct : conjuncts_) {
    std::optional<WherePredicate> p = MatchPredicate(conjunct);
    if (!p) {
      continue;
    }
    if (std::optional<core::StorageType> wanted =
            TypeForLiterals(*p, conjunct)) {
      needs.types_first.push_back(
          {p->column, *wanted, !p->op.IsAnyOf<core::OnlyStringOp>()});
    }
  }
  return needs;
}

OutputProperties Where::Derive(DeriveContext& c) const {
  OutputProperties out = c.input(0);
  out.DropRows();
  for (OutputProperties::ColumnStats& s : out.stats) {
    s.sequence = false;
  }
  std::vector<PlannedParam>& values = c.params();
  values.resize(conjuncts_.size());
  // Filter runs the predicates before the other conjuncts, so each is planned
  // for the rows left by those which run before it.
  std::vector<const Expr*> expressions;
  for (uint32_t i = 0; i < conjuncts_.size(); ++i) {
    const Expr& conjunct = conjuncts_[i];
    std::optional<WherePredicate> p = MatchPredicate(conjunct);
    if (!p) {
      values[i].state = PlannedParam::State::kNone;
      expressions.push_back(&conjunct);
      continue;
    }
    bool match_pool = out.ShouldMatchPool(*c.context().pool);
    out.ListRows();
    out.cost += out.ConditionCost(p->column, p->op);
    if (!p->op.IsAnyOf<core::NullOp>()) {
      out.DropNulls(p->column);
    }
    out.EstimateCondition(p->column, p->op, LiteralsOf(*p, conjunct));
    // A rewrite may have planned it already.
    if (values[i].state != PlannedParam::State::kUnplanned) {
      values[i].match_pool = match_pool;
      continue;
    }
    if (p->op.IsAnyOf<core::NullOp>()) {
      values[i].state = PlannedParam::State::kNone;
      continue;
    }
    std::optional<core::StorageType> type = out.TypeOf(p->column).storage();
    if (!type) {
      if (!GivenOf(*p, conjunct)) {
        continue;
      }
      // A column holding no values matches no comparison, whatever is given.
      if (!out.TypeOf(p->column).is_null()) {
        c.Fail(
            base::ErrStatus("WHERE: a given value needs a column of a known "
                            "type"));
        return out;
      }
      values[i].state = PlannedParam::State::kConstant;
      continue;
    }
    if (std::optional<std::string> mismatch =
            CheckLiteralTypes(p->op, LiteralsOf(*p, conjunct), *type)) {
      c.Fail(base::ErrStatus("WHERE: expected %s", mismatch->c_str()));
      return out;
    }
    values[i] = PlanValue(*p, conjunct, *type, *c.context().pool);
    values[i].match_pool = match_pool;
  }
  std::vector<ex::ExprProgram> programs;
  for (const Expr* expression : expressions) {
    base::StatusOr<ex::ExprProgram> program =
        TypeCondition(out, *expression, c.context().pool);
    if (!program.ok()) {
      c.Fail(
          base::ErrStatus("WHERE: expected %s", program.status().c_message()));
      return out;
    }
    programs.push_back(std::move(*program));
    out.ListRows();
    out.cost += cost::Linear(out.estimate ? out.estimate->estimated() : 0,
                             cost::kLinearFilterPerRow);
    if (out.estimate) {
      out.estimate->ApplyNonEqualityFilter();
    }
  }
  if (!programs.empty()) {
    c.SetPrograms(std::move(programs));
  }
  return out;
}

void Where::Rewrite(BoundPlan* bound,
                    PlanNodeId self,
                    const LoweringContext& context) const {
  LogicalPlan& plan = bound->plan;
  PlanNode& node = plan.nodes()[self];
  PlanNodeId scan_id = node.children()[0];
  PlanNode& below = plan.nodes()[scan_id];
  auto& where = node.Cast<Where>();
  const OutputProperties& input = bound->planned[scan_id].output;
  where.Take([&input](const Expr& conjunct) {
    std::optional<WherePredicate> p = MatchPredicate(conjunct);
    return p && input.KeepsEveryRow(p->column, p->op);
  });
  if (where.conjuncts_.empty()) {
    plan.Bypass(self);
    return;
  }
  if (!below.Is<Scan>() || below.Cast<Scan>().has_search()) {
    return;
  }
  auto& scan = below.Cast<Scan>();

  // A scan converts no column, so only predicates on columns of a known type,
  // read as the table stores them, have values to search with. They are what
  // these predicates test whether or not the scan answers them.
  std::vector<PlannedParam> values(where.conjuncts_.size());
  std::vector<WherePredicate> predicates;
  std::vector<uint32_t> predicate_indices;
  std::vector<Scan::Condition> conditions;
  for (uint32_t i = 0; i < where.conjuncts_.size(); ++i) {
    const Expr& conjunct = where.conjuncts_[i];
    std::optional<WherePredicate> p = MatchPredicate(conjunct);
    if (!p) {
      continue;
    }
    std::optional<core::StorageType> type =
        bound->planned[scan_id].output.TypeOf(p->column).storage();
    if (!type || p->op.IsAnyOf<core::NullOp>() ||
        (p->op.IsAnyOf<core::OnlyStringOp>() && !type->Is<core::String>()) ||
        CheckLiteralTypes(p->op, LiteralsOf(*p, conjunct), *type)) {
      continue;
    }
    values[i] = PlanValue(*p, conjunct, *type, *context.pool);
    predicates.push_back(*p);
    predicate_indices.push_back(i);
    conditions.push_back({p->column, p->op,
                          values[i].state == PlannedParam::State::kConstant
                              ? &values[i].value
                              : nullptr});
  }
  if (conditions.empty()) {
    return;
  }
  std::optional<Scan::SearchPlan> searched =
      scan.PlanSearch(conditions, *bound->bindings.dataframes[scan_id]);
  if (!searched) {
    bound->planned[self].params = std::move(values);
    return;
  }

  // The answered predicates move into the scan with their values.
  ScanSearch search;
  search.kind = searched->kind;
  search.index = searched->index;
  search.sorted = searched->sorted;
  std::vector<PlannedParam>& scan_values = bound->planned[scan_id].params;
  std::vector<bool> moved(where.conjuncts_.size(), false);
  for (uint32_t j : searched->answered) {
    uint32_t i = predicate_indices[j];
    moved[i] = true;
    search.predicates.push_back(predicates[j]);
    scan_values.push_back(std::move(values[i]));
  }
  scan.SetSearch(std::move(search));
  PlanNodeInputs(bound, scan_id, context);
  std::vector<Expr> kept;
  std::vector<PlannedParam> kept_values;
  for (uint32_t i = 0; i < where.conjuncts_.size(); ++i) {
    if (!moved[i]) {
      kept.push_back(std::move(where.conjuncts_[i]));
      kept_values.push_back(std::move(values[i]));
    }
  }
  where.conjuncts_ = std::move(kept);
  bound->planned[self].params = std::move(kept_values);
  if (where.conjuncts_.empty()) {
    plan.Bypass(self);
  }
}

void Where::Lower(Lowering* c, const PlanNode& node) const {
  c->LowerInput(node, 0);
  core::FlexVector<ex::Filter::Condition> conditions;
  for (uint32_t i = 0; i < conjuncts_.size(); ++i) {
    std::optional<WherePredicate> p = MatchPredicate(conjuncts_[i]);
    if (!p) {
      continue;
    }
    ex::Filter::Condition condition;
    condition.column = c->QueryPosition(p->column);
    condition.op = p->op;
    if (std::optional<uint32_t> value = c->TakeParam(node, i)) {
      condition.param = *value;
    }
    conditions.push_back(condition);
  }
  c->AddOperator(c->New<ex::Filter>(std::move(conditions), c->context().pool,
                                    c->QueryPrograms(node)));
}

const OperationRegistration& Where::registration() const {
  return kRegistration;
}

void Where::Serialize(PlanCodec& c) {
  conjuncts_.resize(c.Count(conjuncts_.size()));
  for (Expr& conjunct : conjuncts_) {
    SerializeExpr(c, &conjunct);
  }
}

}  // namespace perfetto::trace_processor::pipeline
