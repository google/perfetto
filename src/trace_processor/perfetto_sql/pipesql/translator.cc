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

#include "src/trace_processor/perfetto_sql/pipesql/translator.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_macros.h"
#include "perfetto/ext/base/status_or.h"
#include "perfetto/ext/base/string_utils.h"
#include "src/perfetto_sql/syntaqlite/syntaqlite_perfetto.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/aggregate_function.h"
#include "src/trace_processor/perfetto_sql/pipeline/builder.h"
#include "src/trace_processor/perfetto_sql/pipeline/expression.h"
#include "src/trace_processor/perfetto_sql/pipeline/literal.h"
#include "src/trace_processor/perfetto_sql/pipesql/expressions.h"
#include "src/trace_processor/perfetto_sql/pipesql/stages.h"

namespace perfetto::trace_processor::pipesql {

using pipeline::Builder;
using pipeline::ColumnId;
using pipeline::NamedColumn;
using pipeline::NameId;
using pipeline::PlanType;
using pipeline::PreparedStatement;

namespace {

// The type an aggregate reads a column of `type` as. One of a type not yet
// known is checked to hold integers when the query runs.
core::StorageType AggregateInputType(const PlanType& type) {
  if (type.Is<core::Double>()) {
    return core::Double{};
  }
  if (type.Is<core::String>()) {
    return core::String{};
  }
  return core::Int64{};
}

}  // namespace

Catalog::~Catalog() = default;

std::optional<std::string> Catalog::FindPipelineView(std::string_view) const {
  return std::nullopt;
}

std::string SpanText(SyntaqliteParser* p, SyntaqliteTextSpan span) {
  // syntaqlite has no text for an empty span, such as the name `""`.
  if (span.length == 0) {
    return "";
  }
  uint32_t len;
  const char* text = syntaqlite_parser_span_expanded_text(p, &span, &len);
  PERFETTO_CHECK(text != nullptr);
  std::string name(text, len);
  char quote = syntaqlite_span_quote_char(span);
  if (quote == 0 || quote == '[') {
    return name;
  }
  return base::ReplaceAll(name, std::string(2, quote), std::string(1, quote));
}

bool IsSpanPresent(SyntaqliteTextSpan span) {
  return span.length != 0 || syntaqlite_span_is_quoted(span);
}

Translator::Translator(SyntaqliteParser* p,
                       const NodeSourceFn& source,
                       const Catalog& c,
                       Surroundings* surroundings)
    : p_(p), source_(&source), catalog_(c), surroundings_(surroundings) {}

const pipeline::PipelineParam* Translator::Param(const std::string& name) {
  if (!surroundings_) {
    return nullptr;
  }
  auto named = [&name](const pipeline::PipelineParam& p) {
    return p.name == name;
  };
  std::vector<pipeline::PipelineParam>& params = surroundings_->params;
  auto it = std::find_if(params.begin(), params.end(), named);
  if (it != params.end()) {
    return &*it;
  }
  const std::vector<pipeline::PipelineParam>& bindable =
      surroundings_->bindable;
  auto bound = std::find_if(bindable.begin(), bindable.end(), named);
  if (bound == bindable.end()) {
    return nullptr;
  }
  params.push_back(*bound);
  return &params.back();
}

uint32_t Translator::ParamIndex(const pipeline::PipelineParam* param) const {
  return static_cast<uint32_t>(param - surroundings_->params.data());
}

base::StatusOr<ColumnId> Translator::Resolve(NameId name, uint32_t at) const {
  return Resolve(std::nullopt, name, at);
}

base::StatusOr<std::vector<Translator::ListedColumn>> Translator::ResolveList(
    uint32_t list) {
  std::vector<ListedColumn> out;
  if (!syntaqlite_node_is_present(list)) {
    return out;
  }
  const void* node = syntaqlite_parser_node(parser(), list);
  for (uint32_t i = 0; i < syntaqlite_list_count(node); ++i) {
    uint32_t item = syntaqlite_list_child_id(node, i);
    const auto* column = Node<SyntaqlitePerfettoPipeColumn>(parser(), item);
    std::optional<NameId> qualifier;
    if (IsSpanPresent(column->qualifier)) {
      qualifier = Name(column->qualifier);
    }
    NameId name = Name(column->name);
    std::optional<NameId> alias;
    if (IsSpanPresent(column->alias)) {
      alias = Name(column->alias);
    }
    ASSIGN_OR_RETURN(ColumnId id, Resolve(qualifier, name, item));
    if (std::none_of(out.begin(), out.end(), [id](const ListedColumn& c) {
          return c.column.id == id;
        })) {
      out.push_back({NamedColumn{alias.value_or(name), id}, item});
    }
  }
  return out;
}

std::vector<ColumnId> Translator::IdsOf(base::Span<const ListedColumn> listed) {
  std::vector<ColumnId> ids;
  ids.reserve(listed.size());
  for (const ListedColumn& c : listed) {
    ids.push_back(c.column.id);
  }
  return ids;
}

base::Status Translator::Unsupported(uint32_t at, std::string_view what) const {
  return Err(at, Error::kUnsupported, what);
}

base::Status Translator::Expected(uint32_t at, std::string_view what) const {
  return Err(at, Error::kExpected, what);
}

void Translator::Append(NamedColumn column,
                        uint32_t node,
                        bool qualified_only) {
  scope_.row.push_back({column, scope_.operation, node, qualified_only});
}

SqlSource Translator::SourceForNode(uint32_t node) const {
  return (*source_)(node);
}

void Translator::SetOperation(const char* operation) {
  scope_.operation = operation;
  scope_.window_functions = false;
}

void Translator::ReplaceRow(std::vector<RowColumn> row) {
  scope_.row = std::move(row);
}

void Translator::ExtendRow(std::vector<RowColumn> columns) {
  scope_.row.insert(scope_.row.end(), columns.begin(), columns.end());
}

void Translator::DropColumn(NameId name) {
  scope_.row.erase(std::remove_if(scope_.row.begin(), scope_.row.end(),
                                  [&](const RowColumn& column) {
                                    return !column.qualified_only &&
                                           Same(column.column.name, name);
                                  }),
                   scope_.row.end());
  RemoveAlias(name);
}

void Translator::RenameColumn(size_t at, NameId name, uint32_t node) {
  RowColumn& column = scope_.row[at];
  column.column.name = name;
  column.operation = scope_.operation;
  column.node = node;
}

void Translator::SetColumnValue(size_t at, ColumnId value, uint32_t node) {
  RowColumn& column = scope_.row[at];
  column.column.id = value;
  column.operation = scope_.operation;
  column.node = node;
  RemoveAlias(column.column.name);
}

void Translator::ClearAliases() {
  scope_.aliases.clear();
}

void Translator::AddAlias(Alias alias) {
  scope_.aliases.push_back(std::move(alias));
}

void Translator::AddAlias(NameId name, size_t first_column) {
  const std::vector<RowColumn>& row = scope_.row;
  AddAlias(
      {name,
       {row.begin() + static_cast<std::ptrdiff_t>(first_column), row.end()}});
}

void Translator::ReplaceAliasColumns(
    base::Span<const std::pair<ColumnId, ColumnId>> replaced) {
  for (Alias& alias : scope_.aliases) {
    std::vector<RowColumn> columns;
    for (RowColumn column : alias.columns) {
      auto it = std::find_if(
          replaced.begin(), replaced.end(),
          [&](const auto& pair) { return pair.first == column.column.id; });
      if (it != replaced.end()) {
        column.column.id = it->second;
        columns.push_back(std::move(column));
      }
    }
    alias.columns = std::move(columns);
  }
}

base::Status Translator::TranslateStage(uint32_t stage) {
  uint32_t tag = Node<SyntaqliteNode>(p_, stage)->tag;
  std::string unsupported;
  switch (tag) {
    case SYNTAQLITE_NODE_PERFETTO_PIPE_SOURCE:
      return TranslateFrom(this, stage);
    case SYNTAQLITE_NODE_PERFETTO_PIPE_SELECT:
      return TranslateSelect(this, stage);
    case SYNTAQLITE_NODE_PERFETTO_PIPE_EXTEND:
      return TranslateExtend(this, stage);
    case SYNTAQLITE_NODE_PERFETTO_PIPE_DROP:
      return TranslateDrop(this, stage);
    case SYNTAQLITE_NODE_PERFETTO_PIPE_RENAME:
      return TranslateRename(this, stage);
    case SYNTAQLITE_NODE_PERFETTO_PIPE_SET:
      return TranslateSet(this, stage);
    case SYNTAQLITE_NODE_PERFETTO_PIPE_AS:
      return TranslateAs(this, stage);
    case SYNTAQLITE_NODE_PERFETTO_PIPE_WHERE:
      return TranslateWhere(this, stage);
    case SYNTAQLITE_NODE_PERFETTO_PIPE_AGGREGATE:
      return TranslateAggregate(this, stage);
    case SYNTAQLITE_NODE_PERFETTO_PIPE_DISTINCT:
      return TranslateDistinct(this, stage);
    case SYNTAQLITE_NODE_PERFETTO_PIPE_JOIN:
      return TranslateJoin(this, stage);
    case SYNTAQLITE_NODE_PERFETTO_PIPE_ORDER_BY:
      return TranslateOrderBy(this, stage);
    case SYNTAQLITE_NODE_PERFETTO_PIPE_LIMIT:
      return TranslateLimit(this, stage);
    case SYNTAQLITE_NODE_PERFETTO_TREE_ACCUMULATE:
      return TranslateTreeAccumulate(this, stage);
    case SYNTAQLITE_NODE_PERFETTO_TREE_KEY_PATHS:
      return TranslateTreeKeyPaths(this, stage);
    case SYNTAQLITE_NODE_PERFETTO_TREE_MERGE_PATHS:
      return TranslateTreeMergePaths(this, stage);
    case SYNTAQLITE_NODE_PERFETTO_GRAPH_TREE:
      return TranslateGraphTree(this, stage);
    case SYNTAQLITE_NODE_PERFETTO_INTERVAL_INTERSECTION:
      return TranslateIntervalIntersect(this, stage);
    case SYNTAQLITE_NODE_PERFETTO_INTERVAL_FLATTEN:
      return TranslateIntervalFlatten(this, stage);
    case SYNTAQLITE_NODE_PERFETTO_INTERVAL_FILL_GAPS:
      return TranslateIntervalFillGaps(this, stage);
    case SYNTAQLITE_NODE_PERFETTO_INTERVAL_KEY_OVERLAPPING:
      return TranslateIntervalKeyOverlapping(this, stage);
    case SYNTAQLITE_NODE_PERFETTO_INTERVAL_MERGE_OVERLAPPING:
      return TranslateIntervalMergeOverlapping(this, stage);
    case SYNTAQLITE_NODE_PERFETTO_INTERVALS_FROM_EVENTS:
      return TranslateIntervalsFromEvents(this, stage);
    // Grammar-accepted stages that do not yet have execution support.
    case SYNTAQLITE_NODE_PERFETTO_TREE_FIND: {
      const auto* find = Node<SyntaqlitePerfettoTreeFind>(p_, stage);
      if (find->join_type != SYNTAQLITE_JOIN_TYPE_INNER &&
          find->join_type != SYNTAQLITE_JOIN_TYPE_LEFT) {
        SetOperation("TREE FIND");
        return Expected(stage, "INNER or LEFT before it");
      }
      unsupported = "TREE FIND";
      break;
    }
    case SYNTAQLITE_NODE_PERFETTO_TREE_FOLD:
      unsupported = Node<SyntaqlitePerfettoTreeFold>(p_, stage)->kind ==
                            SYNTAQLITE_PERFETTO_TREE_FOLD_KIND_CONTRACT
                        ? "TREE CONTRACT"
                        : "TREE ABSORB";
      break;
    case SYNTAQLITE_NODE_PERFETTO_TREE_PRUNE:
      unsupported = "TREE PRUNE";
      break;
    case SYNTAQLITE_NODE_PERFETTO_TREE_REPARENT:
      unsupported = "TREE REPARENT";
      break;
    case SYNTAQLITE_NODE_PERFETTO_TREE_MERGE_INTO_PARENT:
      unsupported = "TREE MERGE INTO PARENT";
      break;
    case SYNTAQLITE_NODE_PERFETTO_TREE_INVERT:
      unsupported = "TREE INVERT";
      break;
    case SYNTAQLITE_NODE_PERFETTO_TREE_EXPAND:
      unsupported = "TREE EXPAND";
      break;
    default: {
      std::string sql = (*source_)(stage).sql();
      unsupported = sql.substr(0, sql.find_first_of(" \n"));
      break;
    }
  }
  SetOperation("");
  return Unsupported(stage, unsupported);
}

base::Status Translator::Err(uint32_t at,
                             Error error,
                             std::string_view what,
                             const std::string& detail) const {
  struct Shape {
    const char* prefix;
    const char* suffix;
  };
  static constexpr Shape kShapes[] = {
      {"expected ", ""},
      {"", " is not supported yet"},
      {"no such column: '", "'"},
      {"column '", "' is ambiguous"},
      {"no such table alias: '", "'"},
  };
  const Shape& shape = kShapes[static_cast<size_t>(error)];
  // A stage the grammar accepts but no translator handles has no operation.
  const char* sep = *scope_.operation ? ": " : "";
  return (*source_)(at).AddTraceback(
      0, base::ErrStatus("%s%s%s%.*s%s%s", scope_.operation, sep, shape.prefix,
                         static_cast<int>(what.size()), what.data(),
                         shape.suffix, detail.c_str()));
}

std::string Translator::Origin(const RowColumn& column) const {
  NameId name = column.column.name;
  for (const Alias& alias : scope_.aliases) {
    for (const RowColumn& aliased : alias.columns) {
      if (aliased.column.id == column.column.id &&
          Same(aliased.column.name, name)) {
        return "`" + Text(alias.name) + "." + Text(name) + "`";
      }
    }
  }
  constexpr size_t kMaxLen = 48;
  std::string text = (*source_)(column.node).sql();
  size_t len = std::min(text.find('\n'), kMaxLen);
  if (len < text.size()) {
    text = text.substr(0, len) + "...";
  }
  return "`" + std::string(column.operation) + " " + text + "`";
}

std::string Translator::AmbiguousCandidates(
    base::Span<const RowColumn* const> matches) const {
  std::string candidates;
  for (const RowColumn* match : matches) {
    candidates += (candidates.empty() ? ": it could be " : " or ");
    candidates += Origin(*match);
  }
  return candidates;
}

const Translator::Alias* Translator::FindAlias(NameId name) const {
  for (const Alias& alias : scope_.aliases) {
    if (Same(alias.name, name)) {
      return &alias;
    }
  }
  return nullptr;
}

std::optional<ColumnId> Translator::FindColumn(
    base::Span<const NamedColumn> columns,
    NameId name) const {
  for (const NamedColumn& column : columns) {
    if (Same(column.name, name)) {
      return column.id;
    }
  }
  return std::nullopt;
}

void Translator::RemoveAlias(NameId name) {
  scope_.aliases.erase(
      std::remove_if(
          scope_.aliases.begin(), scope_.aliases.end(),
          [&](const Alias& alias) { return Same(alias.name, name); }),
      scope_.aliases.end());
}

base::Status Translator::NoSuchColumn(NameId name, uint32_t at) const {
  if (FindAlias(name)) {
    return Expected(at, "a column, but '" + Text(name) + "' is a table alias");
  }
  return Err(at, Error::kNoSuchColumn, Text(name));
}

base::StatusOr<size_t> Translator::FindInRow(NameId name, uint32_t at) const {
  std::vector<const RowColumn*> matches;
  size_t found = 0;
  for (size_t i = 0; i < scope_.row.size(); ++i) {
    if (!scope_.row[i].qualified_only &&
        Same(scope_.row[i].column.name, name)) {
      matches.push_back(&scope_.row[i]);
      found = i;
    }
  }
  if (matches.empty()) {
    return NoSuchColumn(name, at);
  }
  if (matches.size() > 1) {
    return Err(at, Error::kAmbiguousColumn, Text(name),
               AmbiguousCandidates(matches));
  }
  return found;
}

base::Status Translator::CheckListedOnce(std::vector<NameId>& seen,
                                         NameId name,
                                         uint32_t at) const {
  for (NameId other : seen) {
    if (Same(other, name)) {
      return Expected(at, "'" + Text(name) + "' to be listed only once");
    }
  }
  seen.push_back(name);
  return base::OkStatus();
}

base::StatusOr<ColumnId> Translator::Resolve(std::optional<NameId> qualifier,
                                             NameId name,
                                             uint32_t at) const {
  if (!qualifier) {
    ASSIGN_OR_RETURN(size_t i, FindInRow(name, at));
    return scope_.row[i].column.id;
  }
  const Alias* alias = FindAlias(*qualifier);
  std::vector<const RowColumn*> matches;
  if (alias) {
    for (const RowColumn& column : alias->columns) {
      if (Same(column.column.name, name)) {
        matches.push_back(&column);
      }
    }
  }
  if (matches.size() == 1) {
    return matches.front()->column.id;
  }
  std::string full_name = Text(*qualifier) + "." + Text(name);
  if (matches.empty()) {
    return Err(at, Error::kNoSuchColumn, full_name);
  }
  return Err(at, Error::kAmbiguousColumn, full_name,
             AmbiguousCandidates(matches));
}

base::StatusOr<ColumnId> Translator::ResolveColumnExpr(uint32_t expr) {
  const auto* node = Node<SyntaqliteNode>(p_, expr);
  if (node->tag != SYNTAQLITE_NODE_COLUMN_REF) {
    return Unsupported(expr, "an expression other than a column");
  }
  const SyntaqliteColumnRef& ref = node->column_ref;
  if (IsSpanPresent(ref.schema)) {
    return Unsupported(expr, "a schema-qualified column");
  }
  std::optional<NameId> table;
  if (IsSpanPresent(ref.table)) {
    table = Name(ref.table);
  }
  return Resolve(table, Name(ref.column), expr);
}

base::StatusOr<Builder::AggregateItem> Translator::TranslateAggregateCall(
    uint32_t expr,
    const SyntaqliteFunctionCall& call,
    NameId name) {
  std::string function = base::ToUpper(SpanText(p_, call.func_name));
  // Any of the functions of this name, which read as many columns.
  const core::exec::AggregateFunction* like = core::exec::FindAggregateFunction(
      function, /*reads_columns=*/!call.flags.bits.star);
  if (!like) {
    return core::exec::FindAggregateFunction(function, /*reads_columns=*/true)
               ? Expected(expr, "a column name, not *")
               : Unsupported(expr, "aggregate " + function);
  }
  ASSIGN_OR_RETURN(
      base::Span<const uint32_t> args,
      CallArguments(this, expr, call, function, like->arguments()));
  std::optional<uint32_t> constant = like->arguments().constant;
  Builder::AggregateItem item;
  item.name = name;
  std::vector<core::StorageType> types;
  uint32_t string_arg = expr;
  for (uint32_t i = 0; i < args.size(); ++i) {
    uint32_t arg = args[i];
    if (i == constant) {
      ASSIGN_OR_RETURN(item.constant, TranslateLiteral(this, arg));
      continue;
    }
    ASSIGN_OR_RETURN(ColumnId column, ResolveColumnExpr(arg));
    item.columns.push_back(column);
    types.push_back(AggregateInputType(ColumnType(column)));
    if (types.back().Is<core::String>()) {
      string_arg = arg;
    }
  }
  item.function = core::exec::FindAggregateOverload(function, types);
  if (!item.function) {
    return Expected(string_arg, "a number for " + function + ", not a string");
  }
  return item;
}

base::StatusOr<Translator::TranslatedAggregates>
Translator::TranslateAggregateList(uint32_t list_id) {
  const auto* list = Node<SyntaqlitePerfettoAggregateList>(p_, list_id);
  uint32_t count = syntaqlite_list_count(list);
  TranslatedAggregates out;
  out.items.reserve(count);
  out.nodes.reserve(count);
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t agg_id = syntaqlite_list_child_id(list, i);
    const auto* agg = Node<SyntaqlitePerfettoAggregate>(p_, agg_id);
    const auto* node = Node<SyntaqliteNode>(p_, agg->expr);
    if (node->tag != SYNTAQLITE_NODE_FUNCTION_CALL) {
      return Expected(agg->expr, "an aggregate like SUM(column)");
    }
    const SyntaqliteFunctionCall& call = node->function_call;
    if (syntaqlite_node_is_present(call.over_clause)) {
      return Unsupported(call.over_clause, "OVER");
    }
    ASSIGN_OR_RETURN(Builder::AggregateItem item,
                     TranslateAggregateCall(agg->expr, call, Name(agg->name)));
    out.items.push_back(std::move(item));
    out.nodes.push_back(agg_id);
  }
  return out;
}

base::Status Translator::TranslatePipeline(uint32_t pipeline) {
  const auto& n = Node<SyntaqliteNode>(p_, pipeline)->perfetto_pipeline;
  if (syntaqlite_node_is_present(n.intersection)) {
    RETURN_IF_ERROR(TranslateStage(n.intersection));
  } else if (syntaqlite_node_is_present(n.graph)) {
    RETURN_IF_ERROR(TranslateStage(n.graph));
  } else {
    RETURN_IF_ERROR(TranslateStage(n.from));
  }
  if (!syntaqlite_node_is_present(n.stages)) {
    return base::OkStatus();
  }
  const auto* stages = Node<SyntaqlitePerfettoPipeStageList>(p_, n.stages);
  uint32_t count = syntaqlite_list_count(stages);
  for (uint32_t i = 0; i < count; i++) {
    RETURN_IF_ERROR(TranslateStage(syntaqlite_list_child_id(stages, i)));
  }
  return base::OkStatus();
}

std::vector<NamedColumn> Translator::VisibleColumns() const {
  std::vector<NamedColumn> columns;
  for (const RowColumn& column : scope_.row) {
    if (!column.qualified_only) {
      columns.push_back(column.column);
    }
  }
  return columns;
}

PreparedStatement Translator::Finish() {
  std::vector<NamedColumn> visible = VisibleColumns();
  if (surroundings_) {
    const PushedFilters& pushed = surroundings_->pushed;
    auto first = static_cast<uint32_t>(surroundings_->params.size());
    std::vector<pipeline::Expr> conjuncts;
    for (uint32_t i = 0; i < pushed.conditions.size(); ++i) {
      const PushedFilters::Condition& c = pushed.conditions[i];
      PERFETTO_CHECK(c.output < visible.size());
      conjuncts.push_back(pipeline::MakePredicate(
          visible[c.output].id, c.op, {pipeline::Literal::Bound(first + i)}));
    }
    // Before Finish, which moves the conditions down to the scans.
    if (!conjuncts.empty()) {
      root_ = builder_.Where(root_, std::move(conjuncts));
    }
    if (pushed.limit >= 0 || pushed.offset > 0) {
      root_ = builder_.Limit(root_, pushed.limit, pushed.offset);
    }
  }
  return builder_.Finish(root_, visible);
}

base::StatusOr<Builder::ScanResult> Translator::TranslateSubpipeline(
    uint32_t pipeline) {
  Scope outer = std::exchange(scope_, Scope{});
  Builder::Relation outer_root = root_;
  base::Status status = TranslatePipeline(pipeline);
  Builder::ScanResult out{root_, VisibleColumns()};
  scope_ = std::move(outer);
  root_ = outer_root;
  RETURN_IF_ERROR(status);
  return out;
}

base::StatusOr<Builder::ScanResult> Translator::TranslateView(
    const std::string& text) {
  std::unique_ptr<SyntaqliteParser, void (*)(SyntaqliteParser*)> parser(
      syntaqlite_parser_create_perfetto(nullptr), &syntaqlite_parser_destroy);
  PERFETTO_CHECK(parser);
  PERFETTO_CHECK(syntaqlite_parser_set_collect_node_extents(parser.get(), 1) ==
                 0);
  syntaqlite_parser_reset(parser.get(), text.data(),
                          static_cast<uint32_t>(text.size()));
  SqlSource sql = SqlSource::FromTraceProcessorImplementation(text);
  // The text was a pipeline once, so only fails to parse if it is not one.
  if (syntaqlite_parser_next(parser.get()) != SYNTAQLITE_PARSE_OK) {
    return sql.AddTraceback(0, base::ErrStatus("Expected a pipeline"));
  }
  SyntaqliteParser* p = parser.get();
  NodeSourceFn source = [p, &sql](uint32_t node) {
    uint32_t len = 0;
    uint32_t offset = 0;
    syntaqlite_parser_node_text(p, node, &len, &offset);
    return sql.Substr(offset, len);
  };
  SyntaqliteParser* outer_parser = std::exchange(p_, p);
  const NodeSourceFn* outer_source = std::exchange(source_, &source);
  Surroundings* outer_surroundings = std::exchange(surroundings_, nullptr);
  auto out = TranslateSubpipeline(syntaqlite_result_root(p));
  p_ = outer_parser;
  source_ = outer_source;
  surroundings_ = outer_surroundings;
  return out;
}

base::StatusOr<PreparedStatement> Translate(SyntaqliteParser* parser,
                                            uint32_t pipeline,
                                            const NodeSourceFn& source,
                                            const Catalog& catalog,
                                            Surroundings* surroundings) {
  Translator translator(parser, source, catalog, surroundings);
  RETURN_IF_ERROR(translator.TranslatePipeline(pipeline));
  return translator.Finish();
}

}  // namespace perfetto::trace_processor::pipesql
