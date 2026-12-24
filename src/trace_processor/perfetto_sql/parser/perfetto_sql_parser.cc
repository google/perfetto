/*
 * Copyright (C) 2023 The Android Open Source Project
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

#include "src/trace_processor/perfetto_sql/parser/perfetto_sql_parser.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/ext/base/no_destructor.h"
#include "perfetto/ext/base/status_macros.h"
#include "perfetto/ext/base/status_or.h"
#include "perfetto/ext/base/string_utils.h"
#include "perfetto/ext/base/string_view.h"
#include "src/perfetto_sql/intrinsic_macro_expansion.h"
#include "src/perfetto_sql/syntaqlite/syntaqlite_perfetto.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/perfetto_sql/parser/function_util.h"
#include "src/trace_processor/perfetto_sql/pipeline/pipeline_sql.h"
#include "src/trace_processor/perfetto_sql/pipeline/prepared_statement.h"
#include "src/trace_processor/perfetto_sql/pipesql/translator.h"
#include "src/trace_processor/sqlite/sql_source.h"
#include "src/trace_processor/util/sort.h"
#include "src/trace_processor/util/sql_argument.h"

namespace perfetto::trace_processor {

namespace {

using Macro = PerfettoSqlParser::Macro;
using Statement = PerfettoSqlParser::Statement;

std::string SpanText(SyntaqliteParser* p, SyntaqliteTextSpan span) {
  uint32_t len;
  const char* text = syntaqlite_parser_span_expanded_text(p, &span, &len);
  PERFETTO_CHECK(text != nullptr);
  return {text, len};
}

base::StatusOr<std::vector<sql_argument::ArgumentDefinition>> BuildArgDefs(
    SyntaqliteParser* p,
    uint32_t list_id) {
  std::vector<sql_argument::ArgumentDefinition> result;
  if (!syntaqlite_node_is_present(list_id))
    return result;

  const auto* list = static_cast<const SyntaqlitePerfettoArgDefList*>(
      syntaqlite_parser_node(p, list_id));
  uint32_t count = syntaqlite_list_count(list);
  for (uint32_t i = 0; i < count; i++) {
    const auto* item = static_cast<const SyntaqlitePerfettoArgDef*>(
        syntaqlite_list_child(p, list, i));

    const auto* name_node = static_cast<const SyntaqliteNode*>(
        syntaqlite_parser_node(p, item->arg_name));
    std::string name = "$" + SpanText(p, name_node->ident_name.source);

    std::string type_str = SpanText(p, item->arg_type);
    // For JOINID(table.col) syntax, strip the hint suffix before type lookup.
    auto paren = type_str.find('(');
    if (paren != std::string::npos)
      type_str = type_str.substr(0, paren);
    auto type = sql_argument::ParseType(base::StringView(type_str));
    if (!type)
      return base::ErrStatus("Unknown argument type: %s", type_str.c_str());

    bool is_variadic = item->is_variadic == SYNTAQLITE_BOOL_TRUE;
    result.emplace_back(std::move(name), *type, is_variadic);
  }
  return result;
}

base::StatusOr<PerfettoSqlParser::CreateFunction::Returns> BuildReturnType(
    SyntaqliteParser* p,
    uint32_t rt_id) {
  const auto* rt = static_cast<const SyntaqlitePerfettoReturnType*>(
      syntaqlite_parser_node(p, rt_id));

  PerfettoSqlParser::CreateFunction::Returns result;
  if (rt->kind == SYNTAQLITE_PERFETTO_RETURN_KIND_TABLE) {
    result.is_table = true;
    auto cols = BuildArgDefs(p, rt->table_columns);
    if (!cols.ok())
      return cols.status();
    result.table_columns = std::move(*cols);
  } else {
    result.is_table = false;
    std::string type_str = SpanText(p, rt->scalar_type);
    auto type = sql_argument::ParseType(base::StringView(type_str));
    if (!type)
      return base::ErrStatus("Unknown return type: %s", type_str.c_str());
    result.scalar_type = *type;
  }
  return result;
}

// ---------------------------------------------------------------------------
// Rewrite tree -> SqlSource
// ---------------------------------------------------------------------------

// The macro rewrites syntaqlite recorded for a statement, as a tree, taken
// when it is constructed. Gives the SqlSource of any AST node with them
// applied; the SqlSources nest like the rewrites, so SQLite errors trace back
// through every expansion to where the user wrote the text.
class RewriteTree {
 public:
  // `stmt_doc_offset` is where the statement starts in `stmt`; syntaqlite
  // reports offsets relative to the statement.
  RewriteTree(SyntaqliteParser* p,
              const SqlSource& stmt,
              uint32_t stmt_doc_offset,
              const base::FlatHashMap<std::string, Macro>& macros)
      : p_(p), stmt_(stmt), stmt_doc_offset_(stmt_doc_offset), macros_(macros) {
    uint32_t total = syntaqlite_result_rewrite_count(p_);
    no_macros_ = (total == 0);
    children_.resize(total);
    for (uint32_t i = 0; i < total; i++) {
      auto r = syntaqlite_result_rewrite_at(p_, i);
      no_node_expansions_ &= r.kind != SYNTAQLITE_REWRITE_NODE_EXPANSION;
      if (r.parent_idx == SYNTAQLITE_REWRITE_PARENT_SOURCE) {
        source_rooted_.push_back(i);
      } else {
        children_[r.parent_idx].push_back(i);
      }
    }
  }

  // Returns a SqlSource for the AST subtree rooted at `node_id`, with any
  // macro rewrites that fall within its range applied. Returns std::nullopt
  // if the node has no recorded extent.
  std::optional<SqlSource> NodeSource(uint32_t node_id) const {
    uint32_t len = 0;
    uint32_t stmt_off = 0;
    if (syntaqlite_parser_node_text(p_, node_id, &len, &stmt_off) == nullptr)
      return std::nullopt;
    SqlSource base = stmt_.Substr(stmt_off + stmt_doc_offset_, len);
    // No-macros parses can skip the per-node macro-free check.
    if (no_macros_)
      return base;
    // A node expansion feeds no tokens back, so a macro-free node can still
    // contain one.
    if (no_node_expansions_ && syntaqlite_node_is_macro_free(p_, node_id))
      return base;
    return ApplyChildrenInRange(std::move(base), source_rooted_, stmt_off, len);
  }

 private:
  struct RewriteItem {
    uint32_t start;  // in base-SqlSource coordinates
    uint32_t end;    // exclusive, in base-SqlSource coordinates
    SqlSource replacement;
  };

  // Returns `base` with every rewrite in `children` whose call site lies
  // inside [range_offset, range_offset + range_length) applied to it
  // (translated into base-local coordinates).  Shared by every caller that
  // works in `call_offset`-based coordinates: the authored source range,
  // an intrinsic's expansion buffer, and a $param arg's expansion range.
  //
  // Relies on syntaqlite's guarantee that siblings in the rewrite tree are
  // reported in source order, so the filtered items end up pre-sorted by
  // `call_offset` and can be fed straight to the Rewriter.
  SqlSource ApplyChildrenInRange(SqlSource base,
                                 const std::vector<uint32_t>& children,
                                 uint32_t range_offset,
                                 uint32_t range_length) const {
    std::vector<RewriteItem> items;
    for (uint32_t idx : children) {
      auto c = syntaqlite_result_rewrite_at(p_, idx);
      if (c.call_offset < range_offset)
        continue;
      if (c.call_offset + c.call_length > range_offset + range_length)
        continue;
      uint32_t local = c.call_offset - range_offset;
      items.push_back({local, local + c.call_length, BuildForRewrite(idx)});
    }
    return ApplyRewrites(std::move(base), std::move(items));
  }

  // Recursive case: the expansion of a single macro rewrite.
  SqlSource BuildForRewrite(uint32_t idx) const {
    auto r = syntaqlite_result_rewrite_at(p_, idx);
    std::string_view name(r.name, r.name_len);
    const Macro* m =
        r.kind == SYNTAQLITE_REWRITE_MACRO_CALL ? macros_.Find(name) : nullptr;
    if (m)
      return BuildForUserMacro(idx, *m);
    // Intrinsic macro: no authored body, so work directly in expansion
    // coordinates. The base is the expansion text and children already
    // carry call_offsets into that buffer.
    return ApplyChildrenInRange(
        SqlSource::FromMacroExpansion(std::string(r.expansion, r.expansion_len),
                                      std::string(name)),
        children_[idx], 0, r.expansion_len);
  }

  // A user-defined macro has an authored body (macro->sql) with `$param`
  // placeholders. Two kinds of rewrites apply, both in body coordinates:
  //   1. Nested calls that appear *literally* in the body. Children whose
  //      body_call_length is SYNTAQLITE_MACRO_BODY_CALL_ARG_INTERNAL came
  //      from a substituted arg and will be handled by BuildForArg when
  //      its segment is processed.
  //   2. `$param` substitution segments. A segment whose body range is
  //      contained by a literal nested call is dropped: that call's
  //      expansion already pulled the arg text through, and emitting an
  //      overlapping rewrite would violate Rewriter's invariant.
  SqlSource BuildForUserMacro(uint32_t idx, const Macro& m) const {
    std::vector<RewriteItem> items;
    for (uint32_t cidx : children_[idx]) {
      auto c = syntaqlite_result_rewrite_at(p_, cidx);
      if (c.body_call_length == SYNTAQLITE_MACRO_BODY_CALL_ARG_INTERNAL)
        continue;
      items.push_back({c.body_call_offset,
                       c.body_call_offset + c.body_call_length,
                       BuildForRewrite(cidx)});
    }
    uint32_t seg_count = syntaqlite_macro_rewrite_arg_segment_count(p_, idx);
    for (uint32_t si = 0; si < seg_count; si++) {
      auto seg = syntaqlite_macro_rewrite_arg_segment_at(p_, idx, si);
      bool subsumed = false;
      for (const auto& it : items) {
        if (seg.body_offset >= it.start &&
            seg.body_offset + seg.body_length <= it.end) {
          subsumed = true;
          break;
        }
      }
      if (subsumed)
        continue;
      items.push_back({seg.body_offset, seg.body_offset + seg.body_length,
                       BuildForArg(idx, seg)});
    }
    // This is the only ApplyRewrites caller whose items aren't already in
    // `start` order: we concatenated literal body calls and $param segments,
    // each internally sorted but interleaved relative to each other.
    SortByKey(items.begin(), items.end(),
              [](const RewriteItem& item) { return item.start; });
    return ApplyRewrites(m.sql, std::move(items));
  }

  // The SqlSource for one `$param` substitution: the arg's authored text,
  // with any of the parent's nested calls that happen to fall inside the
  // substituted region applied on top.
  SqlSource BuildForArg(uint32_t parent_idx,
                        const SyntaqliteMacroArgSegment& seg) const {
    return ApplyChildrenInRange(
        AuthoredSourceOf(seg.origin_parent_idx, seg.origin_offset,
                         seg.origin_length),
        children_[parent_idx], seg.expansion_offset, seg.expansion_length);
  }

  // Returns the SqlSource for the byte range [offset, offset+length) inside
  // `parent`'s text (`parent` is either SYNTAQLITE_REWRITE_PARENT_SOURCE or
  // a rewrite index).
  //
  // If that range lies inside a `$param` substitution of `parent`, the arg
  // text was pasted in from somewhere else - we recurse into the segment's
  // own origin instead of claiming it was authored inside `parent`.  This
  // keeps error tracebacks pointing at the location the user actually
  // typed the text, rather than a macro expansion buffer it flowed
  // through.
  SqlSource AuthoredSourceOf(uint32_t parent,
                             uint32_t offset,
                             uint32_t length) const {
    if (parent == SYNTAQLITE_REWRITE_PARENT_SOURCE)
      return stmt_.Substr(offset + stmt_doc_offset_, length);
    uint32_t seg_count = syntaqlite_macro_rewrite_arg_segment_count(p_, parent);
    for (uint32_t i = 0; i < seg_count; i++) {
      auto s = syntaqlite_macro_rewrite_arg_segment_at(p_, parent, i);
      if (offset >= s.expansion_offset &&
          offset + length <= s.expansion_offset + s.expansion_length) {
        return AuthoredSourceOf(s.origin_parent_idx,
                                s.origin_offset + (offset - s.expansion_offset),
                                length);
      }
    }
    // Literal text in `parent`'s body - not from any $param.
    auto r = syntaqlite_result_rewrite_at(p_, parent);
    return SqlSource::FromMacroExpansion(
        std::string(r.expansion + offset, length),
        std::string(r.name, r.name_len));
  }

  // Applies `items` on top of `base`.  Items must already be sorted by
  // `start` and non-overlapping; the sort lives at the (single) call site
  // that can produce unsorted input.
  static SqlSource ApplyRewrites(SqlSource base,
                                 std::vector<RewriteItem> items) {
    if (items.empty())
      return base;
    // A rewrite inside another, like a macro call inside an expanded node, is
    // replaced with it: the outer one wins.
    std::stable_sort(items.begin(), items.end(),
                     [](const RewriteItem& a, const RewriteItem& b) {
                       return a.start < b.start ||
                              (a.start == b.start && a.end > b.end);
                     });
    SqlSource::Rewriter rw(std::move(base));
    uint32_t done = 0;
    for (auto& it : items) {
      if (it.start < done) {
        PERFETTO_DCHECK(it.end <= done);
        continue;
      }
      done = it.end;
      rw.Rewrite(it.start, it.end, std::move(it.replacement));
    }
    return std::move(rw).Build();
  }

  SyntaqliteParser* p_;
  const SqlSource& stmt_;
  uint32_t stmt_doc_offset_;
  const base::FlatHashMap<std::string, Macro>& macros_;
  // Zero macros in the whole parse — lets NodeSource fast-path.
  bool no_macros_ = true;
  bool no_node_expansions_ = true;
  // children_[parent_idx] = rewrite indices whose `parent_idx` equals that.
  std::vector<std::vector<uint32_t>> children_;
  // Rewrites whose parent is SYNTAQLITE_REWRITE_PARENT_SOURCE.
  std::vector<uint32_t> source_rooted_;
};

SqlSource NodeSource(const RewriteTree& rb, uint32_t node_id) {
  auto s = rb.NodeSource(node_id);
  PERFETTO_CHECK(s.has_value());
  return std::move(*s);
}

// ---------------------------------------------------------------------------
// Per-statement dispatch (syntaqlite path)
// ---------------------------------------------------------------------------

// Document-relative byte offset of the statement currently held by `p`,
// or 0 when the parser hasn't started a statement yet (e.g. tokenizer
// error before any statement boundary was found).  Every layer-0 offset
// syntaqlite emits for the current statement is measured from this
// position within the bound source.
uint32_t CurrentStatementDocOffset(SyntaqliteParser* p) {
  uint32_t doc_offset = 0;
  syntaqlite_parser_text(p, &doc_offset, nullptr);
  return doc_offset;
}

bool IsPipeline(SyntaqliteParser* p, uint32_t id) {
  if (!syntaqlite_node_is_present(id)) {
    return false;
  }
  const auto* node =
      static_cast<const SyntaqliteNode*>(syntaqlite_parser_node(p, id));
  return node->tag == SYNTAQLITE_NODE_PERFETTO_PIPELINE;
}

base::StatusOr<pipeline::PreparedStatement> TranslatePipeline(
    SyntaqliteParser* p,
    const RewriteTree& rb,
    const pipesql::Catalog* catalog,
    uint32_t pipeline_id,
    pipesql::Surroundings* surroundings = nullptr) {
  if (!catalog) {
    return NodeSource(rb, pipeline_id)
        .AddTraceback(0, base::ErrStatus("Pipelines are not enabled; set "
                                         "`PERFETTO PRAGMA pipelines = 1`"));
  }
  return pipesql::Translate(
      p, pipeline_id, [&rb](uint32_t node) { return NodeSource(rb, node); },
      *catalog, surroundings);
}

// The parameters the statement being parsed binds: the arguments of the
// function it creates. Its pipelines are expanded once it is whole, so its root
// is known.
std::vector<pipeline::PipelineParam> StatementParams(SyntaqliteParser* p) {
  std::vector<pipeline::PipelineParam> params;
  uint32_t root = syntaqlite_result_root(p);
  if (!syntaqlite_node_is_present(root)) {
    return params;
  }
  const auto* node =
      static_cast<const SyntaqliteNode*>(syntaqlite_parser_node(p, root));
  if (node->tag != SYNTAQLITE_NODE_CREATE_PERFETTO_FUNCTION_STMT) {
    return params;
  }
  // Arguments it cannot build fail the statement when it is parsed.
  auto args = BuildArgDefs(p, node->create_perfetto_function_stmt.args);
  if (!args.ok()) {
    return params;
  }
  for (const sql_argument::ArgumentDefinition& arg : *args) {
    std::optional<core::StorageType> type;
    switch (arg.type()) {
      case sql_argument::Type::kBool:
      case sql_argument::Type::kLong:
        type = core::Int64{};
        break;
      case sql_argument::Type::kDouble:
        type = core::Double{};
        break;
      case sql_argument::Type::kString:
        type = core::String{};
        break;
      case sql_argument::Type::kBytes:
      case sql_argument::Type::kAny:
        break;
    }
    params.push_back({arg.dollar_name().ToStdString(), type});
  }
  return params;
}

// A pipeline of the statement being parsed, once expanded.
struct ExpandedPipeline {
  // As written.
  std::string text;
  perfetto_sql::analysis::PipelineShape shape;
  std::optional<pipeline::PreparedStatement> statement;
};
using ExpandedPipelines = base::FlatHashMap<uint32_t, ExpandedPipeline>;

// The pipeline at `node`, compiled, if it is one.
std::optional<pipeline::PreparedStatement> TakePipeline(
    ExpandedPipelines* pipelines,
    uint32_t node) {
  ExpandedPipeline* expanded = pipelines->Find(node);
  return expanded ? std::move(expanded->statement) : std::nullopt;
}

base::StatusOr<Statement> ParseCreateTable(
    SyntaqliteParser* p,
    const RewriteTree& rb,
    const SyntaqliteCreatePerfettoTableStmt& n,
    ExpandedPipelines* pipelines) {
  if (syntaqlite_node_is_present(n.table_impl)) {
    const auto* impl_node = static_cast<const SyntaqlitePerfettoTableImpl*>(
        syntaqlite_parser_node(p, n.table_impl));
    std::string impl_name = SpanText(p, impl_node->name);
    if (!base::CaseInsensitiveEqual(impl_name, "dataframe"))
      return base::ErrStatus("Invalid table implementation '%s'",
                             impl_name.c_str());
  }
  ASSIGN_OR_RETURN(auto schema, BuildArgDefs(p, n.schema));
  PerfettoSqlParser::CreateTable::Body body = NodeSource(rb, n.select);
  if (auto pipeline = TakePipeline(pipelines, n.select)) {
    body = std::move(*pipeline);
  }
  return Statement(PerfettoSqlParser::CreateTable{
      n.or_replace == SYNTAQLITE_BOOL_TRUE,
      SpanText(p, n.table_name),
      std::move(schema),
      std::move(body),
  });
}

base::StatusOr<Statement> ParseCreateView(
    SyntaqliteParser* p,
    const RewriteTree& rb,
    const SyntaqliteCreatePerfettoViewStmt& n,
    const ExpandedPipelines& pipelines) {
  ASSIGN_OR_RETURN(auto schema, BuildArgDefs(p, n.schema));
  std::string name = SpanText(p, n.view_name);
  SqlSource select_sql = NodeSource(rb, n.select);
  const ExpandedPipeline* pipeline = pipelines.Find(n.select);
  SqlSource create_view_sql = SqlSource::FromTraceProcessorImplementation(
      "CREATE VIEW " + name + " AS " + select_sql.sql());
  return Statement(PerfettoSqlParser::CreateView{
      n.or_replace == SYNTAQLITE_BOOL_TRUE,
      std::move(name),
      std::move(schema),
      std::move(select_sql),
      std::move(create_view_sql),
      pipeline ? std::make_optional(pipeline->text) : std::nullopt,
  });
}

base::StatusOr<Statement> ParseCreateFunction(
    SyntaqliteParser* p,
    const RewriteTree& rb,
    const SyntaqliteCreatePerfettoFunctionStmt& n) {
  ASSIGN_OR_RETURN(auto args, BuildArgDefs(p, n.args));
  for (const auto& arg : args) {
    if (arg.is_variadic()) {
      return base::ErrStatus(
          "Variadic arguments are only allowed in delegate functions (use "
          "DELEGATES TO instead of AS)");
    }
  }
  ASSIGN_OR_RETURN(auto returns, BuildReturnType(p, n.return_type));
  return Statement(PerfettoSqlParser::CreateFunction{
      n.or_replace == SYNTAQLITE_BOOL_TRUE,
      FunctionPrototype{SpanText(p, n.function_name), std::move(args)},
      std::move(returns),
      NodeSource(rb, n.select),
      "",
      std::nullopt,
  });
}

base::StatusOr<Statement> ParseCreateDelegatingFunction(
    SyntaqliteParser* p,
    const SyntaqliteCreatePerfettoDelegatingFunctionStmt& n) {
  ASSIGN_OR_RETURN(auto args, BuildArgDefs(p, n.args));
  // Variadic argument, if present, must be the last in the list.
  for (uint32_t i = 0; i + 1 < args.size(); ++i) {
    if (args[i].is_variadic())
      return base::ErrStatus("Variadic argument must be the last argument");
  }
  ASSIGN_OR_RETURN(auto returns, BuildReturnType(p, n.return_type));
  return Statement(PerfettoSqlParser::CreateFunction{
      n.or_replace == SYNTAQLITE_BOOL_TRUE,
      FunctionPrototype{SpanText(p, n.function_name), std::move(args)},
      std::move(returns),
      SqlSource::FromTraceProcessorImplementation(""),
      "",
      SpanText(p, n.delegate_to),
  });
}

base::StatusOr<Statement> ParsePragma(SyntaqliteParser* p,
                                      const SyntaqlitePerfettoPragmaStmt& n) {
  std::string name = SpanText(p, n.name);
  const auto* value =
      static_cast<const SyntaqliteNode*>(syntaqlite_parser_node(p, n.value));
  if (value->tag != SYNTAQLITE_NODE_LITERAL ||
      value->literal.literal_type != SYNTAQLITE_LITERAL_TYPE_INTEGER) {
    return base::ErrStatus("PERFETTO PRAGMA %s: expected a whole number",
                           name.c_str());
  }
  std::optional<int64_t> parsed =
      base::StringToInt64(SpanText(p, value->literal.source));
  if (!parsed) {
    return base::ErrStatus("PERFETTO PRAGMA %s: '%s' does not fit a number",
                           name.c_str(),
                           SpanText(p, value->literal.source).c_str());
  }
  return Statement(PerfettoSqlParser::Pragma{std::move(name), *parsed});
}

Statement ParseCreateIndex(SyntaqliteParser* p,
                           const SyntaqliteCreatePerfettoIndexStmt& n) {
  std::vector<std::string> col_names;
  if (syntaqlite_node_is_present(n.columns)) {
    const auto* list = static_cast<const SyntaqlitePerfettoIndexedColumnList*>(
        syntaqlite_parser_node(p, n.columns));
    uint32_t count = syntaqlite_list_count(list);
    for (uint32_t i = 0; i < count; i++) {
      const auto* col = static_cast<const SyntaqlitePerfettoIndexedColumn*>(
          syntaqlite_list_child(p, list, i));
      col_names.push_back(SpanText(p, col->column_name));
    }
  }
  return PerfettoSqlParser::CreateIndex{
      n.or_replace == SYNTAQLITE_BOOL_TRUE,
      SpanText(p, n.index_name),
      SpanText(p, n.table_name),
      std::move(col_names),
  };
}

Statement ParseCreateMacro(SyntaqliteParser* p,
                           const SqlSource& stmt,
                           uint32_t stmt_doc_offset,
                           const SyntaqliteCreatePerfettoMacroStmt& n) {
  // Macro definitions can't appear inside macro expansions, so every span
  // on this statement lives in the original source - slicing `stmt`
  // directly keeps line/col information intact for error messages.  The
  // spans carry statement-relative offsets, shifted back to document
  // coordinates by `stmt_doc_offset`.
  auto span_src = [&](SyntaqliteTextSpan s) {
    return stmt.Substr(s.offset + stmt_doc_offset, s.length);
  };
  std::vector<std::pair<SqlSource, SqlSource>> args;
  if (syntaqlite_node_is_present(n.args)) {
    const auto* list = static_cast<const SyntaqlitePerfettoMacroArgList*>(
        syntaqlite_parser_node(p, n.args));
    uint32_t count = syntaqlite_list_count(list);
    for (uint32_t i = 0; i < count; i++) {
      const auto* arg = static_cast<const SyntaqlitePerfettoMacroArg*>(
          syntaqlite_list_child(p, list, i));
      PERFETTO_CHECK(syntaqlite_span_is_macro_free(&arg->arg_name));
      PERFETTO_CHECK(syntaqlite_span_is_macro_free(&arg->arg_type));
      args.emplace_back(span_src(arg->arg_name), span_src(arg->arg_type));
    }
  }
  PERFETTO_CHECK(syntaqlite_span_is_macro_free(&n.macro_name));
  PERFETTO_CHECK(syntaqlite_span_is_macro_free(&n.return_type));
  PERFETTO_CHECK(syntaqlite_span_is_macro_free(&n.body));
  return PerfettoSqlParser::CreateMacro{
      n.or_replace == SYNTAQLITE_BOOL_TRUE,
      span_src(n.macro_name),
      std::move(args),
      span_src(n.return_type),
      span_src(n.body),
  };
}

base::StatusOr<Statement> ParseStatement(SyntaqliteParser* p,
                                         const RewriteTree& rb,
                                         const SqlSource& stmt,
                                         uint32_t stmt_doc_offset,
                                         const SyntaqliteNode* node,
                                         ExpandedPipelines* pipelines) {
  // Cast to int to suppress -Wswitch-enum: we intentionally handle only
  // Perfetto-dialect node types; all SQLite statement types fall through to
  // the default case and are returned as SqliteSql{}.
  switch (static_cast<int>(node->tag)) {
    case SYNTAQLITE_NODE_CREATE_PERFETTO_TABLE_STMT:
      return ParseCreateTable(p, rb, node->create_perfetto_table_stmt,
                              pipelines);
    case SYNTAQLITE_NODE_CREATE_PERFETTO_VIEW_STMT:
      return ParseCreateView(p, rb, node->create_perfetto_view_stmt,
                             *pipelines);
    case SYNTAQLITE_NODE_CREATE_PERFETTO_FUNCTION_STMT:
      return ParseCreateFunction(p, rb, node->create_perfetto_function_stmt);
    case SYNTAQLITE_NODE_CREATE_PERFETTO_DELEGATING_FUNCTION_STMT:
      return ParseCreateDelegatingFunction(
          p, node->create_perfetto_delegating_function_stmt);
    case SYNTAQLITE_NODE_CREATE_PERFETTO_INDEX_STMT:
      return ParseCreateIndex(p, node->create_perfetto_index_stmt);
    case SYNTAQLITE_NODE_CREATE_PERFETTO_MACRO_STMT:
      return ParseCreateMacro(p, stmt, stmt_doc_offset,
                              node->create_perfetto_macro_stmt);
    case SYNTAQLITE_NODE_INCLUDE_PERFETTO_MODULE_STMT:
      return Statement(PerfettoSqlParser::Include{
          SpanText(p, node->include_perfetto_module_stmt.module_name),
      });
    case SYNTAQLITE_NODE_PERFETTO_PRAGMA_STMT:
      return ParsePragma(p, node->perfetto_pragma_stmt);
    case SYNTAQLITE_NODE_PERFETTO_PIPELINE: {
      auto statement = TakePipeline(pipelines, syntaqlite_result_root(p));
      PERFETTO_CHECK(statement);
      return Statement(PerfettoSqlParser::Pipeline{std::move(*statement)});
    }
    case SYNTAQLITE_NODE_DROP_PERFETTO_INDEX_STMT:
      return Statement(PerfettoSqlParser::DropIndex{
          SpanText(p, node->drop_perfetto_index_stmt.index_name),
          SpanText(p, node->drop_perfetto_index_stmt.table_name),
      });
    case SYNTAQLITE_NODE_DROP_STMT: {
      const SyntaqliteDropStmt& n = node->drop_stmt;
      if (n.object_type != SYNTAQLITE_DROP_OBJECT_TYPE_VIEW) {
        return Statement(PerfettoSqlParser::SqliteSql{});
      }
      const auto* target = static_cast<const SyntaqliteQualifiedName*>(
          syntaqlite_parser_node(p, n.target));
      const auto* name = static_cast<const SyntaqliteName*>(
          syntaqlite_parser_node(p, target->object_name));
      return Statement(
          PerfettoSqlParser::SqliteSql{SpanText(p, name->ident_name.source)});
    }
    default:
      return Statement(PerfettoSqlParser::SqliteSql{});
  }
}

}  // namespace

// ---------------------------------------------------------------------------
// PerfettoSqlParser::Impl
// ---------------------------------------------------------------------------
//
// Macro expansion + statement splitting both delegated to syntaqlite.
// Bridges syntaqlite's macro-lookup callback to a small intrinsic expander
// (preprocessor-compat shims) and the engine-owned user macro registry.

namespace {

// A catalog which also knows the pipelines of the statement expanded so far.
class ExpansionCatalog : public pipesql::Catalog {
 public:
  ExpansionCatalog(const pipesql::Catalog& catalog,
                   const ExpandedPipelines& pipelines)
      : catalog_(catalog), pipelines_(pipelines) {}

  const dataframe::Dataframe* FindDataframe(
      std::string_view name) const override {
    return catalog_.FindDataframe(name);
  }
  std::optional<perfetto_sql::analysis::LeafRelation> FindLeafRelation(
      std::string_view name) const override {
    return catalog_.FindLeafRelation(name);
  }
  std::optional<std::string> FindViewSql(std::string_view name) const override {
    return catalog_.FindViewSql(name);
  }
  std::optional<std::string> FindPipelineView(
      std::string_view name) const override {
    return catalog_.FindPipelineView(name);
  }
  std::optional<perfetto_sql::analysis::PipelineShape> FindPipeline(
      perfetto_sql::analysis::SqlNode node) const override {
    const ExpandedPipeline* pipeline = pipelines_.Find(node.id);
    return pipeline ? std::make_optional(pipeline->shape) : std::nullopt;
  }

 private:
  const pipesql::Catalog& catalog_;
  const ExpandedPipelines& pipelines_;
};

}  // namespace

struct PerfettoSqlParser::Impl {
  Impl(const base::FlatHashMap<std::string, Macro>& m,
       const pipesql::Catalog& c,
       bool allowed)
      : source(SqlSource::FromTraceProcessorImplementation("")),
        macros(m),
        catalog(&c),
        pipelines_allowed(allowed) {
    synq = syntaqlite_parser_create_perfetto(nullptr);
    PERFETTO_CHECK(synq != nullptr);
    PERFETTO_CHECK(syntaqlite_parser_set_collect_node_extents(synq, 1) == 0);
    syntaqlite_parser_set_macro_lookup(synq, &Impl::LookupMacro, this);
    PERFETTO_CHECK(syntaqlite_parser_set_node_expander(synq, &Impl::ExpandNode,
                                                       this) == SYNTAQLITE_OK);
  }

  void Bind(SqlSource src) {
    source = std::move(src);
    current_statement.reset();
    status = base::OkStatus();
    expand_status = base::OkStatus();
    syntaqlite_parser_reset(synq, source.sql().data(),
                            static_cast<uint32_t>(source.sql().size()));
  }

  ~Impl() { syntaqlite_parser_destroy(synq); }

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  [[maybe_unused]] bool Next(std::optional<SqlSource>& out_statement_sql);

  // Replaces each pipeline used as SQL with SQL reading it through
  // `__intrinsic_pipeline`, which compiles its text when read. A source only
  // the statement can read, as it reads a CTE defined around the pipeline,
  // becomes `&N` in that text, N being its node, and the SQL around the
  // pipeline passes it in. Sources are expanded before their pipeline.
  static int ExpandNode(void* user_data, SyntaqliteParser* p, uint32_t id) {
    auto* self = static_cast<Impl*>(user_data);
    base::StatusOr<std::string> text = self->Expand(p, id);
    if (!text.ok()) {
      self->expand_status = text.status();
      return SYNTAQLITE_NODE_EXPAND_ERROR;
    }
    syntaqlite_node_expansion_set_result(
        p, text->data(), static_cast<SyntaqliteLength>(text->size()));
    return SYNTAQLITE_NODE_EXPAND_OK;
  }

  // The text standing for node `id`, with everything inside it expanded.
  static std::string Text(SyntaqliteParser* p, uint32_t id) {
    uint32_t len = 0;
    const char* text = syntaqlite_parser_node_expanded_text(p, id, &len);
    return std::string(text, len);
  }

  base::StatusOr<std::string> Expand(SyntaqliteParser* p, uint32_t id) {
    std::optional<ExpansionCatalog> expansion;
    if (pipelines_allowed) {
      expansion.emplace(*catalog, pipelines);
    }
    const pipesql::Catalog* pipeline_catalog =
        expansion ? &*expansion : nullptr;
    const auto* node =
        static_cast<const SyntaqliteNode*>(syntaqlite_parser_node(p, id));
    if (node->tag == SYNTAQLITE_NODE_PERFETTO_PIPE_SOURCE) {
      const SyntaqlitePerfettoPipeSource& n = node->perfetto_pipe_source;
      auto passed = pipeline_catalog
                        ? pipesql::FindPassedSource(p, id, *pipeline_catalog)
                        : std::nullopt;
      if (!passed) {
        return Text(p, id);
      }
      bool table = !syntaqlite_node_is_present(n.select);
      std::string name = table ? SpanText(p, n.table_name) : "";
      passed_sources.push_back({id, std::move(*passed),
                                table ? pipeline::QuoteIdentifier(name)
                                      : "(" + Text(p, n.select) + ")"});
      std::vector<std::string> quoted;
      for (const std::string& column : passed_sources.back().source.columns) {
        quoted.push_back(pipeline::QuoteIdentifier(column));
      }
      std::string text =
          "&" + std::to_string(id) + "(" + base::Join(quoted, ", ") + ")";
      if (syntaqlite_node_is_present(n.alias)) {
        const auto* alias = static_cast<const SyntaqliteName*>(
            syntaqlite_parser_node(p, n.alias));
        return text + " AS " +
               pipeline::QuoteIdentifier(SpanText(p, alias->ident_name.source));
      }
      return table ? text + " AS " + pipeline::QuoteIdentifier(name) : text;
    }
    RewriteTree rb(p, source, CurrentStatementDocOffset(p), macros);
    // The sources passed in, by the argument they are passed as.
    std::vector<const PassedSource*> passed;
    auto find = [&](uint32_t node) -> std::optional<uint32_t> {
      for (const PassedSource& candidate : passed_sources) {
        if (candidate.node != node) {
          continue;
        }
        auto it = std::find(passed.begin(), passed.end(), &candidate);
        if (it == passed.end()) {
          it = passed.insert(it, &candidate);
        }
        return static_cast<uint32_t>(it - passed.begin());
      }
      return std::nullopt;
    };
    pipesql::Surroundings surroundings{
        find, StatementParams(p), {}, pipesql::PushedFilters{}};
    ASSIGN_OR_RETURN(
        pipeline::PreparedStatement statement,
        TranslatePipeline(p, rb, pipeline_catalog, id, &surroundings));
    std::vector<std::string> outputs;
    for (uint32_t i = 0; i < statement.column_count(); ++i) {
      outputs.push_back(statement.column_name(i));
    }
    // Only the columns the pipeline reads are passed.
    std::vector<std::vector<std::string>> read = statement.ArgColumns();
    read.resize(passed.size());
    std::vector<std::string> args;
    perfetto_sql::analysis::PipelineShape shape{outputs, {}};
    for (uint32_t i = 0; i < passed.size(); ++i) {
      std::vector<std::string> values = {
          pipeline::QuoteString(base::Join(read[i], ","))};
      for (const std::string& column : read[i]) {
        values.push_back(pipeline::QuoteIdentifier(column));
      }
      args.push_back(std::to_string(passed[i]->node));
      args.push_back("(SELECT " + std::string(pipeline::kDataframeAggFunction) +
                     "(" + base::Join(values, ", ") + ") FROM " +
                     passed[i]->from + ")");
      for (const std::string& cte : passed[i]->source.enclosing_ctes) {
        shape.enclosing_ctes.push_back(cte);
      }
    }
    std::string text = Text(p, id);
    auto sql =
        pipeline::NestedPipelineSql(text, outputs, args, surroundings.params);
    pipelines.Insert(id, ExpandedPipeline{std::move(text), std::move(shape),
                                          std::move(statement)});
    if (!sql.ok()) {
      return NodeSource(rb, id).AddTraceback(0, sql.status());
    }
    return std::move(*sql);
  }

  // Bridges syntaqlite's macro-lookup callback to our intrinsic expander
  // and user macro registry. Return codes are defined by syntaqlite:
  //   0   success (a result was published via set_result)
  //  -1   macro does not exist
  //  -2   expansion error
  static int LookupMacro(void* user_data,
                         SyntaqliteParser* parser,
                         const char* name,
                         uint32_t name_len,
                         const SyntaqliteToken* args,
                         uint32_t arg_count) {
    auto* self = static_cast<Impl*>(user_data);
    std::string_view name_sv(name, name_len);

    auto status = self->intrinsic_expander.TryExpand(name_sv, args, arg_count);
    if (status == ::perfetto::perfetto_sql::ExpandStatus::kExpanded) {
      std::string_view body = self->intrinsic_expander.body();
      syntaqlite_macro_expansion_set_result(
          parser, body.data(), static_cast<uint32_t>(body.size()), 0, 0);
      return 0;
    }
    if (status == ::perfetto::perfetto_sql::ExpandStatus::kExpansionFailed)
      return -2;

    const Macro* macro = self->macros.Find(name_sv);
    if (!macro)
      return -1;
    if (macro->args.size() != arg_count)
      return -2;

    self->param_names.clear();
    self->param_name_lens.clear();
    self->param_names.reserve(macro->args.size());
    self->param_name_lens.reserve(macro->args.size());
    for (const auto& a : macro->args) {
      self->param_names.push_back(a.data());
      self->param_name_lens.push_back(static_cast<uint32_t>(a.size()));
    }
    // PASSTHROUGH_UNKNOWN: leave `$param` references that don't match a
    // macro parameter alone, so they reach SQLite as bind variables (used
    // by CREATE PERFETTO FUNCTION bodies).
    int rc = syntaqlite_macro_expansion_expand_and_set_result(
        parser, macro->sql.sql().data(),
        static_cast<uint32_t>(macro->sql.sql().size()),
        self->param_names.data(), self->param_name_lens.data(),
        static_cast<uint32_t>(macro->args.size()),
        SYNTAQLITE_EXPAND_PASSTHROUGH_UNKNOWN);
    return rc == 0 ? 0 : -2;
  }

  SyntaqliteParser* synq;
  SqlSource source;
  const base::FlatHashMap<std::string, Macro>& macros;
  const pipesql::Catalog* catalog;
  // Whether the SQL being read may use a pipeline. Set per source, so one
  // parser serves both the standard library and user SQL.
  bool pipelines_allowed;
  base::Status status;
  // Why expanding a node of the current statement failed, if it did.
  base::Status expand_status;
  // A source the SQL around its pipeline passes in.
  struct PassedSource {
    uint32_t node;
    pipesql::PassedSource source;
    // What to read it from.
    std::string from;
  };
  // The current statement's.
  std::vector<PassedSource> passed_sources;
  // The pipelines of the current statement expanded so far, by node.
  ExpandedPipelines pipelines;
  std::optional<Statement> current_statement;
  ::perfetto::perfetto_sql::IntrinsicMacroExpander intrinsic_expander;
  // Scratch buffers for LookupMacro, reused across user-macro lookups.
  std::vector<const char*> param_names;
  std::vector<uint32_t> param_name_lens;
};

bool PerfettoSqlParser::Impl::Next(
    std::optional<SqlSource>& out_statement_sql) {
  PERFETTO_DCHECK(status.ok());

  current_statement = std::nullopt;
  out_statement_sql = std::nullopt;

  const SqlSource& stmt = source;
  uint32_t root = 0;
  for (;;) {
    passed_sources.clear();
    pipelines.Clear();
    int32_t rc = syntaqlite_parser_next(synq);
    if (rc == SYNTAQLITE_PARSE_DONE)
      return false;
    if (rc == SYNTAQLITE_PARSE_ERROR && !expand_status.ok()) {
      status = std::move(expand_status);
      return false;
    }
    if (rc == SYNTAQLITE_PARSE_ERROR) {
      // error_offset is statement-relative; shift by the statement's
      // position within the source to get a document offset.
      uint64_t off = uint64_t{syntaqlite_result_error_offset(synq)} +
                     CurrentStatementDocOffset(synq);
      auto clamped =
          static_cast<uint32_t>(std::min<uint64_t>(off, stmt.sql().size()));
      status = stmt.AddTraceback(
          clamped, base::ErrStatus("%s", syntaqlite_result_error_msg(synq)));
      return false;
    }
    root = syntaqlite_result_root(synq);
    // PARSE_OK with no root node means bare comments/whitespace between
    // statements; skip to the next statement.
    if (syntaqlite_node_is_present(root))
      break;
  }

  // Every layer-0 offset the parser emits (node extents, spans, macro
  // rewrite call offsets) is relative to this position within the bound
  // source; callers that slice `stmt` add it back on.
  uint32_t stmt_doc_offset = CurrentStatementDocOffset(synq);

  RewriteTree rb(synq, stmt, stmt_doc_offset, macros);
  auto root_src = rb.NodeSource(root);
  out_statement_sql = root_src.has_value() ? *std::move(root_src) : stmt;

  const auto* node =
      static_cast<const SyntaqliteNode*>(syntaqlite_parser_node(synq, root));
  auto result =
      ParseStatement(synq, rb, stmt, stmt_doc_offset, node, &pipelines);
  if (!result.ok()) {
    status = result.status();
    return false;
  }
  current_statement = std::move(*result);
  return true;
}

PerfettoSqlParser::PerfettoSqlParser(
    const base::FlatHashMap<std::string, Macro>& macros,
    const pipesql::Catalog& catalog,
    bool pipelines_allowed)
    : impl_(std::make_unique<Impl>(macros, catalog, pipelines_allowed)) {}

void PerfettoSqlParser::Reset(SqlSource source) {
  statement_sql_.reset();
  impl_->Bind(std::move(source));
}

void PerfettoSqlParser::SetPipelinesAllowed(bool allowed) {
  impl_->pipelines_allowed = allowed;
}

base::StatusOr<pipeline::PreparedStatement>
PerfettoSqlParser::TranslatePipelineText(
    SqlSource source,
    const pipesql::Catalog& catalog,
    const std::vector<uint32_t>& passed,
    const std::vector<pipeline::PipelineParam>& params,
    const pipesql::PushedFilters& pushed) {
  // The text has its macros expanded already, and is translated as it is.
  static const base::NoDestructor<base::FlatHashMap<std::string, Macro>>
      kNoMacros;
  Impl impl(kNoMacros.ref(), catalog, true);
  syntaqlite_parser_set_node_expander(impl.synq, nullptr, nullptr);
  impl.Bind(std::move(source));
  SyntaqliteParser* p = impl.synq;
  int32_t rc = syntaqlite_parser_next(p);
  if (rc == SYNTAQLITE_PARSE_ERROR) {
    return impl.source.AddTraceback(
        syntaqlite_result_error_offset(p),
        base::ErrStatus("%s", syntaqlite_result_error_msg(p)));
  }
  uint32_t root = rc == SYNTAQLITE_PARSE_DONE ? 0 : syntaqlite_result_root(p);
  if (rc == SYNTAQLITE_PARSE_DONE || !IsPipeline(p, root)) {
    return impl.source.AddTraceback(0, base::ErrStatus("Expected a pipeline"));
  }
  RewriteTree rb(p, impl.source, CurrentStatementDocOffset(p), impl.macros);
  auto find = [&](uint32_t node) -> std::optional<uint32_t> {
    const auto* n = static_cast<const SyntaqlitePerfettoPipeSource*>(
        syntaqlite_parser_node(p, node));
    if (n->arg.length == 0) {
      return std::nullopt;
    }
    std::string tag = SpanText(p, n->arg);
    for (uint32_t i = 0; i < passed.size(); ++i) {
      if (std::to_string(passed[i]) == tag) {
        return i;
      }
    }
    return std::nullopt;
  };
  // It reads the parameters as the SQL around it listed them, in that order.
  pipesql::Surroundings surroundings{find, params, params, pushed};
  return TranslatePipeline(p, rb, &catalog, root, &surroundings);
}

PerfettoSqlParser::~PerfettoSqlParser() = default;

bool PerfettoSqlParser::Next() {
  return impl_->Next(statement_sql_);
}

const PerfettoSqlParser::Statement& PerfettoSqlParser::statement() const {
  PERFETTO_DCHECK(impl_->current_statement.has_value());
  return *impl_->current_statement;
}

PerfettoSqlParser::Statement PerfettoSqlParser::TakeStatement() {
  PERFETTO_DCHECK(impl_->current_statement.has_value());
  return std::move(*impl_->current_statement);
}

uint32_t PerfettoSqlParser::statement_end_offset() const {
  PERFETTO_DCHECK(impl_->current_statement.has_value());
  uint32_t doc_offset = 0;
  uint32_t len = 0;
  syntaqlite_parser_text(impl_->synq, &doc_offset, &len);
  return doc_offset + len;
}

const base::Status& PerfettoSqlParser::status() const {
  return impl_->status;
}

}  // namespace perfetto::trace_processor
