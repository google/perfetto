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

#include "perfetto/ext/base/span.h"
#include "src/trace_processor/perfetto_sql/pipesql/stages.h"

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
#include "perfetto/ext/base/string_utils.h"
#include "src/perfetto_sql/syntaqlite/syntaqlite_perfetto.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/expression.h"
#include "src/trace_processor/core/exec/join.h"
#include "src/trace_processor/core/exec/limit_per.h"
#include "src/trace_processor/perfetto_sql/pipeline/builder.h"
#include "src/trace_processor/perfetto_sql/pipeline/expression.h"
#include "src/trace_processor/perfetto_sql/pipeline/literal.h"
#include "src/trace_processor/perfetto_sql/pipesql/expressions.h"

namespace perfetto::trace_processor::pipesql {
namespace {

using pipeline::Builder;
using pipeline::ColumnId;
using pipeline::NamedColumn;
using pipeline::NameId;
using pipeline::PlanType;
using pipeline::SortKey;

// Adds the right side's columns to the row under the right side's alias.
// With USING, the right side's copies of the columns are only reachable
// through the alias, so the bare names keep referring to the input's columns.
base::StatusOr<Builder::ScanResult> AppendJoinRelation(
    Translator* t,
    const SyntaqlitePerfettoPipeJoin& n,
    base::Span<const NameId> using_names,
    std::vector<ColumnId>* outputs) {
  const auto* source =
      Node<SyntaqlitePerfettoPipeSource>(t->parser(), n.operand);
  std::optional<NameId> alias = SourceQualifier(t, *source);
  if (alias && t->FindAlias(*alias)) {
    return t->Expected(n.operand, "a different alias for each relation");
  }
  ASSIGN_OR_RETURN(Builder::ScanResult relation,
                   TranslateSourceRelation(t, n.operand));
  size_t first = t->row().size();
  outputs->resize(relation.columns.size());
  for (size_t i = 0; i < relation.columns.size(); ++i) {
    const NamedColumn& column = relation.columns[i];
    bool used =
        std::any_of(using_names.begin(), using_names.end(),
                    [&](NameId name) { return t->Same(column.name, name); });
    t->Append(column, n.operand, used);
    (*outputs)[i] = column.id;
  }
  if (alias) {
    t->AddAlias(*alias, first);
  }
  return relation;
}

bool HasColumn(base::Span<const NamedColumn> columns, ColumnId id) {
  for (const NamedColumn& column : columns) {
    if (column.id == id) {
      return true;
    }
  }
  return false;
}

base::Status ResolveUsingKey(Translator* t,
                             const Builder::ScanResult& relation,
                             uint32_t node,
                             NameId name,
                             std::vector<ColumnId>* left_keys,
                             std::vector<ColumnId>* right_keys) {
  ASSIGN_OR_RETURN(ColumnId left, t->Resolve(name, node));
  std::optional<ColumnId> right = t->FindColumn(relation.columns, name);
  if (!right) {
    return t->Expected(node, "a column of each side to be equal");
  }
  left_keys->push_back(left);
  right_keys->push_back(*right);
  return base::OkStatus();
}

// The key columns of an ON condition: equalities of a column of each side.
base::Status ResolveOnKeys(Translator* t,
                           const Builder::ScanResult& relation,
                           uint32_t on,
                           std::vector<ColumnId>* left_keys,
                           std::vector<ColumnId>* right_keys) {
  using Op = core::exec::ExprStep::Op;
  pipeline::Expr condition;
  RETURN_IF_ERROR(TranslateExpr(t, on, &condition));
  for (const pipeline::Expr& conjunct : pipeline::Conjuncts(condition)) {
    const auto& nodes = conjunct.nodes;
    const core::exec::ExprStep& eq = nodes.back();
    if (eq.op != Op::kEq || nodes[eq.a].op != Op::kColumn ||
        nodes[eq.b].op != Op::kColumn) {
      return t->Unsupported(on,
                            "a JOIN condition other than columns equal to "
                            "columns, joined by AND");
    }
    ColumnId a = nodes[eq.a].a;
    ColumnId b = nodes[eq.b].a;
    bool a_right = HasColumn(relation.columns, a);
    if (a_right == HasColumn(relation.columns, b)) {
      return t->Expected(on, "a column of each side to be equal");
    }
    left_keys->push_back(a_right ? b : a);
    right_keys->push_back(a_right ? a : b);
  }
  return base::OkStatus();
}

}  // namespace

base::Status TranslateWhere(Translator* t, uint32_t stage) {
  t->SetOperation("WHERE");
  const auto* n = Node<SyntaqlitePerfettoPipeWhere>(t->parser(), stage);
  pipeline::Expr condition;
  RETURN_IF_ERROR(TranslateExpr(t, n->condition, &condition));
  std::vector<pipeline::Expr> conjuncts = pipeline::Conjuncts(condition);
  for (const pipeline::Expr& conjunct : conjuncts) {
    if (base::Status status = t->builder().CheckCondition(conjunct);
        !status.ok()) {
      return t->Expected(n->condition, status.message());
    }
  }
  t->SetRoot(t->builder().Where(t->root(), std::move(conjuncts)));
  return base::OkStatus();
}

base::Status TranslateAggregate(Translator* t, uint32_t stage) {
  t->SetOperation("AGGREGATE");
  const auto* n = Node<SyntaqlitePerfettoPipeAggregate>(t->parser(), stage);

  ASSIGN_OR_RETURN(std::vector<Translator::ListedColumn> keys,
                   t->ResolveList(n->group_by));
  std::vector<ColumnId> group_keys = Translator::IdsOf(keys);

  ASSIGN_OR_RETURN(Translator::TranslatedAggregates aggs,
                   t->TranslateAggregateList(n->aggregates));
  ASSIGN_OR_RETURN(auto built,
                   t->builder().Aggregate(t->root(), group_keys, aggs.items));
  t->SetRoot(built.relation);

  t->ReplaceRow({});
  t->ClearAliases();
  for (const Translator::ListedColumn& key : keys) {
    t->Append(key.column, key.item);
  }
  for (size_t i = 0; i < aggs.items.size(); ++i) {
    t->Append(NamedColumn{aggs.items[i].name, built.columns[i]}, aggs.nodes[i]);
  }
  return base::OkStatus();
}

base::Status TranslateDistinct(Translator* t, uint32_t) {
  t->SetOperation("DISTINCT");
  std::vector<ColumnId> keys;
  std::vector<Translator::RowColumn> row;
  std::vector<std::pair<ColumnId, ColumnId>> kept;
  for (const Translator::RowColumn& column : t->row()) {
    if (!column.qualified_only) {
      keys.push_back(column.column.id);
      row.push_back(column);
      kept.emplace_back(column.column.id, column.column.id);
    }
  }
  t->ReplaceRow(std::move(row));
  t->ReplaceAliasColumns(kept);
  ASSIGN_OR_RETURN(Builder::Relation distinct,
                   t->builder().Distinct(t->root(), keys));
  t->SetRoot(distinct);
  return base::OkStatus();
}

base::Status TranslateJoin(Translator* t, uint32_t stage) {
  t->SetOperation("JOIN");
  const auto& n = *Node<SyntaqlitePerfettoPipeJoin>(t->parser(), stage);
  bool has_on = syntaqlite_node_is_present(n.on_expr);
  bool has_using = syntaqlite_node_is_present(n.using_columns);
  if (!has_on && !has_using) {
    return t->Expected(stage, "ON or USING to say which rows match");
  }
  bool left = n.join_type == SYNTAQLITE_JOIN_TYPE_LEFT;
  if (!left && n.join_type != SYNTAQLITE_JOIN_TYPE_INNER) {
    return t->Unsupported(stage, "a JOIN other than an INNER or LEFT one");
  }
  std::vector<uint32_t> using_nodes;
  std::vector<NameId> using_names;
  if (!has_on) {
    const auto* list =
        Node<SyntaqlitePerfettoPipeNameList>(t->parser(), n.using_columns);
    for (uint32_t i = 0; i < syntaqlite_list_count(list); ++i) {
      uint32_t item = syntaqlite_list_child_id(list, i);
      using_nodes.push_back(item);
      using_names.push_back(
          t->Name(Node<SyntaqlitePerfettoPipeName>(t->parser(), item)->name));
    }
  }
  Builder::Relation input = t->root();
  std::vector<ColumnId> outputs;
  ASSIGN_OR_RETURN(Builder::ScanResult relation,
                   AppendJoinRelation(t, n, using_names, &outputs));
  std::vector<ColumnId> left_keys;
  std::vector<ColumnId> right_keys;
  if (has_on) {
    RETURN_IF_ERROR(
        ResolveOnKeys(t, relation, n.on_expr, &left_keys, &right_keys));
  }
  for (size_t i = 0; i < using_nodes.size(); ++i) {
    RETURN_IF_ERROR(ResolveUsingKey(t, relation, using_nodes[i], using_names[i],
                                    &left_keys, &right_keys));
  }
  base::StatusOr<Builder::Relation> joined =
      t->builder().Join(input, relation.relation,
                        left ? core::exec::JoinSpec::Kind::kLeft
                             : core::exec::JoinSpec::Kind::kInner,
                        left_keys, right_keys, outputs);
  if (!joined.ok()) {
    return t->Unsupported(has_on ? n.on_expr : n.using_columns,
                          joined.status().message());
  }
  t->SetRoot(*joined);
  return base::OkStatus();
}

base::Status TranslateOrderBy(Translator* t, uint32_t stage) {
  t->SetOperation("ORDER BY");
  const auto* n = Node<SyntaqlitePerfettoPipeOrderBy>(t->parser(), stage);
  const auto* terms =
      Node<SyntaqlitePerfettoPipeOrderTermList>(t->parser(), n->terms);

  std::vector<SortKey> keys;
  for (uint32_t i = 0; i < syntaqlite_list_count(terms); ++i) {
    uint32_t term_id = syntaqlite_list_child_id(terms, i);
    const auto* term =
        Node<SyntaqlitePerfettoPipeOrderTerm>(t->parser(), term_id);
    ASSIGN_OR_RETURN(ColumnId id, t->ResolveColumnExpr(term->expr));
    keys.push_back({id, term->sort_order == SYNTAQLITE_SORT_ORDER_DESC});
  }
  PERFETTO_DCHECK(!keys.empty());
  t->SetRoot(t->builder().OrderBy(t->root(), std::move(keys)));
  return base::OkStatus();
}

base::Status TranslateLimit(Translator* t, uint32_t stage) {
  t->SetOperation("LIMIT");
  const auto* n = Node<SyntaqlitePerfettoPipeLimit>(t->parser(), stage);
  ASSIGN_OR_RETURN(int64_t count, TranslateInt64Literal(t, n->count));
  int64_t offset = 0;
  if (syntaqlite_node_is_present(n->offset)) {
    ASSIGN_OR_RETURN(offset, TranslateInt64Literal(t, n->offset));
  }
  if (!syntaqlite_node_is_present(n->per)) {
    t->SetRoot(t->builder().Limit(t->root(), count, offset));
    return base::OkStatus();
  }
  const auto* per = Node<SyntaqlitePerfettoPerColumnList>(t->parser(), n->per);
  std::vector<ColumnId> keys;
  for (uint32_t i = 0; i < syntaqlite_list_count(per); ++i) {
    uint32_t col_id = syntaqlite_list_child_id(per, i);
    NameId name =
        t->Name(Node<SyntaqlitePerfettoPerColumn>(t->parser(), col_id)->name);
    ASSIGN_OR_RETURN(ColumnId key, t->Resolve(name, col_id));
    if (std::find(keys.begin(), keys.end(), key) == keys.end()) {
      keys.push_back(key);
    }
  }
  if (keys.size() > core::exec::LimitPer::kMaxColumns) {
    return t->Unsupported(n->per, "more than 64 PER columns");
  }
  t->SetRoot(t->builder().LimitPer(t->root(), keys, count, offset));
  return base::OkStatus();
}

}  // namespace perfetto::trace_processor::pipesql
