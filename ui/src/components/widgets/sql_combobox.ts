// Copyright (C) 2026 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

import m from 'mithril';
import {
  AsyncMemo,
  AtomicTaskQueue,
  TASK_CANCELLED,
} from '../../base/async_memo';
import {sqliteString} from '../../base/string_utils';
import type {Engine} from '../../trace_processor/engine';
import {NUM, STR_NULL} from '../../trace_processor/query_result';
import {VirtualCombobox} from '../../widgets/virtual_combobox';

const MIN_PAGE_SIZE = 60;
const MAX_FUZZY_TOKEN_CHARS = 64;

export interface SqlComboboxAttrs {
  readonly engine: Engine;
  // SQL query returning option rows. Must expose `column` (default 'value').
  readonly query: string;
  // Optional SQL statements run before the query (e.g. INCLUDE PERFETTO MODULE).
  readonly preamble?: string;
  // Column name in `query` containing the option strings. Defaults to 'value'.
  readonly column?: string;
  // Optional cache-invalidation key when underlying data changes (e.g. dump id).
  readonly cacheKey?: string;
  readonly value: string;
  readonly onChange?: (value: string) => void;
  readonly placeholder?: string;
  readonly className?: string;
  readonly icon?: string;
  readonly itemHeightPx?: number;
  readonly emptyMessage?: string;
}

interface PageResult {
  readonly offset: number;
  readonly items: readonly string[];
}

function escapeLikePattern(term: string): string {
  return term.replace(/[\\%_]/g, '\\$&');
}

function buildSubsequencePattern(token: string): string {
  const lower = token.toLowerCase();
  if (lower.length > MAX_FUZZY_TOKEN_CHARS) {
    return `%${escapeLikePattern(lower)}%`;
  }
  let out = '%';
  for (const ch of lower) {
    out += `${escapeLikePattern(ch)}%`;
  }
  return out;
}

/**
 * Builds a SQL WHERE predicate (without the leading `WHERE`) matching `column`
 * case-insensitively as a character-subsequence fuzzy match for every
 * whitespace-separated token in `search`. Returns `''` when `search` is blank.
 */
export function buildSqlComboboxFilter(column: string, search: string): string {
  const tokens = search
    .trim()
    .split(/\s+/)
    .filter((t) => t.length > 0);
  if (tokens.length === 0) return '';
  return tokens
    .map((token) => {
      const pattern = buildSubsequencePattern(token);
      return `LOWER(CAST(${column} AS TEXT)) LIKE ${sqliteString(pattern)} ESCAPE '\\'`;
    })
    .join(' AND ');
}

/**
 * Builds a SQL ORDER BY expression (without the leading `ORDER BY`) that ranks
 * exact, suffix, prefix, and contiguous matches ahead of looser fuzzy matches,
 * breaking ties by shorter length then alphabetical order.
 */
export function buildSqlComboboxOrderBy(
  column: string,
  search: string,
): string {
  const trimmed = search.trim().toLowerCase();
  if (trimmed === '') {
    return `${column} ASC`;
  }
  const colLower = `LOWER(CAST(${column} AS TEXT))`;
  const escaped = escapeLikePattern(trimmed);
  return (
    `CASE\n` +
    `  WHEN ${colLower} = ${sqliteString(trimmed)} THEN 0\n` +
    `  WHEN ${colLower} LIKE ${sqliteString(`%.${escaped}`)} ESCAPE '\\'\n` +
    `    OR ${colLower} LIKE ${sqliteString(`%$${escaped}`)} ESCAPE '\\' THEN 1\n` +
    `  WHEN ${colLower} LIKE ${sqliteString(`${escaped}%`)} ESCAPE '\\'\n` +
    `    OR ${colLower} LIKE ${sqliteString(`%.${escaped}%`)} ESCAPE '\\' THEN 2\n` +
    `  WHEN ${colLower} LIKE ${sqliteString(`%${escaped}%`)} ESCAPE '\\' THEN 3\n` +
    `  ELSE 4\n` +
    `END ASC, LENGTH(CAST(${column} AS TEXT)) ASC, ${column} ASC`
  );
}

/**
 * A SQL-backed combobox that filters in SQL, pages rows with LIMIT/OFFSET on
 * scroll, and virtualizes the dropdown list in the DOM via VirtualCombobox.
 */
export class SqlCombobox implements m.ClassComponent<SqlComboboxAttrs> {
  private readonly queue = new AtomicTaskQueue();
  private readonly countMemo = new AsyncMemo<number>(this.queue);
  private readonly pageMemo = new AsyncMemo<PageResult>(this.queue);
  private isOpen = false;
  private pageOffset = 0;
  private pageLimit = MIN_PAGE_SIZE;
  private lastFilterKey = '';

  onremove() {
    this.countMemo.dispose();
    this.pageMemo.dispose();
  }

  view({attrs}: m.CVnode<SqlComboboxAttrs>) {
    const {
      engine,
      query,
      preamble,
      column = 'value',
      cacheKey = '',
      value,
      onChange,
      placeholder,
      className,
      icon,
      itemHeightPx,
      emptyMessage,
    } = attrs;

    const prefix = preamble ? `${preamble};\n` : '';
    const where = buildSqlComboboxFilter(column, value);
    const whereClause = where !== '' ? `\nWHERE ${where}` : '';
    const orderBy = buildSqlComboboxOrderBy(column, value);

    // Reset pagination back to the top whenever the query or search changes.
    const filterKey = `${cacheKey}\0${query}\0${column}\0${where}`;
    if (filterKey !== this.lastFilterKey) {
      this.lastFilterKey = filterKey;
      this.pageOffset = 0;
    }

    const countResult = this.countMemo.use({
      key: {cacheKey, prefix, query, column, where},
      enabled: this.isOpen,
      compute: async (signal) => {
        const res = await engine.query(
          `${prefix}SELECT COUNT(*) AS cnt FROM (${query})${whereClause}`,
        );
        if (signal.isCancelled) return TASK_CANCELLED;
        return res.firstRow({cnt: NUM}).cnt;
      },
    });

    const offset = this.pageOffset;
    const limit = this.pageLimit;
    const pageResult = this.pageMemo.use({
      key: {cacheKey, prefix, query, column, where, orderBy, offset, limit},
      enabled: this.isOpen,
      retainOn: ['offset', 'limit'],
      compute: async (signal) => {
        const res = await engine.query(
          `${prefix}SELECT CAST(${column} AS TEXT) AS value\n` +
            `FROM (${query})${whereClause}\n` +
            `ORDER BY ${orderBy}\n` +
            `LIMIT ${limit} OFFSET ${offset}`,
        );
        if (signal.isCancelled) return TASK_CANCELLED;
        const items: string[] = [];
        for (const it = res.iter({value: STR_NULL}); it.valid(); it.next()) {
          if (it.value !== null) {
            items.push(it.value);
          }
        }
        return {offset, items};
      },
    });

    const page = pageResult.data;

    return m(VirtualCombobox, {
      value,
      onChange,
      onOpenChange: (open) => {
        this.isOpen = open;
      },
      placeholder,
      className,
      icon,
      itemHeightPx,
      emptyMessage,
      data: {
        total: countResult.data,
        offset: page?.offset ?? 0,
        items: page?.items ?? [],
        isLoading:
          this.isOpen && (countResult.isPending || pageResult.isPending),
        onLoadData: (reqOffset, reqLimit) => {
          const reqEnd = reqOffset + reqLimit;
          const curEnd = this.pageOffset + this.pageLimit;
          if (reqOffset >= this.pageOffset && reqEnd <= curEnd) {
            return;
          }
          this.pageOffset = reqOffset;
          this.pageLimit = Math.max(reqLimit, MIN_PAGE_SIZE);
        },
      },
    });
  }
}
