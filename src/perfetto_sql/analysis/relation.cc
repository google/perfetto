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

#include "src/perfetto_sql/analysis/relation.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/status_macros.h"
#include "perfetto/ext/base/status_or.h"
#include "perfetto/ext/base/string_utils.h"
#include "src/perfetto_sql/analysis/string_arena.h"
#include "src/perfetto_sql/syntaqlite/syntaqlite_perfetto.h"
#include "src/perfetto_sql/syntaqlite/utils.h"

namespace perfetto::perfetto_sql::analysis {
namespace {

constexpr int kMaxDepth = 32;
struct ParserDeleter {
  void operator()(SyntaqliteParser* parser) const {
    syntaqlite_parser_destroy(parser);
  }
};
using ScopedParser = std::unique_ptr<SyntaqliteParser, ParserDeleter>;

struct OwnedView {
  std::string sql;
  ScopedParser parser;
  uint32_t root = 0;
};

// The text SQLite sees for the name at `span`, after macro expansion. A name is
// one token, so its text is a slice of the one layer it is in, which lives as
// long as the statement.
std::string_view Text(SyntaqliteParser* p, SyntaqliteTextSpan span) {
  uint32_t len = 0;
  const char* text = syntaqlite_parser_span_expanded_text(p, &span, &len);
  return text ? base::TrimWhitespace(std::string_view(text, len))
              : std::string_view();
}

const SyntaqliteNode* Node(SyntaqliteParser* p, uint32_t id) {
  if (!syntaqlite_node_is_present(id)) {
    return nullptr;
  }
  return static_cast<const SyntaqliteNode*>(syntaqlite_parser_node(p, id));
}

void AppendUniqueOrigins(std::vector<ColumnOrigin>* dst,
                         const std::vector<ColumnOrigin>& src) {
  for (const ColumnOrigin& origin : src) {
    if (std::find(dst->begin(), dst->end(), origin) == dst->end()) {
      dst->push_back(origin);
    }
  }
}

std::optional<std::string_view> CommonOrigin(
    const std::vector<ColumnLineage>& columns) {
  if (columns.empty() || columns.front().origins.empty()) {
    return std::nullopt;
  }
  std::string_view first = columns.front().origins.front().relation_name;
  for (const ColumnLineage& column : columns) {
    if (column.origins.empty()) {
      return std::nullopt;
    }
    for (const ColumnOrigin& origin : column.origins) {
      if (origin.relation_name != first) {
        return std::nullopt;
      }
    }
  }
  return first;
}

bool IsNatural(SyntaqliteJoinType type) {
  return type == SYNTAQLITE_JOIN_TYPE_NATURAL_INNER ||
         type == SYNTAQLITE_JOIN_TYPE_NATURAL_LEFT ||
         type == SYNTAQLITE_JOIN_TYPE_NATURAL_RIGHT ||
         type == SYNTAQLITE_JOIN_TYPE_NATURAL_FULL;
}

// The CTE definitions of the list `ctes`, in order.
std::vector<const SyntaqliteCteDefinition*> CteDefinitions(SyntaqliteParser* p,
                                                           uint32_t ctes) {
  std::vector<const SyntaqliteCteDefinition*> out;
  if (!syntaqlite_node_is_present(ctes)) {
    return out;
  }
  const void* list = syntaqlite_parser_node(p, ctes);
  uint32_t count = list ? syntaqlite_list_count(list) : 0;
  for (uint32_t i = 0; i < count; ++i) {
    const SyntaqliteNode* node = Node(p, syntaqlite_list_child_id(list, i));
    if (node && node->tag == SYNTAQLITE_NODE_CTE_DEFINITION) {
      out.push_back(&node->cte_definition);
    }
  }
  return out;
}

// The children of `node` a query can be read through: every child of a
// statement, select or expression, and the sources of a pipeline. Lists and
// the CTEs of WITH, INSERT, UPDATE and DELETE are walked by the caller.
std::vector<uint32_t> QueryChildren(const SyntaqliteNode& node) {
  switch (static_cast<int>(node.tag)) {
    case SYNTAQLITE_NODE_EXPLAIN_STMT:
      return {node.explain_stmt.stmt};
    case SYNTAQLITE_NODE_CREATE_VIEW_STMT:
      return {node.create_view_stmt.select};
    case SYNTAQLITE_NODE_CREATE_TABLE_STMT:
      return {node.create_table_stmt.as_select};
    case SYNTAQLITE_NODE_CREATE_TRIGGER_STMT:
      return {node.create_trigger_stmt.when_expr,
              node.create_trigger_stmt.body};
    case SYNTAQLITE_NODE_CREATE_PERFETTO_VIEW_STMT:
      return {node.create_perfetto_view_stmt.select};
    case SYNTAQLITE_NODE_CREATE_PERFETTO_TABLE_STMT:
      return {node.create_perfetto_table_stmt.select};
    case SYNTAQLITE_NODE_CREATE_PERFETTO_FUNCTION_STMT:
      return {node.create_perfetto_function_stmt.select};
    case SYNTAQLITE_NODE_SELECT_STMT: {
      const auto& n = node.select_stmt;
      return {n.columns, n.from_clause, n.where_clause, n.groupby,
              n.having,  n.orderby,     n.limit_clause, n.window_clause};
    }
    case SYNTAQLITE_NODE_COMPOUND_SELECT: {
      const auto& n = node.compound_select;
      return {n.left, n.right, n.orderby, n.limit_clause};
    }
    case SYNTAQLITE_NODE_VALUES_CLAUSE:
      return {node.values_clause.rows};
    case SYNTAQLITE_NODE_RESULT_COLUMN:
      return {node.result_column.expr};
    case SYNTAQLITE_NODE_ORDERING_TERM:
      return {node.ordering_term.expr};
    case SYNTAQLITE_NODE_LIMIT_CLAUSE:
      return {node.limit_clause.limit, node.limit_clause.offset};
    case SYNTAQLITE_NODE_JOIN_CLAUSE:
      return {node.join_clause.left, node.join_clause.right,
              node.join_clause.on_expr};
    case SYNTAQLITE_NODE_JOIN_PREFIX:
      return {node.join_prefix.source};
    case SYNTAQLITE_NODE_PAREN_TABLE_SOURCE:
      return {node.paren_table_source.source};
    case SYNTAQLITE_NODE_SUBQUERY_TABLE_SOURCE:
      return {node.subquery_table_source.select};
    case SYNTAQLITE_NODE_TABLE_REF:
      return {node.table_ref.args};
    case SYNTAQLITE_NODE_UPSERT_CLAUSE: {
      const auto& n = node.upsert_clause;
      return {n.target_where, n.setlist, n.update_where};
    }
    case SYNTAQLITE_NODE_SET_CLAUSE:
      return {node.set_clause.value};
    case SYNTAQLITE_NODE_SUBQUERY_EXPR:
      return {node.subquery_expr.select};
    case SYNTAQLITE_NODE_EXISTS_EXPR:
      return {node.exists_expr.select};
    case SYNTAQLITE_NODE_IN_EXPR:
      return {node.in_expr.operand, node.in_expr.source};
    case SYNTAQLITE_NODE_BINARY_EXPR:
      return {node.binary_expr.left, node.binary_expr.right};
    case SYNTAQLITE_NODE_IS_EXPR:
      return {node.is_expr.left, node.is_expr.right};
    case SYNTAQLITE_NODE_UNARY_EXPR:
      return {node.unary_expr.operand};
    case SYNTAQLITE_NODE_PAREN_EXPR:
      return {node.paren_expr.expr};
    case SYNTAQLITE_NODE_CAST_EXPR:
      return {node.cast_expr.expr};
    case SYNTAQLITE_NODE_COLLATE_EXPR:
      return {node.collate_expr.expr};
    case SYNTAQLITE_NODE_ROW_VALUE:
      return {node.row_value.items};
    case SYNTAQLITE_NODE_BETWEEN_EXPR: {
      const auto& n = node.between_expr;
      return {n.operand, n.low, n.high};
    }
    case SYNTAQLITE_NODE_LIKE_EXPR: {
      const auto& n = node.like_expr;
      return {n.operand, n.pattern, n.escape};
    }
    case SYNTAQLITE_NODE_CASE_EXPR: {
      const auto& n = node.case_expr;
      return {n.operand, n.whens, n.else_expr};
    }
    case SYNTAQLITE_NODE_CASE_WHEN:
      return {node.case_when.when_expr, node.case_when.then_expr};
    case SYNTAQLITE_NODE_FUNCTION_CALL: {
      const auto& n = node.function_call;
      return {n.args, n.filter_clause, n.over_clause};
    }
    case SYNTAQLITE_NODE_AGGREGATE_FUNCTION_CALL: {
      const auto& n = node.aggregate_function_call;
      return {n.args, n.orderby, n.filter_clause, n.over_clause};
    }
    case SYNTAQLITE_NODE_ORDERED_SET_FUNCTION_CALL: {
      const auto& n = node.ordered_set_function_call;
      return {n.args, n.orderby_expr, n.filter_clause, n.over_clause};
    }
    case SYNTAQLITE_NODE_RAISE_EXPR:
      return {node.raise_expr.error_message};
    case SYNTAQLITE_NODE_FILTER_OVER:
      return {node.filter_over.filter_expr, node.filter_over.over_def};
    case SYNTAQLITE_NODE_WINDOW_DEF: {
      const auto& n = node.window_def;
      return {n.partition_by, n.orderby, n.frame};
    }
    case SYNTAQLITE_NODE_NAMED_WINDOW_DEF:
      return {node.named_window_def.window_def};
    case SYNTAQLITE_NODE_FRAME_SPEC:
      return {node.frame_spec.start_bound, node.frame_spec.end_bound};
    case SYNTAQLITE_NODE_FRAME_BOUND:
      return {node.frame_bound.expr};
    // A pipeline is read through its sources, and the stages which read
    // another relation, like FILL GAPS its background.
    case SYNTAQLITE_NODE_PERFETTO_PIPELINE: {
      const auto& n = node.perfetto_pipeline;
      return {n.from, n.intersection, n.graph, n.stages};
    }
    case SYNTAQLITE_NODE_PERFETTO_PIPE_SOURCE:
      return {node.perfetto_pipe_source.select};
    case SYNTAQLITE_NODE_PERFETTO_INTERVAL_FILL_GAPS:
      return {node.perfetto_interval_fill_gaps.background};
    case SYNTAQLITE_NODE_PERFETTO_INTERVALS_FROM_EVENTS:
      return {node.perfetto_intervals_from_events.stop};
    case SYNTAQLITE_NODE_PERFETTO_PIPE_JOIN:
      return {node.perfetto_pipe_join.operand};
    case SYNTAQLITE_NODE_PERFETTO_GRAPH_TREE: {
      const auto& n = node.perfetto_graph_tree;
      return {n.nodes, n.edges, n.seeds};
    }
    case SYNTAQLITE_NODE_PERFETTO_INTERVAL_INTERSECTION:
      return {node.perfetto_interval_intersection.operands};
    default:
      return {};
  }
}

bool ContainsName(const std::vector<std::string_view>& names,
                  std::string_view name) {
  return std::any_of(names.begin(), names.end(), [&](std::string_view n) {
    return base::CaseInsensitiveEqual(n, name);
  });
}

}  // namespace

class RelationLineage::Storage {
 public:
  Storage(std::vector<ColumnLineage> columns,
          bool preserves_rows,
          std::vector<std::string> enclosing_ctes)
      : strings_(StringBytes(columns)),
        columns_(std::move(columns)),
        enclosing_ctes_(std::move(enclosing_ctes)) {
    for (ColumnLineage& column : columns_) {
      column.output_name = strings_.Append(column.output_name);
      for (ColumnOrigin& origin : column.origins) {
        origin.relation_name = strings_.Append(origin.relation_name);
        origin.column_name = strings_.Append(origin.column_name);
      }
    }
    if (preserves_rows) {
      row_origin_ = CommonOrigin(columns_);
    }
  }

  const std::vector<ColumnLineage>& columns() const { return columns_; }
  std::optional<std::string_view> row_origin() const { return row_origin_; }
  const std::vector<std::string>& enclosing_ctes() const {
    return enclosing_ctes_;
  }

 private:
  static size_t StringBytes(const std::vector<ColumnLineage>& columns) {
    size_t bytes = 0;
    for (const ColumnLineage& column : columns) {
      bytes += column.output_name.size();
      for (const ColumnOrigin& origin : column.origins) {
        bytes += origin.relation_name.size();
        bytes += origin.column_name.size();
      }
    }
    return bytes;
  }

  internal::StringArena strings_;
  std::vector<ColumnLineage> columns_;
  std::optional<std::string_view> row_origin_;
  std::vector<std::string> enclosing_ctes_;
};

class RelationAnalyzer::Impl {
 public:
  explicit Impl(const Catalog& catalog) : catalog_(catalog) {}

  void Begin() {
    preserves_rows_ = true;
    enclosing_ctes_read_.clear();
    views_.clear();
    leaves_.clear();
    pipelines_.clear();
    ctes_.clear();
  }

  // The columns of the relation `name`. Its hidden columns, if any, are added
  // to `hidden`.
  base::StatusOr<std::vector<ColumnLineage>> Relation(
      std::string_view name,
      int depth,
      std::vector<std::string_view>& hidden);
  // The columns of `name` as a query reads it: the innermost CTE of that name
  // in scope, or else the relation `name`.
  base::StatusOr<std::vector<ColumnLineage>>
  Read(std::string_view name, int depth, std::vector<std::string_view>& hidden);
  base::StatusOr<std::vector<ColumnLineage>> Select(SyntaqliteParser* p,
                                                    uint32_t id,
                                                    int depth);
  // Brings into scope the CTEs visible at `at`. Fails if `at` is not where a
  // query can be read, as the CTEs in scope there are not known.
  base::Status EnterScope(SqlNode at) {
    if (!Within(at.parser, syntaqlite_result_root(at.parser), at.id)) {
      return base::ErrStatus(
          "relation analysis: could not find the scope of the node being read");
    }
    // Defining the CTEs says nothing about the rows of what is read at `at`.
    preserves_rows_ = true;
    enclosing_ctes_ = ctes_.size();
    return base::OkStatus();
  }

  bool preserves_rows() const { return preserves_rows_; }
  std::vector<std::string> enclosing_ctes_read() const {
    return enclosing_ctes_read_;
  }

 private:
  struct ScopeRelation {
    std::string_view name;
    // No columns means the relation's shape is unknown.
    std::optional<std::vector<ColumnLineage>> columns;
    // Columns coalesced with a column to their left by USING or NATURAL JOIN.
    std::vector<std::string_view> hidden_from_star;
    // Hidden columns, left out of both `*` and `table.*`.
    std::vector<std::string_view> hidden;
  };
  using Scope = std::vector<ScopeRelation>;
  // A common table expression in scope. No columns means they could not be
  // worked out, as for a recursive one while it is still being defined.
  struct Cte {
    std::string_view name;
    std::optional<std::vector<ColumnLineage>> columns;
  };

  base::Status Sources(SyntaqliteParser* p,
                       uint32_t id,
                       int depth,
                       Scope* scope);
  base::StatusOr<std::vector<ColumnLineage>>
  SelectStmt(SyntaqliteParser* p, const SyntaqliteSelectStmt&, int depth);
  static ColumnLineage Lookup(const Scope&,
                              std::string_view table,
                              std::string_view column);
  // Brings every CTE of `with` into scope, of unknown shape, and returns the
  // index in `ctes_` of the first. As in SQLite, each CTE body sees all the
  // CTEs of its WITH clause, later ones and itself included, so the names
  // must all be in scope before any body is analyzed. One read before it is
  // worked out has unknown shape, so it fails rather than reading a relation
  // of the same name.
  size_t DeclareCtes(SyntaqliteParser* p, uint32_t ctes);
  // Works out the columns of the CTE declared at `ctes_[slot]`.
  void DefineCte(SyntaqliteParser* p,
                 const SyntaqliteCteDefinition& cte,
                 size_t slot,
                 int depth);
  // Brings into scope the CTEs defined on the way from `id` down to `at`,
  // through the places a query can be read: statements, WITH clauses,
  // compound selects, FROM clauses and pipeline sources. Returns whether `at`
  // was reached; if not, the CTEs in scope are unchanged.
  bool Within(SyntaqliteParser* p, uint32_t id, uint32_t at);
  // Whether `at` is within the CTEs of the list `ctes` or within `body`, the
  // nodes those CTEs are in scope in, bringing them into scope if so.
  bool WithinCtes(SyntaqliteParser* p,
                  uint32_t ctes,
                  std::initializer_list<uint32_t> body,
                  uint32_t at);
  // The innermost CTE in scope named `name`, if any.
  const Cte* FindCte(std::string_view name) const;
  // Notes that `cte` is read, which matters if it is defined around what is
  // being analyzed.
  void ReadCte(const Cte* cte) {
    if (static_cast<size_t>(cte - ctes_.data()) < enclosing_ctes_) {
      enclosing_ctes_read_.emplace_back(cte->name);
    }
  }
  // Renames `columns` to the names listed at `names`, if there is a list, as
  // `CREATE VIEW v(a, b)` and `WITH t(a, b)` do.
  static base::Status NameColumns(SyntaqliteParser* p,
                                  uint32_t names,
                                  std::string_view relation,
                                  std::vector<ColumnLineage>& columns);

  const Catalog& catalog_;
  // Lineage string_views point into each view's sql string and parse tree, so
  // every OwnedView needs a stable address: growing a std::vector<OwnedView>
  // would move the elements and moving `sql` can relocate its bytes (SSO).
  std::vector<std::unique_ptr<OwnedView>> views_;
  // Lineage string_views point into each leaf relation's and pipeline's
  // strings, so they are kept at stable addresses for the same reason.
  std::vector<std::unique_ptr<LeafRelation>> leaves_;
  std::vector<std::unique_ptr<PipelineShape>> pipelines_;
  // The CTEs in scope of what is being analyzed, innermost last.
  std::vector<Cte> ctes_;
  // How many of `ctes_` are defined around what is being analyzed.
  size_t enclosing_ctes_ = 0;
  bool preserves_rows_ = true;
  // The CTEs of `ctes_` defined around what is being analyzed which it reads.
  std::vector<std::string> enclosing_ctes_read_;
};

size_t RelationAnalyzer::Impl::DeclareCtes(SyntaqliteParser* p, uint32_t ctes) {
  size_t first = ctes_.size();
  for (const SyntaqliteCteDefinition* cte : CteDefinitions(p, ctes)) {
    ctes_.push_back({Text(p, cte->cte_name), std::nullopt});
  }
  return first;
}

void RelationAnalyzer::Impl::DefineCte(SyntaqliteParser* p,
                                       const SyntaqliteCteDefinition& cte,
                                       size_t slot,
                                       int depth) {
  base::StatusOr<std::vector<ColumnLineage>> columns =
      Select(p, cte.select, depth);
  if (columns.ok() &&
      NameColumns(p, cte.columns, ctes_[slot].name, *columns).ok()) {
    ctes_[slot].columns = std::move(*columns);
  }
}

bool RelationAnalyzer::Impl::Within(SyntaqliteParser* p,
                                    uint32_t id,
                                    uint32_t at) {
  if (id == at) {
    return true;
  }
  const SyntaqliteNode* node = Node(p, id);
  if (!node) {
    return false;
  }
  if (syntaqlite_perfetto_dialect_template()->list_tags[node->tag]) {
    const void* list = syntaqlite_parser_node(p, id);
    for (uint32_t i = 0; i < syntaqlite_list_count(list); ++i) {
      if (Within(p, syntaqlite_list_child_id(list, i), at)) {
        return true;
      }
    }
    return false;
  }
  switch (static_cast<int>(node->tag)) {
    case SYNTAQLITE_NODE_WITH_CLAUSE:
      return WithinCtes(p, node->with_clause.ctes, {node->with_clause.select},
                        at);
    case SYNTAQLITE_NODE_INSERT_STMT: {
      const auto& n = node->insert_stmt;
      return WithinCtes(p, n.with_ctes, {n.source, n.upsert, n.returning}, at);
    }
    case SYNTAQLITE_NODE_UPDATE_STMT: {
      const auto& n = node->update_stmt;
      return WithinCtes(p, n.with_ctes,
                        {n.setlist, n.from_clause, n.where_clause, n.orderby,
                         n.limit_clause, n.returning},
                        at);
    }
    case SYNTAQLITE_NODE_DELETE_STMT: {
      const auto& n = node->delete_stmt;
      return WithinCtes(
          p, n.with_ctes,
          {n.where_clause, n.orderby, n.limit_clause, n.returning}, at);
    }
    default:
      break;
  }
  for (uint32_t child : QueryChildren(*node)) {
    if (Within(p, child, at)) {
      return true;
    }
  }
  return false;
}

bool RelationAnalyzer::Impl::WithinCtes(SyntaqliteParser* p,
                                        uint32_t ctes,
                                        std::initializer_list<uint32_t> body,
                                        uint32_t at) {
  size_t outer = DeclareCtes(p, ctes);
  size_t slot = outer;
  for (const SyntaqliteCteDefinition* cte : CteDefinitions(p, ctes)) {
    if (Within(p, cte->select, at)) {
      return true;
    }
    DefineCte(p, *cte, slot++, 0);
  }
  for (uint32_t id : body) {
    if (Within(p, id, at)) {
      return true;
    }
  }
  ctes_.resize(outer);
  return false;
}

base::StatusOr<std::vector<ColumnLineage>> RelationAnalyzer::Impl::Read(
    std::string_view name,
    int depth,
    std::vector<std::string_view>& hidden) {
  const Cte* cte = FindCte(name);
  if (!cte) {
    return Relation(name, depth, hidden);
  }
  // A CTE can filter or reorder its rows.
  preserves_rows_ = false;
  ReadCte(cte);
  if (!cte->columns) {
    return base::ErrStatus("relation analysis: CTE '%.*s' has unknown shape",
                           static_cast<int>(name.size()), name.data());
  }
  return *cte->columns;
}

const RelationAnalyzer::Impl::Cte* RelationAnalyzer::Impl::FindCte(
    std::string_view name) const {
  for (auto it = ctes_.rbegin(); it != ctes_.rend(); ++it) {
    if (base::CaseInsensitiveEqual(it->name, name)) {
      return &*it;
    }
  }
  return nullptr;
}

base::Status RelationAnalyzer::Impl::NameColumns(
    SyntaqliteParser* p,
    uint32_t names,
    std::string_view relation,
    std::vector<ColumnLineage>& columns) {
  if (!syntaqlite_node_is_present(names)) {
    return base::OkStatus();
  }
  const void* list = syntaqlite_parser_node(p, names);
  uint32_t count = syntaqlite_list_count(list);
  if (count != columns.size()) {
    return base::ErrStatus(
        "relation analysis: '%.*s' names %u columns for %u results",
        static_cast<int>(relation.size()), relation.data(), count,
        static_cast<uint32_t>(columns.size()));
  }
  for (uint32_t i = 0; i < count; ++i) {
    const SyntaqliteNode* column = Node(p, syntaqlite_list_child_id(list, i));
    if (!column || column->tag != SYNTAQLITE_NODE_COLUMN_REF) {
      return base::ErrStatus("relation analysis: invalid column name in '%.*s'",
                             static_cast<int>(relation.size()),
                             relation.data());
    }
    columns[i].output_name = Text(p, column->column_ref.column);
  }
  return base::OkStatus();
}

ColumnLineage RelationAnalyzer::Impl::Lookup(const Scope& scope,
                                             std::string_view table,
                                             std::string_view column) {
  ColumnLineage found;
  found.output_name = column;
  for (const ScopeRelation& relation : scope) {
    if (!table.empty() && !base::CaseInsensitiveEqual(relation.name, table)) {
      continue;
    }
    if (!relation.columns) {
      // A relation of unknown shape might be where this column came from.
      return found;
    }
    for (const ColumnLineage& candidate : *relation.columns) {
      if (!base::CaseInsensitiveEqual(candidate.output_name, column)) {
        continue;
      }
      AppendUniqueOrigins(&found.origins, candidate.origins);
    }
  }
  return found;
}

base::Status RelationAnalyzer::Impl::Sources(SyntaqliteParser* p,
                                             uint32_t id,
                                             int depth,
                                             Scope* scope) {
  const SyntaqliteNode* node = Node(p, id);
  if (!node) {
    return base::OkStatus();
  }
  switch (static_cast<int>(node->tag)) {
    case SYNTAQLITE_NODE_JOIN_CLAUSE: {
      size_t begin = scope->size();
      RETURN_IF_ERROR(Sources(p, node->join_clause.left, depth, scope));
      size_t right = scope->size();
      RETURN_IF_ERROR(Sources(p, node->join_clause.right, depth, scope));

      std::vector<std::string_view> joined;
      if (syntaqlite_node_is_present(node->join_clause.using_columns)) {
        const void* list =
            syntaqlite_parser_node(p, node->join_clause.using_columns);
        uint32_t count = syntaqlite_list_count(list);
        for (uint32_t i = 0; i < count; ++i) {
          const SyntaqliteNode* column =
              Node(p, syntaqlite_list_child_id(list, i));
          if (column && column->tag == SYNTAQLITE_NODE_COLUMN_REF) {
            joined.push_back(Text(p, column->column_ref.column));
          }
        }
      } else if (IsNatural(node->join_clause.join_type)) {
        std::vector<std::string_view> left_names;
        for (size_t i = begin; i < right; ++i) {
          if (!(*scope)[i].columns) {
            continue;
          }
          for (const ColumnLineage& column : *(*scope)[i].columns) {
            if (!ContainsName((*scope)[i].hidden_from_star,
                              column.output_name)) {
              left_names.push_back(column.output_name);
            }
          }
        }
        for (size_t i = right; i < scope->size(); ++i) {
          if (!(*scope)[i].columns) {
            continue;
          }
          for (const ColumnLineage& column : *(*scope)[i].columns) {
            if (ContainsName(left_names, column.output_name) &&
                !ContainsName(joined, column.output_name)) {
              joined.push_back(column.output_name);
            }
          }
        }
      }
      for (size_t i = right; i < scope->size(); ++i) {
        if (!(*scope)[i].columns) {
          continue;
        }
        for (const ColumnLineage& column : *(*scope)[i].columns) {
          if (ContainsName(joined, column.output_name) &&
              !ContainsName((*scope)[i].hidden_from_star, column.output_name)) {
            (*scope)[i].hidden_from_star.push_back(column.output_name);
          }
        }
      }
      return base::OkStatus();
    }
    case SYNTAQLITE_NODE_JOIN_PREFIX:
      return Sources(p, node->join_prefix.source, depth, scope);
    case SYNTAQLITE_NODE_TABLE_REF: {
      std::string_view name = Text(p, node->table_ref.table_name);
      std::string_view alias = name;
      if (const SyntaqliteNode* a = Node(p, node->table_ref.alias)) {
        alias = Text(p, a->ident_name.source);
      }
      // A CTE hides any relation of the same name. It is never qualified by
      // a schema.
      std::vector<std::string_view> hidden;
      base::StatusOr<std::vector<ColumnLineage>> columns =
          Text(p, node->table_ref.schema).empty()
              ? Read(name, depth, hidden)
              : Relation(name, depth, hidden);
      if (!columns.ok()) {
        scope->push_back({alias, std::nullopt, {}, {}});
        return base::OkStatus();
      }
      scope->push_back({alias, std::move(*columns), {}, std::move(hidden)});
      return base::OkStatus();
    }
    case SYNTAQLITE_NODE_SUBQUERY_TABLE_SOURCE: {
      std::string_view alias;
      if (const SyntaqliteNode* a =
              Node(p, node->subquery_table_source.alias)) {
        alias = Text(p, a->ident_name.source);
      }
      base::StatusOr<std::vector<ColumnLineage>> columns =
          Select(p, node->subquery_table_source.select, depth);
      if (!columns.ok()) {
        scope->push_back({alias, std::nullopt, {}, {}});
        return base::OkStatus();
      }
      scope->push_back({alias, std::move(*columns), {}, {}});
      return base::OkStatus();
    }
    default:
      preserves_rows_ = false;
      scope->push_back({{}, std::nullopt, {}, {}});
      return base::OkStatus();
  }
}

base::StatusOr<std::vector<ColumnLineage>> RelationAnalyzer::Impl::SelectStmt(
    SyntaqliteParser* p,
    const SyntaqliteSelectStmt& select,
    int depth) {
  Scope scope;
  RETURN_IF_ERROR(Sources(p, select.from_clause, depth, &scope));

  if (syntaqlite_node_is_present(select.where_clause) ||
      syntaqlite_node_is_present(select.groupby) ||
      syntaqlite_node_is_present(select.having) ||
      syntaqlite_node_is_present(select.orderby) ||
      syntaqlite_node_is_present(select.limit_clause) ||
      select.flags.bits.distinct || scope.size() != 1) {
    preserves_rows_ = false;
  }

  const auto* list = static_cast<const SyntaqliteResultColumnList*>(
      syntaqlite_parser_node(p, select.columns));
  if (!list) {
    return base::ErrStatus("relation analysis: a select with no columns");
  }

  std::vector<ColumnLineage> out;
  uint32_t count = syntaqlite_list_count(list);
  for (uint32_t i = 0; i < count; ++i) {
    const SyntaqliteNode* item = Node(p, syntaqlite_list_child_id(list, i));
    if (!item) {
      continue;
    }
    const SyntaqliteResultColumn& column = item->result_column;
    if (column.flags.bits.star) {
      std::string_view table;
      if (const SyntaqliteNode* e = Node(p, column.expr)) {
        if (e->tag == SYNTAQLITE_NODE_COLUMN_REF) {
          table = Text(p, e->column_ref.table);
        } else if (e->tag == SYNTAQLITE_NODE_IDENT_NAME) {
          table = Text(p, e->ident_name.source);
        }
      }
      for (const ScopeRelation& relation : scope) {
        if (!table.empty() &&
            !base::CaseInsensitiveEqual(relation.name, table)) {
          continue;
        }
        if (!relation.columns) {
          return base::ErrStatus(
              "relation analysis: '*' over a relation of unknown shape");
        }
        for (const ColumnLineage& c : *relation.columns) {
          if (ContainsName(relation.hidden, c.output_name) ||
              (table.empty() &&
               ContainsName(relation.hidden_from_star, c.output_name))) {
            continue;
          }
          out.push_back(c);
        }
      }
      continue;
    }

    std::string_view alias;
    if (const SyntaqliteNode* a = Node(p, column.alias)) {
      alias = Text(p, a->ident_name.source);
    }
    const SyntaqliteNode* expr = Node(p, column.expr);
    if (expr && expr->tag == SYNTAQLITE_NODE_COLUMN_REF) {
      ColumnLineage resolved = Lookup(scope, Text(p, expr->column_ref.table),
                                      Text(p, expr->column_ref.column));
      if (!alias.empty()) {
        resolved.output_name = alias;
      }
      out.push_back(std::move(resolved));
      continue;
    }
    preserves_rows_ = false;
    out.emplace_back(ColumnLineage{alias, {}});
  }
  return out;
}

base::StatusOr<std::vector<ColumnLineage>>
RelationAnalyzer::Impl::Select(SyntaqliteParser* p, uint32_t id, int depth) {
  const SyntaqliteNode* node = Node(p, id);
  if (!node) {
    return base::ErrStatus("relation analysis: nothing to read from");
  }
  switch (static_cast<int>(node->tag)) {
    case SYNTAQLITE_NODE_SELECT_STMT:
      return SelectStmt(p, node->select_stmt, depth);
    case SYNTAQLITE_NODE_WITH_CLAUSE: {
      preserves_rows_ = false;
      size_t outer = DeclareCtes(p, node->with_clause.ctes);
      size_t slot = outer;
      for (const SyntaqliteCteDefinition* cte :
           CteDefinitions(p, node->with_clause.ctes)) {
        DefineCte(p, *cte, slot++, depth);
      }
      base::StatusOr<std::vector<ColumnLineage>> columns =
          Select(p, node->with_clause.select, depth);
      ctes_.resize(outer);
      return columns;
    }
    case SYNTAQLITE_NODE_PERFETTO_PIPELINE: {
      std::optional<PipelineShape> shape = catalog_.FindPipeline({p, id});
      if (!shape) {
        return base::ErrStatus(
            "relation analysis: a pipeline whose columns are not known");
      }
      preserves_rows_ = false;
      for (const std::string& name : shape->enclosing_ctes) {
        if (const Cte* cte = FindCte(name)) {
          ReadCte(cte);
        }
      }
      pipelines_.push_back(std::make_unique<PipelineShape>(std::move(*shape)));
      std::vector<ColumnLineage> columns;
      for (const std::string& name : pipelines_.back()->columns) {
        columns.push_back({name, {}});
      }
      return columns;
    }
    case SYNTAQLITE_NODE_COMPOUND_SELECT: {
      preserves_rows_ = false;
      base::StatusOr<std::vector<ColumnLineage>> left =
          Select(p, node->compound_select.left, depth);
      RETURN_IF_ERROR(left.status());
      base::StatusOr<std::vector<ColumnLineage>> right =
          Select(p, node->compound_select.right, depth);
      RETURN_IF_ERROR(right.status());
      if (left->size() != right->size()) {
        return base::ErrStatus("relation analysis: arms of differing widths");
      }
      for (uint32_t i = 0; i < left->size(); ++i) {
        // An arm with no origins contributes rows that cannot be traced, so
        // keeping only the other arm's origins would claim more than we know.
        if ((*left)[i].origins.empty() || (*right)[i].origins.empty()) {
          (*left)[i].origins.clear();
        } else {
          AppendUniqueOrigins(&(*left)[i].origins, (*right)[i].origins);
        }
      }
      return std::move(*left);
    }
    default:
      return base::ErrStatus("relation analysis: not a select");
  }
}

base::StatusOr<std::vector<ColumnLineage>> RelationAnalyzer::Impl::Relation(
    std::string_view name,
    int depth,
    std::vector<std::string_view>& hidden) {
  if (std::optional<LeafRelation> found = catalog_.FindLeafRelation(name)) {
    leaves_.push_back(std::make_unique<LeafRelation>(std::move(*found)));
    const LeafRelation* relation = leaves_.back().get();
    std::vector<ColumnLineage> out;
    out.reserve(relation->columns.size());
    for (const LeafColumn& column : relation->columns) {
      out.push_back(
          {column.name, {{relation->name, column.name, column.type}}});
      if (column.hidden) {
        hidden.push_back(column.name);
      }
    }
    return out;
  }
  if (depth >= kMaxDepth) {
    return base::ErrStatus(
        "relation analysis: views nested too deeply at '%.*s'",
        static_cast<int>(name.size()), name.data());
  }
  std::optional<std::string> sql = catalog_.FindViewSql(name);
  if (!sql) {
    return base::ErrStatus("relation analysis: '%.*s' is not known",
                           static_cast<int>(name.size()), name.data());
  }

  // TODO(lalitm): Cache parsed view definitions instead of allocating a parser
  // for each resolved view; the query-time cost is acceptable for now.
  auto view = std::make_unique<OwnedView>();
  view->sql = std::move(*sql);
  view->parser.reset(syntaqlite_parser_create_perfetto(nullptr));
  syntaqlite_parser_reset(view->parser.get(), view->sql.data(),
                          static_cast<uint32_t>(view->sql.size()));
  if (syntaqlite_parser_next(view->parser.get()) != SYNTAQLITE_PARSE_OK) {
    return base::ErrStatus("relation analysis: could not parse view '%.*s'",
                           static_cast<int>(name.size()), name.data());
  }
  view->root = syntaqlite_result_root(view->parser.get());
  OwnedView* owned = view.get();
  views_.push_back(std::move(view));

  SyntaqliteParser* p = owned->parser.get();
  const SyntaqliteNode* node = Node(p, owned->root);
  if (!node) {
    return base::ErrStatus("relation analysis: empty view '%.*s'",
                           static_cast<int>(name.size()), name.data());
  }
  uint32_t select = 0;
  uint32_t column_names = 0;
  if (node->tag == SYNTAQLITE_NODE_CREATE_VIEW_STMT) {
    select = node->create_view_stmt.select;
    column_names = node->create_view_stmt.column_names;
  } else if (node->tag == SYNTAQLITE_NODE_CREATE_PERFETTO_VIEW_STMT) {
    select = node->create_perfetto_view_stmt.select;
  } else {
    return base::ErrStatus("relation analysis: '%.*s' is not a view",
                           static_cast<int>(name.size()), name.data());
  }
  // A view sees none of the CTEs of the query reading it.
  std::vector<Cte> outer = std::exchange(ctes_, {});
  base::StatusOr<std::vector<ColumnLineage>> columns =
      Select(p, select, depth + 1);
  ctes_ = std::move(outer);
  RETURN_IF_ERROR(columns.status());
  RETURN_IF_ERROR(NameColumns(p, column_names, name, *columns));
  return {columns};
}

Catalog::~Catalog() = default;

std::optional<PipelineShape> Catalog::FindPipeline(SqlNode) const {
  return std::nullopt;
}

std::optional<ColumnType> ColumnLineage::type() const {
  std::optional<ColumnType> result;
  for (const ColumnOrigin& origin : origins) {
    if (!origin.type || (result && !(*result == *origin.type))) {
      return std::nullopt;
    }
    result = origin.type;
  }
  return result;
}

RelationLineage::RelationLineage(std::unique_ptr<Storage> storage)
    : storage_(std::move(storage)) {}

RelationLineage::RelationLineage(RelationLineage&&) noexcept = default;
RelationLineage& RelationLineage::operator=(RelationLineage&&) noexcept =
    default;
RelationLineage::~RelationLineage() = default;

const std::vector<ColumnLineage>& RelationLineage::columns() const {
  return storage_->columns();
}

std::optional<std::string_view> RelationLineage::row_origin() const {
  return storage_->row_origin();
}

const std::vector<std::string>& RelationLineage::enclosing_ctes() const {
  return storage_->enclosing_ctes();
}

RelationAnalyzer::RelationAnalyzer(const Catalog& catalog)
    : impl_(std::make_unique<Impl>(catalog)) {}

RelationAnalyzer::~RelationAnalyzer() = default;

base::StatusOr<RelationLineage> RelationAnalyzer::AnalyzeQuery(SqlNode query) {
  impl_->Begin();
  RETURN_IF_ERROR(impl_->EnterScope(query));
  ASSIGN_OR_RETURN(auto columns, impl_->Select(query.parser, query.id, 0));
  return RelationLineage(std::make_unique<RelationLineage::Storage>(
      std::move(columns), impl_->preserves_rows(),
      impl_->enclosing_ctes_read()));
}

base::StatusOr<RelationLineage> RelationAnalyzer::AnalyzeRelation(
    SqlNode at,
    std::string_view name) {
  impl_->Begin();
  RETURN_IF_ERROR(impl_->EnterScope(at));
  // Hidden columns are still columns of the relation itself.
  std::vector<std::string_view> hidden;
  ASSIGN_OR_RETURN(auto columns, impl_->Read(name, 0, hidden));
  return RelationLineage(std::make_unique<RelationLineage::Storage>(
      std::move(columns), impl_->preserves_rows(),
      impl_->enclosing_ctes_read()));
}

}  // namespace perfetto::perfetto_sql::analysis
