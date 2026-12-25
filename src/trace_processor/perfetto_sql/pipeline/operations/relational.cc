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

#include "src/trace_processor/perfetto_sql/pipeline/operations/relational.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/common/row_estimate.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/expression.h"
#include "src/trace_processor/core/exec/filter.h"
#include "src/trace_processor/core/exec/hash_aggregate.h"
#include "src/trace_processor/core/exec/limit.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/perfetto_sql/pipeline/cost.h"
#include "src/trace_processor/perfetto_sql/pipeline/expression.h"
#include "src/trace_processor/perfetto_sql/pipeline/literal.h"
#include "src/trace_processor/perfetto_sql/pipeline/logical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/operations/scan.h"
#include "src/trace_processor/perfetto_sql/pipeline/physical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_serialization.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_types.h"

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
    value.state = given->is_bound()
                      ? PlannedParam::State(PlannedParam::BoundParam{})
                      : PlannedParam::State(PlannedParam::ExternalParam{});
  } else {
    value.state = PlannedParam::ConstantParam{};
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
      values[i].state = PlannedParam::NoParam{};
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
    if (!values[i].state.Is<PlannedParam::UnplannedParam>()) {
      values[i].match_pool = match_pool;
      continue;
    }
    if (p->op.IsAnyOf<core::NullOp>()) {
      values[i].state = PlannedParam::NoParam{};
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
      values[i].state = PlannedParam::ConstantParam{};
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
    // A constant predicate that can never match yields 0 rows regardless of
    // the underlying Scannable implementation.
    if (values[i].state.Is<PlannedParam::ConstantParam>() &&
        values[i].value.validity ==
            core::filter::CastFilterValueResult::kNoneMatch) {
      ScanSearch search;
      search.empty = true;
      scan.SetSearch(std::move(search));
      PlanNodeInputs(bound, scan_id, context);
      plan.Bypass(self);
      return;
    }
    predicates.push_back(*p);
    predicate_indices.push_back(i);
    conditions.push_back({p->column, p->op});
  }
  if (conditions.empty()) {
    return;
  }
  std::optional<ex::SearchPlan> searched =
      scan.PlanSearch(conditions, *bound->bindings.tables[scan_id]);
  if (!searched) {
    bound->planned[self].params = std::move(values);
    return;
  }

  // Answered predicates move into the scan; pruning-only predicates are also
  // passed to the scan while remaining in post-scan Filter.
  ScanSearch search;
  std::vector<PlannedParam>& scan_values = bound->planned[scan_id].params;
  std::vector<bool> moved(where.conjuncts_.size(), false);
  for (const ex::SearchPlan::Step& step : searched->steps) {
    uint32_t j = step.condition_index;
    uint32_t i = predicate_indices[j];
    search.predicates.push_back(predicates[j]);
    if (step.pruning_only) {
      std::optional<core::StorageType> type =
          bound->planned[scan_id].output.TypeOf(predicates[j].column).storage();
      PERFETTO_DCHECK(type);
      scan_values.push_back(
          PlanValue(predicates[j], where.conjuncts_[i], *type, *context.pool));
    } else {
      moved[i] = true;
      scan_values.push_back(std::move(values[i]));
    }
  }
  search.plan = std::move(*searched);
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

namespace ex = core::exec;

constexpr OperationRegistration Compute::kRegistration{10,
                                                       &MakeOperation<Compute>};

std::optional<uint32_t> Compute::Prune(std::vector<bool>* needed) {
  items_.erase(
      std::remove_if(items_.begin(), items_.end(),
                     [&](const Item& item) { return !(*needed)[item.output]; }),
      items_.end());
  if (items_.empty()) {
    return 0;
  }
  for (const Item& item : items_) {
    MarkExprColumns(item.expr, needed);
  }
  return std::nullopt;
}

std::optional<uint32_t> Compute::MovesCondition(ColumnId column) const {
  for (const Item& item : items_) {
    if (item.output == column) {
      return std::nullopt;
    }
  }
  return 0;
}

OutputProperties Compute::Derive(DeriveContext& c) const {
  OutputProperties out = c.input(0);
  std::vector<ex::ExprProgram> programs;
  for (const Item& item : items_) {
    base::StatusOr<TypedExpr> typed =
        TypeExpr(c.input(0), item.expr, c.context().pool);
    if (!typed.ok()) {
      c.Fail(typed.status());
      return out;
    }
    programs.push_back(std::move(typed->program));
    OutputProperties::Column column = c.ColumnOf(item.output);
    column.type = typed->type;
    out.columns.push_back(std::move(column));
  }
  c.SetPrograms(std::move(programs));
  return out;
}

void Compute::Lower(Lowering* c, const PlanNode& node) const {
  c->LowerInput(node, 0);
  c->AddOperator(
      c->New<ex::Compute>(c->QueryPrograms(node), c->context().pool));
}

const OperationRegistration& Compute::registration() const {
  return kRegistration;
}

void Compute::Serialize(PlanCodec& c) {
  items_.resize(c.Count(items_.size()));
  for (Item& item : items_) {
    c.Pod(&item.output);
    SerializeExpr(c, &item.expr);
  }
}

constexpr OperationRegistration OrderBy::kRegistration{4,
                                                       &MakeOperation<OrderBy>};

void OrderBy::AddToPlan(LogicalPlan* plan, std::vector<SortKey> keys) {
  OrderBy order;
  order.keys_ = std::move(keys);
  plan->AddNode(std::move(order), {plan->root()});
}

std::optional<uint32_t> OrderBy::Prune(std::vector<bool>* needed) {
  for (const SortKey& key : keys_) {
    (*needed)[key.column] = true;
  }
  return std::nullopt;
}

InputNeeds OrderBy::Needs(uint32_t) const {
  InputNeeds needs;
  needs.stage = "ORDER BY";
  needs.arranged = OutputProperties::Arrangement{{}, keys_};
  return needs;
}

OutputProperties OrderBy::Derive(DeriveContext& c) const {
  return c.input(0);
}

void OrderBy::Lower(Lowering* c, const PlanNode& node) const {
  c->LowerInput(node, 0);
}

const OperationRegistration& OrderBy::registration() const {
  return kRegistration;
}

void OrderBy::Serialize(PlanCodec& c) {
  c.Vec(&keys_);
}

namespace ex = core::exec;
namespace {

// The rows a sort must output for a LIMIT of `count` after `offset`, if a sort
// can keep that many.
std::optional<uint32_t> SortKeep(int64_t count, int64_t offset) {
  uint64_t rows = static_cast<uint64_t>(count) +
                  static_cast<uint64_t>(std::max<int64_t>(offset, 0));
  if (rows > std::numeric_limits<uint32_t>::max()) {
    return std::nullopt;
  }
  return static_cast<uint32_t>(rows);
}

}  // namespace

constexpr OperationRegistration Limit::kRegistration{11, &MakeOperation<Limit>};

std::optional<uint32_t> Limit::Prune(std::vector<bool>*) {
  return std::nullopt;
}

OutputProperties Limit::Derive(DeriveContext& c) const {
  OutputProperties out = c.input(0);
  if (count_ >= 0 && out.open_sort) {
    // The sort just before only needs to output the rows read here.
    if (std::optional<uint32_t> keep = SortKeep(count_, offset_)) {
      c.LimitSort(*out.open_sort, *keep);
    }
  }
  out.DropRows();
  out.cost += cost::kLimit;
  if (out.estimate) {
    out.estimate->ApplyLimitOffset(
        count_ >= 0 ? static_cast<double>(count_)
                    : std::numeric_limits<double>::infinity(),
        static_cast<double>(std::max<int64_t>(offset_, 0)));
  }
  return out;
}

bool Limit::PassesEveryRow(const OutputProperties& input) const {
  return count_ >= 0 && offset_ <= 0 && input.estimate &&
         input.estimate->max() <= static_cast<double>(count_);
}

void Limit::Lower(Lowering* c, const PlanNode& node) const {
  c->LowerInput(node, 0);
  std::optional<uint64_t> count;
  if (count_ >= 0) {
    count = static_cast<uint64_t>(count_);
  }
  // A sort which outputs only the rows read here leaves nothing to drop.
  std::optional<uint32_t> sort_keep = c->QuerySortKeep();
  if (count && offset_ <= 0 && sort_keep && *sort_keep == *count) {
    return;
  }
  // Rows kept stay in their input order, so any known arrangement survives.
  c->AddOperator(c->New<ex::Limit>(
      count, static_cast<uint64_t>(std::max<int64_t>(offset_, 0))));
}

const OperationRegistration& Limit::registration() const {
  return kRegistration;
}

void Limit::Serialize(PlanCodec& c) {
  c.Pod(&count_);
  c.Pod(&offset_);
}

namespace ex = core::exec;
namespace {

// Batches count rows in uint32_t, so more than that many is as good as all.
uint32_t ClampToRows(int64_t value) {
  return static_cast<uint32_t>(
      std::clamp<int64_t>(value, 0, std::numeric_limits<uint32_t>::max()));
}

}  // namespace

constexpr OperationRegistration LimitPer::kRegistration{
    17, &MakeOperation<LimitPer>};

std::optional<uint32_t> LimitPer::Prune(std::vector<bool>* needed) {
  for (ColumnId column : columns_) {
    (*needed)[column] = true;
  }
  return std::nullopt;
}

// A condition on the columns keeps or drops whole groups.
std::optional<uint32_t> LimitPer::MovesCondition(ColumnId column) const {
  if (!Contains(columns_, column)) {
    return std::nullopt;
  }
  return 0;
}

OutputProperties LimitPer::Derive(DeriveContext& c) const {
  OutputProperties out = c.input(0);
  out.DropRows();
  return out;
}

void LimitPer::Lower(Lowering* c, const PlanNode& node) const {
  c->LowerInput(node, 0);
  core::FlexVector<uint32_t> positions;
  positions.reserve(columns_.size());
  for (ColumnId column : columns_) {
    positions.push_back(c->QueryPosition(column));
  }
  std::optional<uint32_t> count;
  if (count_ >= 0) {
    count = ClampToRows(count_);
  }
  // Rows kept stay in their input order, so any known arrangement survives.
  c->AddOperator(
      c->New<ex::LimitPer>(std::move(positions), count, ClampToRows(offset_)));
}

const OperationRegistration& LimitPer::registration() const {
  return kRegistration;
}

void LimitPer::Serialize(PlanCodec& c) {
  c.Vec(&columns_);
  c.Pod(&count_);
  c.Pod(&offset_);
}

namespace ex = core::exec;

constexpr OperationRegistration Distinct::kRegistration{
    7, &MakeOperation<Distinct>};

std::optional<uint32_t> Distinct::Prune(std::vector<bool>* needed) {
  for (ColumnId column : columns_) {
    (*needed)[column] = true;
  }
  return std::nullopt;
}

std::optional<uint32_t> Distinct::MovesCondition(ColumnId column) const {
  if (!Contains(columns_, column)) {
    return std::nullopt;
  }
  return 0;
}

OutputProperties Distinct::Derive(DeriveContext& c) const {
  OutputProperties out = c.input(0);
  out.DropRows();
  if (columns_.size() == 1 && !out.IsUnique(columns_[0])) {
    out.unique.push_back(columns_[0]);
  }
  out.ListRows();
  out.cost += cost::Linear(out.estimate ? out.estimate->estimated() : 0,
                           cost::kInOrDistinctPerRow) *
              static_cast<double>(std::max<size_t>(1, columns_.size()));
  out.estimate = c.input(0).EstimateGroups(columns_);
  return out;
}

void Distinct::Lower(Lowering* c, const PlanNode& node) const {
  c->LowerInput(node, 0);
  core::FlexVector<uint32_t> positions;
  positions.reserve(columns_.size());
  for (ColumnId column : columns_) {
    positions.push_back(c->QueryPosition(column));
  }
  // Rows kept stay in their input order, so any known arrangement survives.
  c->AddOperator(c->New<ex::Distinct>(std::move(positions)));
}

const OperationRegistration& Distinct::registration() const {
  return kRegistration;
}

void Distinct::Serialize(PlanCodec& c) {
  c.Vec(&columns_);
}

namespace ex = core::exec;

constexpr OperationRegistration AggregateStage::kRegistration{
    5, &MakeOperation<AggregateStage>};

std::optional<uint32_t> AggregateStage::Prune(std::vector<bool>* needed) {
  PruneAggregates(&aggregates_, needed);
  // Keys define the groups, so keep them even if nothing reads them.
  for (ColumnId key : keys_) {
    (*needed)[key] = true;
  }
  return std::nullopt;
}

std::optional<uint32_t> AggregateStage::MovesCondition(ColumnId column) const {
  if (!Contains(keys_, column)) {
    return std::nullopt;
  }
  return 0;
}

InputNeeds AggregateStage::Needs(uint32_t) const {
  InputNeeds needs;
  AddAggregateNeeds(aggregates_, &needs);
  needs.full_batches = true;
  return needs;
}

OutputProperties AggregateStage::Derive(DeriveContext& c) const {
  // The output has one row per group. Groups are output in the order first
  // seen, so if the input is sorted by the keys, the output is too.
  OutputProperties out;
  for (ColumnId key : keys_) {
    out.columns.push_back(c.ColumnOf(key));
  }
  AddAggregateColumns(aggregates_, c, &out);
  std::vector<SortKey> sorted = c.input(0).SortedBy(keys_);
  if (!sorted.empty()) {
    out.arrangements.push_back({{}, std::move(sorted)});
  }
  if (keys_.size() == 1) {
    out.unique.push_back(keys_[0]);
  }
  out.estimate = c.input(0).EstimateGroups(keys_);
  return out;
}

void AggregateStage::Lower(Lowering* c, const PlanNode& node) const {
  c->LowerInput(node, 0);
  ex::HashAggregateSpec spec;
  for (ColumnId key : keys_) {
    spec.key_columns.push_back(c->QueryPosition(key));
  }
  for (const Aggregate& agg : aggregates_) {
    spec.aggregates.push_back(LowerAggregate(c, agg));
  }
  c->AddOperator(c->New<ex::HashAggregate>(std::move(spec)));
}

const OperationRegistration& AggregateStage::registration() const {
  return kRegistration;
}

// Replaces `available` with the output columns.
void AggregateStage::Serialize(PlanCodec& c) {
  c.Vec(&keys_);
  SerializeAggregates(c, &aggregates_);
}

}  // namespace perfetto::trace_processor::pipeline
