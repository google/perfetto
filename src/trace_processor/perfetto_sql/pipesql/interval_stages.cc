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

#include "src/trace_processor/perfetto_sql/pipesql/stages.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/status_macros.h"
#include "perfetto/ext/base/status_or.h"
#include "src/perfetto_sql/syntaqlite/syntaqlite_perfetto.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/aggregate_function.h"
#include "src/trace_processor/core/exec/expression.h"
#include "src/trace_processor/perfetto_sql/pipeline/builder.h"
#include "src/trace_processor/perfetto_sql/pipeline/expression.h"
#include "src/trace_processor/perfetto_sql/pipesql/expressions.h"

namespace perfetto::trace_processor::pipesql {
namespace {

using pipeline::Builder;
using pipeline::ColumnId;
using pipeline::NamedColumn;
using pipeline::NameId;
using pipeline::PlanType;

std::optional<PlanType> FillGapsOutputType(const PlanType& input,
                                           const PlanType* background,
                                           bool bounds) {
  if (bounds) {
    return PlanType(core::Int64{});
  }
  return background ? pipeline::CommonType(input, *background) : input;
}

// The names of an intersection's PER list, each once, with their nodes. Each
// names a column of every source, so can't be qualified by one.
base::StatusOr<std::vector<std::pair<NameId, uint32_t>>> PerNames(
    Translator* t,
    uint32_t per) {
  std::vector<std::pair<NameId, uint32_t>> names;
  if (!syntaqlite_node_is_present(per)) {
    return names;
  }
  const auto* list = Node<SyntaqlitePerfettoPipeColumnList>(t->parser(), per);
  for (uint32_t i = 0; i < syntaqlite_list_count(list); ++i) {
    uint32_t col_id = syntaqlite_list_child_id(list, i);
    const auto* column =
        Node<SyntaqlitePerfettoPipeColumn>(t->parser(), col_id);
    if (IsSpanPresent(column->qualifier)) {
      return t->Expected(col_id,
                         "a PER column without an alias, as it is read from "
                         "every relation");
    }
    NameId name = t->Name(column->name);
    if (std::none_of(names.begin(), names.end(),
                     [&](const auto& n) { return t->Same(n.first, name); })) {
      names.emplace_back(name, col_id);
    }
  }
  return names;
}

}  // namespace

base::Status TranslateIntervalIntersect(Translator* t, uint32_t node) {
  t->SetOperation("INTERVAL INTERSECTION");
  const auto* n =
      Node<SyntaqlitePerfettoIntervalIntersection>(t->parser(), node);
  const auto* list =
      Node<SyntaqlitePerfettoPipeSourceList>(t->parser(), n->operands);
  uint32_t count = syntaqlite_list_count(list);
  if (count < 2) {
    return t->Expected(node, "at least two relations to intersect");
  }
  ASSIGN_OR_RETURN(auto per_columns, PerNames(t, n->per));

  NameId ts_name = t->Name("ts");
  NameId dur_name = t->Name("dur");

  std::vector<Builder::IntervalOperand> operands;
  struct OperandScope {
    NameId alias;
    uint32_t source_id;
    std::vector<NamedColumn> columns;
  };
  std::vector<OperandScope> scopes;
  for (uint32_t i = 0; i < count; i++) {
    uint32_t source_id = syntaqlite_list_child_id(list, i);
    const auto* source =
        Node<SyntaqlitePerfettoPipeSource>(t->parser(), source_id);
    std::optional<NameId> alias = SourceQualifier(t, *source);
    if (!alias) {
      return t->Expected(source_id,
                         "an alias for the relation, as in `(...) AS x`");
    }
    if (std::any_of(scopes.begin(), scopes.end(), [&](const OperandScope& s) {
          return t->Same(s.alias, *alias);
        })) {
      return t->Expected(source_id, "a different alias for each relation");
    }
    ASSIGN_OR_RETURN(Builder::ScanResult relation,
                     TranslateSourceRelation(t, source_id));
    std::optional<ColumnId> ts = t->FindColumn(relation.columns, ts_name);
    std::optional<ColumnId> dur = t->FindColumn(relation.columns, dur_name);
    if (!ts || !dur) {
      return t->Expected(source_id, t->Text(*alias) + " to have a " +
                                        (ts ? "dur" : "ts") + " column");
    }
    Builder::IntervalOperand operand;
    operand.relation = relation.relation;
    operand.ts = *ts;
    operand.dur = *dur;
    for (const auto& [name, col_id] : per_columns) {
      std::optional<ColumnId> key = t->FindColumn(relation.columns, name);
      if (!key) {
        return t->Expected(col_id, t->Text(*alias) + " to have a " +
                                       t->Text(name) + " column");
      }
      operand.keys.push_back(*key);
    }
    operand.carried.reserve(relation.columns.size());
    for (const NamedColumn& column : relation.columns) {
      operand.carried.push_back(column.id);
    }
    operands.push_back(std::move(operand));
    scopes.push_back({*alias, source_id, std::move(relation.columns)});
  }

  ASSIGN_OR_RETURN(auto built,
                   t->builder().IntervalIntersect(operands, ts_name, dur_name));
  t->SetRoot(built.relation);
  t->Append({ts_name, built.columns[0]}, node);
  t->Append({dur_name, built.columns[1]}, node);
  for (uint32_t i = 0; i < scopes.size(); ++i) {
    const OperandScope& s = scopes[i];
    const Builder::IntervalOperand& op = operands[i];
    size_t first = t->row().size();
    for (const NamedColumn& column : s.columns) {
      bool is_key = pipeline::Contains(op.keys, column.id);
      bool is_bound = column.id == op.ts || column.id == op.dur;
      t->Append(column, s.source_id,
                /*qualified_only=*/is_bound || (is_key && i != 0));
    }
    t->AddAlias(s.alias, first);
  }
  return base::OkStatus();
}

base::Status TranslateIntervalResample(Translator* t, uint32_t stage) {
  t->SetOperation("INTERVAL RESAMPLE");
  const auto* n = Node<SyntaqlitePerfettoIntervalResample>(t->parser(), stage);
  NameId ts = t->Name("ts");
  ASSIGN_OR_RETURN(ColumnId ts_col, t->Resolve(ts, stage));
  ASSIGN_OR_RETURN(ColumnId dur_col, t->Resolve(t->Name("dur"), stage));
  const auto* col = Node<SyntaqlitePerfettoPipeColumn>(t->parser(), n->weight);
  std::optional<NameId> qualifier;
  if (IsSpanPresent(col->qualifier)) {
    qualifier = t->Name(col->qualifier);
  }
  ASSIGN_OR_RETURN(ColumnId weight,
                   t->Resolve(qualifier, t->Name(col->name), n->weight));
  NameId total = t->Name(col->alias);
  if (t->Same(total, ts)) {
    return t->Expected(n->weight, "a result name other than ts");
  }

  pipeline::Expr width;
  RETURN_IF_ERROR(TranslateExpr(t, n->width, &width));
  if (std::any_of(width.nodes.begin(), width.nodes.end(), [](const auto& step) {
        return step.op == core::exec::ExprStep::Op::kColumn;
      })) {
    return t->Expected(n->width, "a constant period");
  }
  auto type = t->builder().CheckExprType(width);
  if (!type.ok()) {
    return t->Expected(n->width, type.status().message());
  }
  if (type->storage() && !type->Is<core::Int64>()) {
    return t->Expected(n->width, "an integer period");
  }
  auto computed = t->builder().Compute(
      t->root(), {{t->Name("period_width"), *type, width}});
  auto built =
      t->builder().IntervalResample(computed.relation, ts_col, dur_col,
                                    computed.columns[0], weight, ts, total);
  t->SetRoot(built.relation);
  t->ReplaceRow({});
  t->ClearAliases();
  t->Append({ts, built.columns[0]}, stage);
  t->Append({total, built.columns[1]}, n->weight);
  return base::OkStatus();
}

base::Status TranslateIntervalFlatten(Translator* t, uint32_t stage) {
  t->SetOperation("INTERVAL FLATTEN");
  const auto* n = Node<SyntaqlitePerfettoIntervalFlatten>(t->parser(), stage);

  NameId ts = t->Name("ts");
  NameId dur = t->Name("dur");
  ASSIGN_OR_RETURN(ColumnId ts_col, t->Resolve(ts, stage));
  ASSIGN_OR_RETURN(ColumnId dur_col, t->Resolve(dur, stage));

  ASSIGN_OR_RETURN(std::vector<Translator::ListedColumn> keys,
                   t->ResolveList(n->per));

  std::vector<ColumnId> key_ids = Translator::IdsOf(keys);
  ASSIGN_OR_RETURN(Translator::TranslatedAggregates aggs,
                   t->TranslateAggregateList(n->aggregates));
  ASSIGN_OR_RETURN(auto built,
                   t->builder().IntervalFlatten(t->root(), ts_col, dur_col,
                                                key_ids, aggs.items, ts, dur));
  t->SetRoot(built.relation);

  t->ReplaceRow({});
  t->ClearAliases();
  t->Append({ts, built.columns[0]}, stage);
  t->Append({dur, built.columns[1]}, stage);
  for (const Translator::ListedColumn& key : keys) {
    t->Append(key.column, key.item);
  }
  for (size_t i = 0; i < aggs.items.size(); ++i) {
    t->Append(NamedColumn{aggs.items[i].name, built.columns[2 + i]},
              aggs.nodes[i]);
  }
  return base::OkStatus();
}

base::Status TranslateIntervalFillGaps(Translator* t, uint32_t stage) {
  t->SetOperation("INTERVAL FILL GAPS");
  const auto* n = Node<SyntaqlitePerfettoIntervalFillGaps>(t->parser(), stage);

  NameId ts_name = t->Name("ts");
  NameId dur_name = t->Name("dur");
  auto is_bounds = [&](NameId name) {
    return t->Same(name, ts_name) || t->Same(name, dur_name);
  };
  ASSIGN_OR_RETURN(ColumnId ts_col, t->Resolve(ts_name, stage));
  ASSIGN_OR_RETURN(ColumnId dur_col, t->Resolve(dur_name, stage));
  ASSIGN_OR_RETURN(std::vector<Translator::ListedColumn> per,
                   t->ResolveList(n->per));
  std::vector<ColumnId> keys = Translator::IdsOf(per);

  Builder::Relation input = t->root();
  ASSIGN_OR_RETURN(Builder::ScanResult background,
                   TranslateSourceRelation(t, n->background));
  std::optional<ColumnId> bg_ts = t->FindColumn(background.columns, ts_name);
  std::optional<ColumnId> bg_dur = t->FindColumn(background.columns, dur_name);
  if (!bg_ts || !bg_dur) {
    return t->Expected(n->background, std::string("the background to have a ") +
                                          (bg_ts ? "dur" : "ts") + " column");
  }
  std::vector<ColumnId> bg_keys;
  for (const Translator::ListedColumn& key : per) {
    if (std::optional<ColumnId> bg_key =
            t->FindColumn(background.columns, key.column.name)) {
      bg_keys.push_back(*bg_key);
    }
  }
  if (!bg_keys.empty() && bg_keys.size() != keys.size()) {
    return t->Expected(n->background,
                       "the background to have every PER column or none");
  }

  std::vector<Builder::FillGapsOutput> outputs;
  std::vector<ColumnId> matched;
  for (const Translator::RowColumn& column : t->row()) {
    ColumnId input_id = column.column.id;
    bool bounds = input_id == ts_col || input_id == dur_col;
    std::optional<ColumnId> bg_id;
    // A PER column may be one only its alias reaches.
    bool named = !column.qualified_only || pipeline::Contains(keys, input_id);
    if (named && !bounds && !is_bounds(column.column.name)) {
      bg_id = t->FindColumn(background.columns, column.column.name);
    }
    PlanType bg_type;
    if (bg_id) {
      bg_type = t->ColumnType(*bg_id);
    }
    std::optional<PlanType> type = FillGapsOutputType(
        t->ColumnType(input_id), bg_id ? &bg_type : nullptr, bounds);
    if (!type) {
      return t->Expected(n->background,
                         "the background's '" + t->Text(column.column.name) +
                             "' to hold the same kind of values as the "
                             "input's");
    }
    if (bg_id) {
      matched.push_back(*bg_id);
    }
    outputs.push_back({column.column.name, *type, input_id, bg_id});
  }
  for (const NamedColumn& column : background.columns) {
    if (!is_bounds(column.name) && !pipeline::Contains(matched, column.id)) {
      return t->Expected(n->background, "the input to have the background's '" +
                                            t->Text(column.name) + "'");
    }
  }
  ASSIGN_OR_RETURN(auto built,
                   t->builder().IntervalFillGaps(input, ts_col, dur_col, keys,
                                                 background.relation, *bg_ts,
                                                 *bg_dur, bg_keys, outputs));
  t->SetRoot(built.relation);

  std::vector<Translator::RowColumn> row;
  std::vector<std::pair<ColumnId, ColumnId>> replaced;
  row.reserve(t->row().size());
  for (size_t i = 0; i < t->row().size(); ++i) {
    Translator::RowColumn out = t->row()[i];
    replaced.emplace_back(out.column.id, built.columns[i]);
    out.column.id = built.columns[i];
    row.push_back(std::move(out));
  }
  t->ReplaceRow(std::move(row));
  t->ReplaceAliasColumns(replaced);
  return base::OkStatus();
}

base::Status TranslateIntervalsFromEvents(Translator* t, uint32_t stage) {
  t->SetOperation("INTERVALS FROM EVENTS");
  const auto* n =
      Node<SyntaqlitePerfettoIntervalsFromEvents>(t->parser(), stage);
  if (syntaqlite_node_is_present(n->stop)) {
    return t->Unsupported(n->stop, "STOP");
  }

  NameId ts_name = t->Name("ts");
  NameId dur_name = t->Name("dur");
  ASSIGN_OR_RETURN(ColumnId ts_col, t->Resolve(ts_name, stage));
  auto named = [&](const Translator::RowColumn& column, NameId name) {
    return !column.qualified_only && t->Same(column.column.name, name);
  };
  std::vector<const Translator::RowColumn*> durs;
  for (const Translator::RowColumn& column : t->row()) {
    if (named(column, dur_name)) {
      durs.push_back(&column);
    }
  }
  if (durs.size() > 1) {
    return t->Err(stage, Translator::Error::kExpected,
                  "the input to have only one 'dur' for this stage to replace",
                  t->AmbiguousCandidates(durs));
  }
  ASSIGN_OR_RETURN(std::vector<Translator::ListedColumn> per,
                   t->ResolveList(n->per));
  std::vector<ColumnId> keys = Translator::IdsOf(per);

  // The close is one constant, held in a column to be read on lanes' last rows.
  std::optional<ColumnId> close;
  if (n->last == SYNTAQLITE_PERFETTO_EVENTS_LAST_CLOSE_AT) {
    pipeline::Expr expr;
    RETURN_IF_ERROR(TranslateExpr(t, n->close_at, &expr));
    if (std::any_of(expr.nodes.begin(), expr.nodes.end(), [](const auto& step) {
          return step.op == core::exec::ExprStep::Op::kColumn;
        })) {
      return t->Expected(n->close_at,
                         "a constant to close the last interval at, not an "
                         "expression which reads columns");
    }
    base::StatusOr<PlanType> type = t->builder().CheckExprType(expr);
    if (!type.ok()) {
      return t->Expected(n->close_at, type.status().message());
    }
    if (type->storage() && !type->Is<core::Int64>()) {
      return t->Expected(n->close_at,
                         "an integer timestamp to close the last interval at");
    }
    auto computed = t->builder().Compute(
        t->root(), {{t->Name("closing_last_at"), *type, expr}});
    t->SetRoot(computed.relation);
    close = computed.columns[0];
  }

  ASSIGN_OR_RETURN(auto built, t->builder().IntervalsFromEvents(
                                   t->root(), ts_col, keys, close, dur_name));
  t->SetRoot(built.relation);

  // dur replaces the input's, if it has one, or else follows ts. As with SET,
  // aliases keep the input's.
  Translator::RowColumn dur{
      {dur_name, built.columns[0]}, t->operation(), stage, false};
  std::vector<Translator::RowColumn> row(t->row().begin(), t->row().end());
  auto old_dur = std::find_if(row.begin(), row.end(), [&](const auto& column) {
    return named(column, dur_name);
  });
  if (old_dur == row.end()) {
    auto ts = std::find_if(row.begin(), row.end(), [&](const auto& column) {
      return column.column.id == ts_col && named(column, ts_name);
    });
    row.insert(ts == row.end() ? ts : ts + 1, dur);
  } else {
    *old_dur = dur;
  }
  t->ReplaceRow(std::move(row));
  return base::OkStatus();
}

base::Status TranslateIntervalKeyOverlapping(Translator* t, uint32_t stage) {
  t->SetOperation("INTERVAL KEY OVERLAPPING");
  const auto* n =
      Node<SyntaqlitePerfettoIntervalKeyOverlapping>(t->parser(), stage);
  ASSIGN_OR_RETURN(ColumnId ts, t->Resolve(t->Name("ts"), stage));
  ASSIGN_OR_RETURN(ColumnId dur, t->Resolve(t->Name("dur"), stage));
  ASSIGN_OR_RETURN(std::vector<Translator::ListedColumn> per,
                   t->ResolveList(n->per));

  NameId key_name = t->Name(n->key_name);
  std::vector<ColumnId> keys = Translator::IdsOf(per);
  ASSIGN_OR_RETURN(auto built, t->builder().IntervalKeyOverlapping(
                                   t->root(), ts, dur, keys, key_name));
  t->SetRoot(built.relation);
  t->Append(NamedColumn{key_name, built.columns[0]}, stage);
  return base::OkStatus();
}

base::Status TranslateIntervalMergeOverlapping(Translator* t, uint32_t stage) {
  using AggregateItem = Builder::AggregateItem;
  using Op = core::exec::ExprStep::Op;
  t->SetOperation("INTERVAL MERGE OVERLAPPING");
  const auto* n =
      Node<SyntaqlitePerfettoIntervalMergeOverlapping>(t->parser(), stage);
  NameId ts_name = t->Name("ts");
  NameId dur_name = t->Name("dur");
  NameId end_name = t->Name("end");
  ASSIGN_OR_RETURN(ColumnId ts, t->Resolve(ts_name, stage));
  ASSIGN_OR_RETURN(ColumnId dur, t->Resolve(dur_name, stage));
  ASSIGN_OR_RETURN(std::vector<Translator::ListedColumn> per,
                   t->ResolveList(n->per));
  ASSIGN_OR_RETURN(Translator::TranslatedAggregates aggs,
                   t->TranslateAggregateList(n->aggregates));
  auto columns_expr = [](Op op, ColumnId a, ColumnId b) {
    pipeline::Expr expr;
    expr.nodes = {core::exec::MakeStep(Op::kColumn, a, 0),
                  core::exec::MakeStep(Op::kColumn, b, 0),
                  core::exec::MakeStep(op, 0, 1)};
    return expr;
  };

  // Key the rows, then aggregate by the key. Rows without a key have no ts or
  // dur, so cover no time.
  Builder& b = t->builder();
  std::vector<ColumnId> keys = Translator::IdsOf(per);
  ASSIGN_OR_RETURN(auto keyed, b.IntervalKeyOverlapping(t->root(), ts, dur,
                                                        keys, t->Name("key")));
  ColumnId key = keyed.columns[0];
  Builder::Relation rows = b.Where(
      keyed.relation, {pipeline::MakePredicate(key, core::IsNotNull{}, {})});
  auto ends = b.Compute(
      rows, {{end_name, core::Int64{}, columns_expr(Op::kAdd, ts, dur)}});

  keys.push_back(key);
  std::vector<AggregateItem> items = std::move(aggs.items);
  size_t count = items.size();
  const core::StorageType type[] = {core::Int64{}};
  items.push_back(
      {ts_name, core::exec::FindAggregateOverload("MIN", type), {ts}});
  items.push_back({end_name,
                   core::exec::FindAggregateOverload("MAX", type),
                   {ends.columns[0]}});
  ASSIGN_OR_RETURN(auto merged, b.Aggregate(ends.relation, keys, items));
  ColumnId merged_ts = merged.columns[count];
  ColumnId merged_end = merged.columns[count + 1];
  auto built = b.Compute(merged.relation,
                         {{dur_name, core::Int64{},
                           columns_expr(Op::kSub, merged_end, merged_ts)}});
  t->SetRoot(built.relation);

  t->ReplaceRow({});
  t->ClearAliases();
  t->Append({ts_name, merged_ts}, stage);
  t->Append({dur_name, built.columns[0]}, stage);
  for (const Translator::ListedColumn& listed : per) {
    t->Append(listed.column, listed.item);
  }
  for (size_t i = 0; i < count; ++i) {
    t->Append(NamedColumn{items[i].name, merged.columns[i]}, aggs.nodes[i]);
  }
  return base::OkStatus();
}

}  // namespace perfetto::trace_processor::pipesql
