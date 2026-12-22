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

// Perfetto dialect extension grammar rules — canonical source of truth.
//
// These rules extend syntaqlite's base SQLite grammar with PerfettoSQL
// syntax. Regenerate `syntaqlite_perfetto.{c,h}` via
// `tools/gen_syntaqlite_parser` after editing this file.

// Allow extension keywords to be used as regular identifiers.
%fallback ID PERFETTO FUNCTION MODULE RETURNS MACRO DELEGATES INCLUDE
          TREE ACCUMULATE UP DOWN INTERVAL INTERSECTION PER EXTEND FLATTEN
          AGGREGATE FILL GAPS GRAPH BFS DFS DOMINATOR NODES EDGES MERGE
          OVERLAPPING INTERVALS EVENTS STOP KEEPING OPEN CLOSING
          AT PATHS PARENT INDIRECT INVERT EXPAND CHARGE LEAF ROOT FIND
          NEAREST ANCESTOR DESCENDANT SELF CONTRACT ABSORB PRUNE REPARENT.

// ---------- Helper nonterminals ----------

%type perfetto_or_replace {int}
perfetto_or_replace(A) ::= .            { A = 0; }
perfetto_or_replace(A) ::= OR REPLACE.  { A = 1; }

// Argument type: plain ID or JOINID(table.col) form.
%type perfetto_arg_type {SynqParseToken}
perfetto_arg_type(A) ::= ID(B). {
    synq_mark_as_type(pCtx, B);
    A = B;
}
perfetto_arg_type(A) ::= ID(B) LP ID DOT ID RP(E). {
    synq_mark_as_type(pCtx, B);
    A = (SynqParseToken){
        .z = B.z,
        .n = (uint32_t)(E.z + E.n - B.z),
        .type = B.type,
        .token_idx = B.token_idx,
        .offset = B.offset,
        .layer_id = B.layer_id,
    };
}

// Argument definition list for functions and table schemas.
%type perfetto_arg_def_list {uint32_t}
perfetto_arg_def_list(A) ::= . { A = SYNTAQLITE_NULL_NODE; }
perfetto_arg_def_list(A) ::= perfetto_arg_def_list_ne(X). { A = X; }

%type perfetto_arg_def_list_ne {uint32_t}
perfetto_arg_def_list_ne(A) ::= ID(N) perfetto_arg_type(T). {
    uint32_t arg = synq_parse_perfetto_arg_def(pCtx,
        synq_parse_ident_name(pCtx, synq_span(pCtx, N)), synq_span(pCtx, T),
        SYNTAQLITE_BOOL_FALSE);
    A = synq_parse_perfetto_arg_def_list(pCtx, SYNTAQLITE_NULL_NODE, arg);
}
perfetto_arg_def_list_ne(A) ::= perfetto_arg_def_list_ne(L) COMMA ID(N) perfetto_arg_type(T). {
    uint32_t arg = synq_parse_perfetto_arg_def(pCtx,
        synq_parse_ident_name(pCtx, synq_span(pCtx, N)), synq_span(pCtx, T),
        SYNTAQLITE_BOOL_FALSE);
    A = synq_parse_perfetto_arg_def_list(pCtx, L, arg);
}
// Variadic argument: name TYPE...
perfetto_arg_def_list_ne(A) ::= ID(N) perfetto_arg_type(T) DOT DOT DOT. {
    uint32_t arg = synq_parse_perfetto_arg_def(pCtx,
        synq_parse_ident_name(pCtx, synq_span(pCtx, N)), synq_span(pCtx, T),
        SYNTAQLITE_BOOL_TRUE);
    A = synq_parse_perfetto_arg_def_list(pCtx, SYNTAQLITE_NULL_NODE, arg);
}
perfetto_arg_def_list_ne(A) ::= perfetto_arg_def_list_ne(L) COMMA ID(N) perfetto_arg_type(T) DOT DOT DOT. {
    uint32_t arg = synq_parse_perfetto_arg_def(pCtx,
        synq_parse_ident_name(pCtx, synq_span(pCtx, N)), synq_span(pCtx, T),
        SYNTAQLITE_BOOL_TRUE);
    A = synq_parse_perfetto_arg_def_list(pCtx, L, arg);
}

// Table schema: optional parenthesized arg list.
%type perfetto_table_schema {uint32_t}
perfetto_table_schema(A) ::= . { A = SYNTAQLITE_NULL_NODE; }
perfetto_table_schema(A) ::= LP perfetto_arg_def_list_ne(L) RP. { A = L; }

// Table implementation: optional `USING <ident>` clause.
%type perfetto_table_impl {uint32_t}
perfetto_table_impl(A) ::= . { A = SYNTAQLITE_NULL_NODE; }
perfetto_table_impl(A) ::= USING ID(N). {
    A = synq_parse_perfetto_table_impl(pCtx, synq_span(pCtx, N));
}

// Return type for CREATE PERFETTO FUNCTION.
%type perfetto_return_type {uint32_t}
perfetto_return_type(A) ::= ID(T). {
    synq_mark_as_type(pCtx, T);
    A = synq_parse_perfetto_return_type(pCtx,
        SYNTAQLITE_PERFETTO_RETURN_KIND_SCALAR,
        synq_span(pCtx, T),
        SYNTAQLITE_NULL_NODE);
}
perfetto_return_type(A) ::= TABLE LP perfetto_arg_def_list_ne(L) RP. {
    A = synq_parse_perfetto_return_type(pCtx,
        SYNTAQLITE_PERFETTO_RETURN_KIND_TABLE,
        SYNQ_NO_SPAN,
        L);
}

// Indexed column list for CREATE PERFETTO INDEX.
%type perfetto_indexed_col_list {uint32_t}
perfetto_indexed_col_list(A) ::= ID(N). {
    uint32_t col = synq_parse_perfetto_indexed_column(pCtx, synq_span(pCtx, N));
    A = synq_parse_perfetto_indexed_column_list(pCtx, SYNTAQLITE_NULL_NODE, col);
}
perfetto_indexed_col_list(A) ::= perfetto_indexed_col_list(L) COMMA ID(N). {
    uint32_t col = synq_parse_perfetto_indexed_column(pCtx, synq_span(pCtx, N));
    A = synq_parse_perfetto_indexed_column_list(pCtx, L, col);
}

// Macro argument list.
%type perfetto_macro_arg_list {uint32_t}
perfetto_macro_arg_list(A) ::= . { A = SYNTAQLITE_NULL_NODE; }
perfetto_macro_arg_list(A) ::= perfetto_macro_arg_list_ne(X). { A = X; }

%type perfetto_macro_arg_list_ne {uint32_t}
perfetto_macro_arg_list_ne(A) ::= ID(N) ID(T). {
    synq_mark_as_type(pCtx, T);
    uint32_t arg = synq_parse_perfetto_macro_arg(pCtx,
        synq_span(pCtx, N), synq_span(pCtx, T));
    A = synq_parse_perfetto_macro_arg_list(pCtx, SYNTAQLITE_NULL_NODE, arg);
}
perfetto_macro_arg_list_ne(A) ::= perfetto_macro_arg_list_ne(L) COMMA ID(N) ID(T). {
    synq_mark_as_type(pCtx, T);
    uint32_t arg = synq_parse_perfetto_macro_arg(pCtx,
        synq_span(pCtx, N), synq_span(pCtx, T));
    A = synq_parse_perfetto_macro_arg_list(pCtx, L, arg);
}

// Module name: dotted path like foo.bar.baz
%type perfetto_module_name {SynqParseToken}
perfetto_module_name(A) ::= ID|STAR|INTERSECT(B). { A = B; }
perfetto_module_name(A) ::= perfetto_module_name(B) DOT ID|STAR|INTERSECT(C). {
    A = (SynqParseToken){
        .z = B.z,
        .n = (uint32_t)(C.z + C.n - B.z),
        .type = B.type,
        .token_idx = B.token_idx,
        .offset = B.offset,
        .layer_id = B.layer_id,
    };
}

// Empty marker rules used to bracket a `select` subrule so the parent
// production can compute an exact source span covering the authored body.
// select_body_start reads cur_shift_start — the start of the token Lemon is
// currently processing, excluding leading whitespace before the body.
// select_body_end reads last_shifted_end — the end of the last terminal of
// select, set by record_and_feed after Lemon finishes processing it.
%type select_body_start {uint32_t}
select_body_start(A) ::= . { A = pCtx->cur_shift_start; }

%type select_body_end {uint32_t}
select_body_end(A) ::= . { A = pCtx->last_shifted_end; }

// ---------- Pipelines ----------

// `|>`, a token of its own (see perfetto.tokens), so anything, an expression
// included, can end right before it.
%type perfetto_pipe {int}
perfetto_pipe(A) ::= PIPE. { A = 0; }

// What a pipeline may start from: a table or a parenthesised subquery, which
// is how to start from a join.
//
// An alias needs AS, as every alias in pipe syntax does. A bare alias would
// take a keyword which falls back to an identifier for one, like the PER in
// `t PER cpu`.
%type perfetto_pipe_alias {uint32_t}
perfetto_pipe_alias(A) ::= . { A = SYNTAQLITE_NULL_NODE; }
perfetto_pipe_alias(A) ::= AS nmorerr(N). { A = synq_pass(pCtx, N); }

%type perfetto_pipe_source {uint32_t}
perfetto_pipe_source(A) ::= nm(N) dbnm(D) perfetto_pipe_alias(Z). {
    SyntaqliteTextSpan table_name;
    SyntaqliteTextSpan schema;
    if (D.z != NULL) {
        table_name = synq_span_dequote(pCtx, D);
        schema = synq_span_dequote(pCtx, N);
    } else {
        table_name = synq_span_dequote(pCtx, N);
        schema = SYNQ_NO_SPAN;
    }
    A = synq_parse_perfetto_pipe_source(pCtx, table_name, schema,
        SYNTAQLITE_NULL_NODE, Z, SYNQ_NO_SPAN, SYNTAQLITE_NULL_NODE, SYNTAQLITE_BOOL_FALSE, SYNTAQLITE_NULL_NODE);
    synq_parser_expand_node(pCtx, A, "pipe source", 11);
}
perfetto_pipe_source(A) ::= nm(N) LP exprlist(X) RP perfetto_pipe_alias(Z). {
    A = synq_parse_perfetto_pipe_source(pCtx, synq_span_dequote(pCtx, N),
        SYNQ_NO_SPAN, SYNTAQLITE_NULL_NODE, Z, SYNQ_NO_SPAN,
        SYNTAQLITE_NULL_NODE, SYNTAQLITE_BOOL_TRUE, X);
    synq_parser_expand_node(pCtx, A, "pipe source", 11);
}
perfetto_pipe_source(A) ::= LP select(S) RP perfetto_pipe_alias(Z). {
    A = synq_parse_perfetto_pipe_source(pCtx, SYNQ_NO_SPAN, SYNQ_NO_SPAN,
        S, Z, SYNQ_NO_SPAN, SYNTAQLITE_NULL_NODE, SYNTAQLITE_BOOL_FALSE, SYNTAQLITE_NULL_NODE);
    synq_parser_expand_node(pCtx, A, "pipe source", 11);
}
perfetto_pipe_source(A) ::= BITAND INTEGER(N) LP perfetto_pipe_name_list(C) RP
                           perfetto_pipe_alias(Z). {
    A = synq_parse_perfetto_pipe_source(pCtx, SYNQ_NO_SPAN, SYNQ_NO_SPAN,
        SYNTAQLITE_NULL_NODE, Z, synq_span(pCtx, N), C, SYNTAQLITE_BOOL_FALSE, SYNTAQLITE_NULL_NODE);
}
// A pipeline read by another is translated with it, so is not expanded.
// `(FROM ...)` read by a pipeline is such a pipeline rather than a select:
// PIPE_SQL ranks below RP, so the parser shifts RP instead of reducing the
// pipeline to a select.
%nonassoc PIPE_SQL.
%nonassoc RP.
perfetto_pipe_source(A) ::= LP perfetto_from_pipeline(S) RP
                           perfetto_pipe_alias(Z). {
    A = synq_parse_perfetto_pipe_source(pCtx, SYNQ_NO_SPAN, SYNQ_NO_SPAN,
        S, Z, SYNQ_NO_SPAN, SYNTAQLITE_NULL_NODE, SYNTAQLITE_BOOL_FALSE, SYNTAQLITE_NULL_NODE);
}
perfetto_pipe_source(A) ::= LP perfetto_keyword_pipeline(S) RP
                           perfetto_pipe_alias(Z). {
    A = synq_parse_perfetto_pipe_source(pCtx, SYNQ_NO_SPAN, SYNQ_NO_SPAN,
        S, Z, SYNQ_NO_SPAN, SYNTAQLITE_NULL_NODE, SYNTAQLITE_BOOL_FALSE, SYNTAQLITE_NULL_NODE);
}

%type perfetto_tree_direction {int}
perfetto_tree_direction(A) ::= UP.   { A = SYNTAQLITE_PERFETTO_TREE_DIRECTION_UP; }
perfetto_tree_direction(A) ::= DOWN. { A = SYNTAQLITE_PERFETTO_TREE_DIRECTION_DOWN; }

%type perfetto_aggregate {uint32_t}
perfetto_aggregate(A) ::= expr(E) AS nm(N). {
    A = synq_parse_perfetto_aggregate(pCtx, E,
        synq_span_dequote(pCtx, N));
}

%type perfetto_aggregate_list {uint32_t}
perfetto_aggregate_list(A) ::= perfetto_aggregate(X). {
    A = synq_parse_perfetto_aggregate_list(pCtx, SYNTAQLITE_NULL_NODE, X);
}
perfetto_aggregate_list(A) ::= perfetto_aggregate_list(L) COMMA
                               perfetto_aggregate(X). {
    A = synq_parse_perfetto_aggregate_list(pCtx, L, X);
}

// A column, optionally qualified: `column` or `alias.column`.
%type perfetto_pipe_column {uint32_t}
perfetto_pipe_column(A) ::= nm(N). {
    A = synq_parse_perfetto_pipe_column(pCtx, SYNQ_NO_SPAN,
        synq_span_dequote(pCtx, N), SYNQ_NO_SPAN);
}
perfetto_pipe_column(A) ::= nm(Q) DOT nm(N). {
    A = synq_parse_perfetto_pipe_column(pCtx, synq_span_dequote(pCtx, Q),
        synq_span_dequote(pCtx, N), SYNQ_NO_SPAN);
}

// A column given a name: `column AS name`, optionally qualified.
%type perfetto_pipe_named_column {uint32_t}
perfetto_pipe_named_column(A) ::= nm(N) AS nm(R). {
    A = synq_parse_perfetto_pipe_column(pCtx, SYNQ_NO_SPAN,
        synq_span_dequote(pCtx, N), synq_span_dequote(pCtx, R));
}
perfetto_pipe_named_column(A) ::= nm(Q) DOT nm(N) AS nm(R). {
    A = synq_parse_perfetto_pipe_column(pCtx, synq_span_dequote(pCtx, Q),
        synq_span_dequote(pCtx, N), synq_span_dequote(pCtx, R));
}

// Bare column names, as listed by DROP and EXCEPT.
%type perfetto_pipe_name_list {uint32_t}
perfetto_pipe_name_list(A) ::= nm(N). {
    A = synq_parse_perfetto_pipe_name_list(pCtx, SYNTAQLITE_NULL_NODE,
        synq_parse_perfetto_pipe_name(pCtx, synq_span_dequote(pCtx, N)));
}
perfetto_pipe_name_list(A) ::= perfetto_pipe_name_list(L) COMMA nm(N). {
    A = synq_parse_perfetto_pipe_name_list(pCtx, L,
        synq_parse_perfetto_pipe_name(pCtx, synq_span_dequote(pCtx, N)));
}

// A star's REPLACE list: `column AS name, ...`, where AS is required.
%type perfetto_pipe_replace_item {uint32_t}
perfetto_pipe_replace_item(A) ::= nm(N) AS nm(R). {
    A = synq_parse_perfetto_pipe_column(pCtx, SYNQ_NO_SPAN,
        synq_span_dequote(pCtx, N), synq_span_dequote(pCtx, R));
}
perfetto_pipe_replace_item(A) ::= nm(Q) DOT nm(N) AS nm(R). {
    A = synq_parse_perfetto_pipe_column(pCtx, synq_span_dequote(pCtx, Q),
        synq_span_dequote(pCtx, N), synq_span_dequote(pCtx, R));
}

%type perfetto_pipe_replace_list {uint32_t}
perfetto_pipe_replace_list(A) ::= perfetto_pipe_replace_item(X). {
    A = synq_parse_perfetto_pipe_column_list(pCtx, SYNTAQLITE_NULL_NODE, X);
}
perfetto_pipe_replace_list(A) ::= perfetto_pipe_replace_list(L) COMMA
                                  perfetto_pipe_replace_item(X). {
    A = synq_parse_perfetto_pipe_column_list(pCtx, L, X);
}

%type perfetto_pipe_except {uint32_t}
perfetto_pipe_except(A) ::= . { A = SYNTAQLITE_NULL_NODE; }
perfetto_pipe_except(A) ::= EXCEPT LP perfetto_pipe_name_list(L) RP. {
    A = L;
}

%type perfetto_pipe_replace {uint32_t}
perfetto_pipe_replace(A) ::= . { A = SYNTAQLITE_NULL_NODE; }
perfetto_pipe_replace(A) ::= REPLACE LP perfetto_pipe_replace_list(L) RP. {
    A = L;
}

// One item of a SELECT or EXTEND stage: a column, optionally qualified and
// named, or a star.
%type perfetto_pipe_select_item {uint32_t}
perfetto_pipe_select_item(A) ::= expr(E). {
    A = synq_parse_perfetto_pipe_expr_item(pCtx, E, SYNQ_NO_SPAN);
}
perfetto_pipe_select_item(A) ::= expr(E) AS nm(N). {
    A = synq_parse_perfetto_pipe_expr_item(pCtx, E, synq_span_dequote(pCtx, N));
}
perfetto_pipe_select_item(A) ::= STAR perfetto_pipe_except(E)
                                 perfetto_pipe_replace(R). {
    A = synq_parse_perfetto_pipe_star(pCtx, SYNQ_NO_SPAN, E, R);
}
perfetto_pipe_select_item(A) ::= nm(Q) DOT STAR perfetto_pipe_except(E)
                                 perfetto_pipe_replace(R). {
    A = synq_parse_perfetto_pipe_star(pCtx, synq_span_dequote(pCtx, Q), E, R);
}

%type perfetto_pipe_select_list {uint32_t}
perfetto_pipe_select_list(A) ::= perfetto_pipe_select_item(X). {
    A = synq_parse_perfetto_pipe_select_item_list(pCtx, SYNTAQLITE_NULL_NODE,
        X);
}
perfetto_pipe_select_list(A) ::= perfetto_pipe_select_list(L) COMMA
                                 perfetto_pipe_select_item(X). {
    A = synq_parse_perfetto_pipe_select_item_list(pCtx, L, X);
}

// RENAME's list: `old AS new, ...`, with bare names only.
%type perfetto_pipe_rename_item {uint32_t}
perfetto_pipe_rename_item(A) ::= nm(N) AS nm(R). {
    A = synq_parse_perfetto_pipe_column(pCtx, SYNQ_NO_SPAN,
        synq_span_dequote(pCtx, N), synq_span_dequote(pCtx, R));
}

%type perfetto_pipe_rename_list {uint32_t}
perfetto_pipe_rename_list(A) ::= perfetto_pipe_rename_item(X). {
    A = synq_parse_perfetto_pipe_column_list(pCtx, SYNTAQLITE_NULL_NODE, X);
}
perfetto_pipe_rename_list(A) ::= perfetto_pipe_rename_list(L) COMMA
                                 perfetto_pipe_rename_item(X). {
    A = synq_parse_perfetto_pipe_column_list(pCtx, L, X);
}

// SET's list: `name = column, ...`.
%type perfetto_pipe_set_item {uint32_t}
perfetto_pipe_set_item(A) ::= nm(N) EQ expr(V). {
    A = synq_parse_perfetto_pipe_set_item(pCtx, synq_span_dequote(pCtx, N), V);
}

%type perfetto_pipe_set_list {uint32_t}
perfetto_pipe_set_list(A) ::= perfetto_pipe_set_item(X). {
    A = synq_parse_perfetto_pipe_set_item_list(pCtx, SYNTAQLITE_NULL_NODE, X);
}
perfetto_pipe_set_list(A) ::= perfetto_pipe_set_list(L) COMMA
                              perfetto_pipe_set_item(X). {
    A = synq_parse_perfetto_pipe_set_item_list(pCtx, L, X);
}

// ORDER BY's list: `expr [ASC | DESC], ...`.
%type perfetto_pipe_order_term {uint32_t}
perfetto_pipe_order_term(A) ::= expr(E). {
    A = synq_parse_perfetto_pipe_order_term(pCtx, E, SYNTAQLITE_SORT_ORDER_NONE);
}
perfetto_pipe_order_term(A) ::= expr(E) ASC. {
    A = synq_parse_perfetto_pipe_order_term(pCtx, E, SYNTAQLITE_SORT_ORDER_ASC);
}
perfetto_pipe_order_term(A) ::= expr(E) DESC. {
    A = synq_parse_perfetto_pipe_order_term(pCtx, E, SYNTAQLITE_SORT_ORDER_DESC);
}

%type perfetto_pipe_order_list {uint32_t}
perfetto_pipe_order_list(A) ::= perfetto_pipe_order_term(X). {
    A = synq_parse_perfetto_pipe_order_term_list(pCtx, SYNTAQLITE_NULL_NODE, X);
}
perfetto_pipe_order_list(A) ::= perfetto_pipe_order_list(L) COMMA
                                perfetto_pipe_order_term(X). {
    A = synq_parse_perfetto_pipe_order_term_list(pCtx, L, X);
}

// AGGREGATE's keys: `GROUP BY column [AS name], ...`.
%type perfetto_pipe_group_item {uint32_t}
perfetto_pipe_group_item(A) ::= perfetto_pipe_column(X). { A = X; }
perfetto_pipe_group_item(A) ::= perfetto_pipe_named_column(X). { A = X; }

%type perfetto_pipe_group_list {uint32_t}
perfetto_pipe_group_list(A) ::= perfetto_pipe_group_item(X). {
    A = synq_parse_perfetto_pipe_column_list(pCtx, SYNTAQLITE_NULL_NODE, X);
}
perfetto_pipe_group_list(A) ::= perfetto_pipe_group_list(L) COMMA
                                perfetto_pipe_group_item(X). {
    A = synq_parse_perfetto_pipe_column_list(pCtx, L, X);
}

%type perfetto_pipe_group_by {uint32_t}
perfetto_pipe_group_by(A) ::= . { A = SYNTAQLITE_NULL_NODE; }
perfetto_pipe_group_by(A) ::= GROUP BY perfetto_pipe_group_list(L). { A = L; }

// The columns of a PER or a tree stage, which are not renamed.
%type perfetto_pipe_columns {uint32_t}
perfetto_pipe_columns(A) ::= perfetto_pipe_column(X). {
    A = synq_parse_perfetto_pipe_column_list(pCtx, SYNTAQLITE_NULL_NODE, X);
}
perfetto_pipe_columns(A) ::= perfetto_pipe_columns(L) COMMA
                             perfetto_pipe_column(X). {
    A = synq_parse_perfetto_pipe_column_list(pCtx, L, X);
}

%type perfetto_tree_or_self {int}
perfetto_tree_or_self(A) ::= .        { A = 0; }
perfetto_tree_or_self(A) ::= OR SELF. { A = 1; }

%type perfetto_tree_find_order {uint32_t}
perfetto_tree_find_order(A) ::= . { A = SYNTAQLITE_NULL_NODE; }
perfetto_tree_find_order(A) ::= ORDER BY perfetto_pipe_order_list(L). {
    A = L;
}

%type perfetto_tree_fold_kind {int}
perfetto_tree_fold_kind(A) ::= CONTRACT. {
    A = SYNTAQLITE_PERFETTO_TREE_FOLD_KIND_CONTRACT;
}
perfetto_tree_fold_kind(A) ::= ABSORB. {
    A = SYNTAQLITE_PERFETTO_TREE_FOLD_KIND_ABSORB;
}

%type perfetto_tree_indirect {int}
perfetto_tree_indirect(A) ::= .         { A = 0; }
perfetto_tree_indirect(A) ::= INDIRECT. { A = 1; }

%type perfetto_tree_column_order {uint32_t}
perfetto_tree_column_order(A) ::= . { A = SYNTAQLITE_NULL_NODE; }
perfetto_tree_column_order(A) ::= ORDER BY perfetto_pipe_columns(L). {
    A = L;
}

%type perfetto_tree_charge_end {int}
perfetto_tree_charge_end(A) ::= LEAF. {
    A = SYNTAQLITE_PERFETTO_TREE_CHARGE_END_LEAF;
}
perfetto_tree_charge_end(A) ::= ROOT. {
    A = SYNTAQLITE_PERFETTO_TREE_CHARGE_END_ROOT;
}

%type perfetto_pipe_stage {uint32_t}
perfetto_pipe_stage(A) ::= WHERE expr(E). {
    A = synq_parse_perfetto_pipe_where(pCtx, E);
}
perfetto_pipe_stage(A) ::= DISTINCT. {
    A = synq_parse_perfetto_pipe_distinct(pCtx);
}
perfetto_pipe_stage(A) ::= SELECT perfetto_pipe_select_list(L). {
    A = synq_parse_perfetto_pipe_select(pCtx, L);
}
perfetto_pipe_stage(A) ::= EXTEND perfetto_pipe_select_list(L). {
    A = synq_parse_perfetto_pipe_extend(pCtx, L);
}
perfetto_pipe_stage(A) ::= DROP perfetto_pipe_name_list(L). {
    A = synq_parse_perfetto_pipe_drop(pCtx, L);
}
perfetto_pipe_stage(A) ::= RENAME perfetto_pipe_rename_list(L). {
    A = synq_parse_perfetto_pipe_rename(pCtx, L);
}
perfetto_pipe_stage(A) ::= SET perfetto_pipe_set_list(L). {
    A = synq_parse_perfetto_pipe_set(pCtx, L);
}
perfetto_pipe_stage(A) ::= INTERVAL FLATTEN perfetto_per(P)
                           AGGREGATE perfetto_aggregate_list(L). {
    A = synq_parse_perfetto_interval_flatten(pCtx, P, L);
}
perfetto_pipe_stage(A) ::= INTERVAL FILL GAPS WITH perfetto_pipe_source(B)
                           perfetto_per(P). {
    A = synq_parse_perfetto_interval_fill_gaps(pCtx, B, P);
}
perfetto_pipe_stage(A) ::= INTERVAL KEY OVERLAPPING perfetto_per(P) AS nm(K). {
    A = synq_parse_perfetto_interval_key_overlapping(pCtx, P,
        synq_span_dequote(pCtx, K));
}
perfetto_pipe_stage(A) ::= INTERVAL MERGE OVERLAPPING perfetto_per(P)
                           AGGREGATE perfetto_aggregate_list(L). {
    A = synq_parse_perfetto_interval_merge_overlapping(pCtx, P, L);
}
perfetto_pipe_stage(A) ::= INTERVALS FROM EVENTS perfetto_per(P)
                           perfetto_events_stop(S) KEEPING LAST OPEN. {
    A = synq_parse_perfetto_intervals_from_events(pCtx, P, S,
        SYNTAQLITE_PERFETTO_EVENTS_LAST_KEEP_OPEN, SYNTAQLITE_NULL_NODE);
}
perfetto_pipe_stage(A) ::= INTERVALS FROM EVENTS perfetto_per(P)
                           perfetto_events_stop(S)
                           CLOSING LAST AT LP expr(E) RP. {
    A = synq_parse_perfetto_intervals_from_events(pCtx, P, S,
        SYNTAQLITE_PERFETTO_EVENTS_LAST_CLOSE_AT, E);
}
// [OR] makes a following ON bind to the join, as in SQLite's joins.
perfetto_pipe_stage(A) ::= joinop(J) perfetto_pipe_source(S). [OR] {
    if (J.join_type == SYNTAQLITE_JOIN_TYPE_COMMA) pCtx->error = 1;
    A = synq_parse_perfetto_pipe_join(pCtx, J.join_type, S,
        SYNTAQLITE_NULL_NODE, SYNTAQLITE_NULL_NODE);
}
perfetto_pipe_stage(A) ::= joinop(J) perfetto_pipe_source(S) ON expr(E). {
    if (J.join_type == SYNTAQLITE_JOIN_TYPE_COMMA) pCtx->error = 1;
    A = synq_parse_perfetto_pipe_join(pCtx, J.join_type, S, E,
        SYNTAQLITE_NULL_NODE);
}
perfetto_pipe_stage(A) ::= joinop(J) perfetto_pipe_source(S)
                           USING LP perfetto_pipe_name_list(L) RP. {
    if (J.join_type == SYNTAQLITE_JOIN_TYPE_COMMA) pCtx->error = 1;
    A = synq_parse_perfetto_pipe_join(pCtx, J.join_type, S,
        SYNTAQLITE_NULL_NODE, L);
}
perfetto_pipe_stage(A) ::= ORDER BY perfetto_pipe_order_list(L). {
    A = synq_parse_perfetto_pipe_order_by(pCtx, L);
}
perfetto_pipe_stage(A) ::= LIMIT expr(N) perfetto_per(P). {
    A = synq_parse_perfetto_pipe_limit(pCtx, N, SYNTAQLITE_NULL_NODE, P);
}
perfetto_pipe_stage(A) ::= LIMIT expr(N) OFFSET expr(O) perfetto_per(P). {
    A = synq_parse_perfetto_pipe_limit(pCtx, N, O, P);
}
perfetto_pipe_stage(A) ::= AGGREGATE perfetto_aggregate_list(L)
                           perfetto_pipe_group_by(G). {
    A = synq_parse_perfetto_pipe_aggregate(pCtx, L, G);
}
perfetto_pipe_stage(A) ::= AS nm(N). {
    A = synq_parse_perfetto_pipe_as(pCtx, synq_span_dequote(pCtx, N));
}
perfetto_pipe_stage(A) ::= TREE ACCUMULATE perfetto_tree_direction(D)
                           perfetto_aggregate_list(L). {
    A = synq_parse_perfetto_tree_accumulate(pCtx,
        (SyntaqlitePerfettoTreeDirection)D, L);
}

perfetto_pipe_stage(A) ::= TREE FIND perfetto_pipe_source(S) NEAREST ANCESTOR
                           perfetto_tree_or_self(R) WHERE expr(E). {
    A = synq_parse_perfetto_tree_find(pCtx, SYNTAQLITE_JOIN_TYPE_INNER, S,
        SYNTAQLITE_PERFETTO_TREE_FIND_DIRECTION_ANCESTOR, (SyntaqliteBool)R, E,
        SYNTAQLITE_NULL_NODE);
}
perfetto_pipe_stage(A) ::= JOIN_KW(J) TREE FIND perfetto_pipe_source(S)
                           NEAREST ANCESTOR perfetto_tree_or_self(R)
                           WHERE expr(E). {
    A = synq_parse_perfetto_tree_find(pCtx,
        synq_join_operator(pCtx, &J, NULL, NULL).join_type, S,
        SYNTAQLITE_PERFETTO_TREE_FIND_DIRECTION_ANCESTOR, (SyntaqliteBool)R, E,
        SYNTAQLITE_NULL_NODE);
}
perfetto_pipe_stage(A) ::= TREE FIND perfetto_pipe_source(S) NEAREST DESCENDANT
                           perfetto_tree_or_self(R) WHERE expr(E)
                           perfetto_tree_find_order(O). {
    A = synq_parse_perfetto_tree_find(pCtx, SYNTAQLITE_JOIN_TYPE_INNER, S,
        SYNTAQLITE_PERFETTO_TREE_FIND_DIRECTION_DESCENDANT, (SyntaqliteBool)R, E,
        O);
}
perfetto_pipe_stage(A) ::= JOIN_KW(J) TREE FIND perfetto_pipe_source(S)
                           NEAREST DESCENDANT perfetto_tree_or_self(R)
                           WHERE expr(E) perfetto_tree_find_order(O). {
    A = synq_parse_perfetto_tree_find(pCtx,
        synq_join_operator(pCtx, &J, NULL, NULL).join_type, S,
        SYNTAQLITE_PERFETTO_TREE_FIND_DIRECTION_DESCENDANT, (SyntaqliteBool)R, E,
        O);
}
perfetto_pipe_stage(A) ::= TREE perfetto_tree_fold_kind(K) AT
                           perfetto_pipe_source(S)
                           AGGREGATE perfetto_aggregate_list(L). {
    A = synq_parse_perfetto_tree_fold(pCtx, (SyntaqlitePerfettoTreeFoldKind)K,
        S, L);
}
perfetto_pipe_stage(A) ::= TREE PRUNE AT perfetto_pipe_source(S). {
    A = synq_parse_perfetto_tree_prune(pCtx, S);
}
perfetto_pipe_stage(A) ::= TREE REPARENT TO NEAREST ANCESTOR IN
                           perfetto_pipe_source(S). {
    A = synq_parse_perfetto_tree_reparent(pCtx, S);
}
perfetto_pipe_stage(A) ::= TREE KEY PATHS BY perfetto_pipe_columns(L)
                           perfetto_tree_column_order(O)
                           AS LP nm(K) COMMA nm(P) RP. {
    A = synq_parse_perfetto_tree_key_paths(pCtx, L, O,
        synq_span_dequote(pCtx, K), synq_span_dequote(pCtx, P));
}
perfetto_pipe_stage(A) ::= TREE MERGE PATHS BY perfetto_pipe_columns(C)
                           perfetto_tree_column_order(O)
                           AGGREGATE perfetto_aggregate_list(L). {
    A = synq_parse_perfetto_tree_merge_paths(pCtx, C, O, L);
}
perfetto_pipe_stage(A) ::= TREE MERGE INTO PARENT BY perfetto_pipe_columns(C)
                           perfetto_tree_indirect(I)
                           AGGREGATE perfetto_aggregate_list(L). {
    A = synq_parse_perfetto_tree_merge_into_parent(pCtx, C,
        (SyntaqliteBool)I, L);
}
perfetto_pipe_stage(A) ::= TREE INVERT. {
    A = synq_parse_perfetto_tree_invert(pCtx);
}
perfetto_pipe_stage(A) ::= TREE EXPAND perfetto_tree_direction(D)
                           perfetto_pipe_source(S) BY perfetto_pipe_columns(K)
                           perfetto_tree_column_order(R). {
    A = synq_parse_perfetto_tree_expand(pCtx,
        (SyntaqlitePerfettoTreeDirection)D, S, K, R, SYNTAQLITE_NULL_NODE,
        SYNTAQLITE_PERFETTO_TREE_CHARGE_END_LEAF);
}
perfetto_pipe_stage(A) ::= TREE EXPAND perfetto_tree_direction(D)
                           perfetto_pipe_source(S) BY perfetto_pipe_columns(K)
                           perfetto_tree_column_order(R)
                           CHARGE perfetto_pipe_columns(C)
                           TO perfetto_tree_charge_end(E). {
    A = synq_parse_perfetto_tree_expand(pCtx,
        (SyntaqlitePerfettoTreeDirection)D, S, K, R, C,
        (SyntaqlitePerfettoTreeChargeEnd)E);
}

%type perfetto_pipe_stage_list {uint32_t}
perfetto_pipe_stage_list(A) ::= . { A = SYNTAQLITE_NULL_NODE; }
perfetto_pipe_stage_list(A) ::= perfetto_pipe_stage_list(L) perfetto_pipe
                                perfetto_pipe_stage(S). {
    A = synq_parse_perfetto_pipe_stage_list(pCtx, L, S);
}

// The operands of an interval source, each a relation with an alias.
%type perfetto_pipe_source_list {uint32_t}
perfetto_pipe_source_list(A) ::= perfetto_pipe_source(X). {
    A = synq_parse_perfetto_pipe_source_list(pCtx, SYNTAQLITE_NULL_NODE, X);
}
perfetto_pipe_source_list(A) ::= perfetto_pipe_source_list(L) COMMA
                                 perfetto_pipe_source(X). {
    A = synq_parse_perfetto_pipe_source_list(pCtx, L, X);
}

%type perfetto_per {uint32_t}
perfetto_per(A) ::= . { A = SYNTAQLITE_NULL_NODE; }
perfetto_per(A) ::= PER perfetto_pipe_columns(L). { A = L; }

// The events which close an interval without opening one.
%type perfetto_events_stop {uint32_t}
perfetto_events_stop(A) ::= . { A = SYNTAQLITE_NULL_NODE; }
perfetto_events_stop(A) ::= STOP perfetto_pipe_source(S). { A = S; }

%type perfetto_from_pipeline {uint32_t}
perfetto_from_pipeline(A) ::= FROM perfetto_pipe_source(F)
                              perfetto_pipe_stage_list(S). {
    A = synq_parse_perfetto_pipeline(pCtx, F, SYNTAQLITE_NULL_NODE,
        SYNTAQLITE_NULL_NODE, S);
}

%type perfetto_graph_tree_kind {int}
perfetto_graph_tree_kind(A) ::= BFS. {
    A = SYNTAQLITE_PERFETTO_GRAPH_TREE_KIND_BFS;
}
perfetto_graph_tree_kind(A) ::= DFS. {
    A = SYNTAQLITE_PERFETTO_GRAPH_TREE_KIND_DFS;
}
perfetto_graph_tree_kind(A) ::= DOMINATOR. {
    A = SYNTAQLITE_PERFETTO_GRAPH_TREE_KIND_DOMINATOR;
}

// INTERVAL and GRAPH are not reserved, so `(interval` in SQL may be a column.
// A pipeline starting with one is only accepted where a select could not start
// there.
// TODO(lalitm): accept it wherever a select is; see
// https://github.com/google/perfetto/issues/8171.
%type perfetto_keyword_pipeline {uint32_t}
perfetto_keyword_pipeline(A) ::= INTERVAL INTERSECTION OF LP
    perfetto_pipe_source_list(L) RP perfetto_per(P)
    perfetto_pipe_stage_list(S). {
    uint32_t src = synq_parse_perfetto_interval_intersection(pCtx, L, P);
    A = synq_parse_perfetto_pipeline(pCtx, SYNTAQLITE_NULL_NODE, src,
        SYNTAQLITE_NULL_NODE, S);
}
perfetto_keyword_pipeline(A) ::= GRAPH perfetto_graph_tree_kind(K) TREE
    NODES perfetto_pipe_source(N) EDGES perfetto_pipe_source(E)
    FROM perfetto_pipe_source(F) perfetto_pipe_stage_list(S). {
    uint32_t src = synq_parse_perfetto_graph_tree(pCtx,
        (SyntaqlitePerfettoGraphTreeKind)K, N, E, F);
    A = synq_parse_perfetto_pipeline(pCtx, SYNTAQLITE_NULL_NODE,
        SYNTAQLITE_NULL_NODE, src, S);
}

// Where a pipeline is used as SQL, it is expanded into SQL reading it.
select(A) ::= perfetto_from_pipeline(P). [PIPE_SQL] {
    A = P;
    synq_parser_expand_node(pCtx, P, "pipeline", 8);
}
cmd(A) ::= perfetto_keyword_pipeline(P). {
    A = P;
    synq_parser_expand_node(pCtx, P, "pipeline", 8);
}

// ---------- PERFETTO PRAGMA ----------

// A setting of the engine, rather than of SQLite. Any expression parses;
// the engine takes the ones it can read.
cmd(A) ::= PERFETTO PRAGMA nm(N) EQ expr(V). {
    A = synq_parse_perfetto_pragma_stmt(pCtx, synq_span_dequote(pCtx, N), V);
}

// ---------- CREATE PERFETTO TABLE ----------

cmd(A) ::= CREATE perfetto_or_replace(R) PERFETTO TABLE nm(N)
           perfetto_table_impl(I) perfetto_table_schema(S)
           AS select_body_start(BS) select(E) select_body_end(BE). {
    SyntaqliteTextSpan select_span = {
        .offset = BS,
        .length = BE - BS,
    };
    A = synq_parse_create_perfetto_table_stmt(pCtx,
        synq_span(pCtx, N),
        R ? SYNTAQLITE_BOOL_TRUE : SYNTAQLITE_BOOL_FALSE,
        I, S, E, select_span);
}

cmd(A) ::= CREATE perfetto_or_replace(R) PERFETTO TABLE nm(N)
           perfetto_table_impl(I) perfetto_table_schema(S)
           AS perfetto_keyword_pipeline(P). {
    synq_parser_expand_node(pCtx, P, "pipeline", 8);
    A = synq_parse_create_perfetto_table_stmt(pCtx,
        synq_span(pCtx, N),
        R ? SYNTAQLITE_BOOL_TRUE : SYNTAQLITE_BOOL_FALSE,
        I, S, P, SYNQ_NO_SPAN);
}

// ---------- CREATE PERFETTO VIEW ----------

cmd(A) ::= CREATE perfetto_or_replace(R) PERFETTO VIEW nm(N)
           perfetto_table_schema(S) AS select_body_start(BS) select(E) select_body_end(BE). {
    SyntaqliteTextSpan select_span = {
        .offset = BS,
        .length = BE - BS,
    };
    A = synq_parse_create_perfetto_view_stmt(pCtx,
        synq_span(pCtx, N),
        R ? SYNTAQLITE_BOOL_TRUE : SYNTAQLITE_BOOL_FALSE,
        S, E, select_span);
}

// ---------- CREATE PERFETTO FUNCTION ----------

cmd(A) ::= CREATE perfetto_or_replace(R) PERFETTO FUNCTION nm(N) LP
           perfetto_arg_def_list(ARGS) RP RETURNS perfetto_return_type(RT)
           AS select_body_start(BS) select(E) select_body_end(BE). {
    SyntaqliteTextSpan select_span = {
        .offset = BS,
        .length = BE - BS,
    };
    A = synq_parse_create_perfetto_function_stmt(pCtx,
        synq_span(pCtx, N),
        R ? SYNTAQLITE_BOOL_TRUE : SYNTAQLITE_BOOL_FALSE,
        ARGS, RT, E, select_span);
}

// ---------- CREATE PERFETTO FUNCTION (delegating) ----------

cmd(A) ::= CREATE perfetto_or_replace(R) PERFETTO FUNCTION nm(N) LP perfetto_arg_def_list(ARGS) RP RETURNS perfetto_return_type(RT) DELEGATES TO ID(I). {
    A = synq_parse_create_perfetto_delegating_function_stmt(pCtx,
        synq_span(pCtx, N),
        R ? SYNTAQLITE_BOOL_TRUE : SYNTAQLITE_BOOL_FALSE,
        ARGS, RT, synq_span(pCtx, I));
}

// ---------- CREATE PERFETTO INDEX ----------

cmd(A) ::= CREATE perfetto_or_replace(R) PERFETTO INDEX nm(N) ON nm(T) LP perfetto_indexed_col_list(L) RP. {
    A = synq_parse_create_perfetto_index_stmt(pCtx,
        synq_span(pCtx, N),
        R ? SYNTAQLITE_BOOL_TRUE : SYNTAQLITE_BOOL_FALSE,
        synq_span(pCtx, T),
        L);
}

// Empty marker rule that fires as a default reduction right after the parser
// shifts the return-type ID and BEFORE it shifts AS.  Lemon reduces the empty
// rule eagerly to satisfy the LALR table, which sets the "in macro definition
// body" flag in the parser context.  The tokenizer then skips nested macro
// expansion while reading the body so the body is captured verbatim.  The
// flag is cleared in the main cmd action when CREATE PERFETTO MACRO reduces.
%type before_macro_body {int}
before_macro_body(A) ::= . {
    pCtx->in_macro_def_body++;
    A = 0;
}

// Macro body: consumes arbitrary tokens via the %wildcard ANY mechanism.
%type perfetto_macro_body {SynqParseToken}
perfetto_macro_body(A) ::= ANY(B). { A = B; }
perfetto_macro_body(A) ::= perfetto_macro_body(B) ANY(C). {
    A = (SynqParseToken){
        .z = B.z,
        .n = (uint32_t)(C.z + C.n - B.z),
        .type = B.type,
        .token_idx = B.token_idx,
        .offset = B.offset,
        .layer_id = B.layer_id,
    };
}

// ---------- CREATE PERFETTO MACRO ----------

cmd(A) ::= CREATE perfetto_or_replace(R) PERFETTO MACRO nm(N) LP perfetto_macro_arg_list(ARGS) RP RETURNS ID(T) before_macro_body AS perfetto_macro_body(BODY). {
    synq_mark_as_type(pCtx, T);
    if (pCtx->in_macro_def_body > 0) pCtx->in_macro_def_body--;
    A = synq_parse_create_perfetto_macro_stmt(pCtx,
        synq_span(pCtx, N),
        R ? SYNTAQLITE_BOOL_TRUE : SYNTAQLITE_BOOL_FALSE,
        synq_span(pCtx, T),
        synq_span(pCtx, BODY),
        ARGS);
}


// ---------- INCLUDE PERFETTO MODULE ----------

cmd(A) ::= INCLUDE PERFETTO MODULE perfetto_module_name(M). {
    A = synq_parse_include_perfetto_module_stmt(pCtx,
        synq_span(pCtx, M));
}

// ---------- DROP PERFETTO INDEX ----------

cmd(A) ::= DROP PERFETTO INDEX nm(N) ON nm(T). {
    A = synq_parse_drop_perfetto_index_stmt(pCtx,
        synq_span(pCtx, N),
        synq_span(pCtx, T));
}
