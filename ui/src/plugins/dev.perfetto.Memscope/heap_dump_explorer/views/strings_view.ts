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
import {AsyncMemo} from '../../../../base/async_memo';
import {Memo} from '../../../../base/memo';
import {DataGrid} from '../../../../components/widgets/datagrid/datagrid';
import type {ColumnSchema} from '../../../../components/widgets/datagrid/datagrid_schema';
import {SQLDataSource} from '../../../../components/widgets/datagrid/sql_data_source';
import type {Engine} from '../../../../trace_processor/engine';
import type {Row, SqlValue} from '../../../../trace_processor/query_result';
import {Anchor} from '../../../../widgets/anchor';
import {Button, ButtonVariant} from '../../../../widgets/button';
import {DetailsShell} from '../../../../widgets/details_shell';
import {EmptyState} from '../../../../widgets/empty_state';
import {RadioGroup} from '../../../../widgets/radio_group';
import {Spinner} from '../../../../widgets/spinner';
import {TextInput} from '../../../../widgets/text_input';
import {
  buildTextMatchSql,
  COL_INFO,
  countRenderer,
  type HeapLinks,
  readStickyTextFilter,
  RowCounter,
  rowCountHeading,
  sizeRenderer,
  SQL_PREAMBLE,
  type TextMatchMode,
  updateStickyTextFilter,
} from '../components';
import {fmtHex, fmtSize} from '../format';
import * as queries from '../queries';
import {dumpFilterSql} from '../queries';
import type {HeapDump} from '../types';

function buildBaseQuery(activeDump: HeapDump): string {
  return `
    SELECT base.*,
      a.cumulative_size AS reachable_size,
      a.cumulative_native_size AS reachable_native,
      a.cumulative_count AS reachable_count
    FROM (
      SELECT
        o.id,
        od.value_string AS value,
        LENGTH(od.value_string) AS len,
        o.self_size,
        ifnull(d.dominated_size_bytes, o.self_size)
          + ifnull(d.dominated_native_size_bytes, o.native_size) AS retained,
        ifnull(o.heap_type, 'default') AS heap
      FROM heap_graph_object o
      JOIN heap_graph_class c ON o.type_id = c.id
      LEFT JOIN heap_graph_object_data od ON o.object_data_id = od.id
      LEFT JOIN heap_graph_dominator_tree d ON d.id = o.id
      WHERE o.reachable != 0
        AND ${dumpFilterSql(activeDump, 'o')}
        AND od.value_string IS NOT NULL
        AND (c.name = 'java.lang.String'
          OR c.deobfuscated_name = 'java.lang.String')
    ) base
    LEFT JOIN heap_graph_shortest_path_tree a ON a.id = base.id
  `;
}

function buildFilteredQuery(activeDump: HeapDump, whereSql?: string): string {
  const base = buildBaseQuery(activeDump);
  if (whereSql === undefined || whereSql === '') return base;
  return `SELECT * FROM (${base}) WHERE ${whereSql}`;
}

function makeUiSchema(links: HeapLinks): ColumnSchema {
  return {
    id: {
      title: 'Object',
      columnType: 'identifier',
      cellRenderer: (value: SqlValue, row) => {
        const id = Number(value);
        const str = row.value != null ? String(row.value) : null;
        const display = `String ${fmtHex(id)}`;
        return m(
          Anchor,
          {
            class: 'pf-hde-str-color',
            ...links.objectAttrs(
              id,
              str
                ? `"${str.length > 40 ? str.slice(0, 40) + '\u2026' : str}"`
                : display,
            ),
          },
          m(
            'span.pf-hde-break-all',
            str
              ? '"' +
                  (str.length > 300 ? str.slice(0, 300) + '\u2026' : str) +
                  '"'
              : display,
          ),
        );
      },
    },
    retained: {
      title: 'Retained',
      description: COL_INFO.retained,
      columnType: 'quantitative',
      cellRenderer: sizeRenderer,
    },
    len: {
      title: 'Length',
      columnType: 'quantitative',
      cellRenderer: countRenderer,
    },
    heap: {
      title: 'Heap',
      columnType: 'text',
    },
    value: {
      title: 'Value',
      columnType: 'text',
    },
    reachable_size: {
      title: 'Reachable',
      description: COL_INFO.reachable,
      columnType: 'quantitative',
      cellRenderer: sizeRenderer,
    },
    reachable_native: {
      title: 'Reachable Native',
      description: COL_INFO.reachableNative,
      columnType: 'quantitative',
      cellRenderer: sizeRenderer,
    },
    reachable_count: {
      title: 'Reachable #',
      description: COL_INFO.reachableCount,
      columnType: 'quantitative',
      cellRenderer: countRenderer,
    },
  };
}

const SUMMARY_SCHEMA: ColumnSchema = {
  property: {title: 'Property', columnType: 'text'},
  value: {title: 'Value', columnType: 'text'},
};

interface StringsViewAttrs {
  readonly engine: Engine;
  readonly activeDump: HeapDump;
  readonly links: HeapLinks;
  readonly initialQuery?: string;
  readonly hasFieldValues?: boolean;
}

export function StringsView(): m.Component<StringsViewAttrs> {
  const datasourceMemo = new Memo<SQLDataSource>();
  const counter = new RowCounter();
  const totalStatsMemo = new AsyncMemo<queries.StringSummaryStats>();
  const filteredStatsMemo = new AsyncMemo<queries.StringSummaryStats>();

  return {
    onremove() {
      datasourceMemo.dispose();
      counter.dispose();
      totalStatsMemo.dispose();
      filteredStatsMemo.dispose();
    },
    view(vnode) {
      const {engine, activeDump, links, initialQuery} = vnode.attrs;
      const {value: queryFilter, mode} = readStickyTextFilter(
        initialQuery,
        'q',
        'match',
      );

      const whereSql = buildTextMatchSql('value', queryFilter, mode);
      const rawWhereSql = buildTextMatchSql(
        'od.value_string',
        queryFilter,
        mode,
      );

      const {isPending, data: totalStats} = totalStatsMemo.use({
        key: {upid: activeDump.upid, ts: activeDump.ts},
        compute: () => queries.getStringSummaryStats(engine, activeDump),
      });

      const filteredStats =
        rawWhereSql !== undefined
          ? filteredStatsMemo.use({
              key: {upid: activeDump.upid, ts: activeDump.ts, rawWhereSql},
              compute: () =>
                queries.getStringSummaryStats(engine, activeDump, rawWhereSql),
            }).data
          : totalStats;

      if (isPending || totalStats === undefined) {
        return m(
          DetailsShell,
          {title: 'Strings', fillHeight: true, className: 'pf-hde-tab--padded'},
          m('.pf-hde-loading', m(Spinner, {easing: true})),
        );
      }

      if (totalStats.totalCount === 0) {
        return m(
          DetailsShell,
          {title: 'Strings', fillHeight: true, className: 'pf-hde-tab--padded'},
          m(EmptyState, {
            icon: 'text_fields',
            title:
              vnode.attrs.hasFieldValues === false
                ? 'String values require an ART heap dump (.hprof)'
                : 'No string data available',
            fillHeight: true,
          }),
        );
      }

      const baseQuery = buildBaseQuery(activeDump);
      const datasource = datasourceMemo.use({
        key: {upid: activeDump.upid, ts: activeDump.ts, whereSql},
        compute: () =>
          new SQLDataSource({
            engine,
            tableOrSubquery: buildFilteredQuery(activeDump, whereSql),
            preamble: SQL_PREAMBLE,
          }),
      });

      const isFiltered = queryFilter !== undefined;
      const stats = filteredStats ?? totalStats;
      const summaryRows: Row[] = [
        {
          property: isFiltered ? 'Matching strings' : 'Total strings',
          value: isFiltered
            ? `${stats.totalCount.toLocaleString()} / ${totalStats.totalCount.toLocaleString()}`
            : stats.totalCount.toLocaleString(),
        },
        {property: 'Unique values', value: stats.uniqueCount.toLocaleString()},
        {
          property: isFiltered ? 'Retained (filtered)' : 'Total retained',
          value: fmtSize(stats.totalRetained),
        },
      ];

      const setQuery = (next: string | undefined) =>
        updateStickyTextFilter('q', 'match', next, mode);
      const setMode = (nextMode: TextMatchMode) =>
        updateStickyTextFilter('q', 'match', queryFilter, nextMode);

      return m(
        DetailsShell,
        {
          title: rowCountHeading(
            'Strings',
            counter.use({
              engine,
              query: baseQuery,
              preamble: SQL_PREAMBLE,
              filters: [],
              whereSql,
            }),
          ),
          fillHeight: true,
          className: 'pf-hde-tab--padded',
        },
        [
          m('.pf-hde-filter-bar.pf-hde-filter-bar--card', [
            m('.pf-hde-filter-bar__group.pf-hde-filter-bar__group--grow', [
              m('span.pf-hde-filter-bar__label', 'String value'),
              m(TextInput, {
                leftIcon: 'search',
                placeholder: 'Search string values…',
                value: queryFilter ?? '',
                onInput: (next) => setQuery(next !== '' ? next : undefined),
              }),
            ]),
            m(
              '.pf-hde-filter-bar__group',
              m(
                RadioGroup,
                {
                  selectedValue: mode,
                  onValueChange: (v) => setMode(v as TextMatchMode),
                },
                [
                  m(RadioGroup.Button, {value: 'contains'}, 'Contains'),
                  m(RadioGroup.Button, {value: 'exact'}, 'Exact'),
                ],
              ),
            ),
            isFiltered &&
              m(Button, {
                icon: 'close',
                label: 'Clear',
                variant: ButtonVariant.Minimal,
                compact: true,
                onclick: () => setQuery(undefined),
              }),
          ]),

          m('.pf-hde-card.pf-hde-mb-4.pf-hde-flex-none', [
            m(DataGrid, {
              schema: SUMMARY_SCHEMA,
              data: summaryRows,
              initialColumns: [
                {id: 'property', field: 'property'},
                {id: 'value', field: 'value'},
              ],
              filters: [],
              disableFilterControls: true,
            }),
          ]),

          m(DataGrid, {
            schema: makeUiSchema(links),
            data: datasource,
            fillHeight: true,
            initialColumns: [
              {id: 'id', field: 'id'},
              {id: 'value', field: 'value'},
              {id: 'retained', field: 'retained'},
              {id: 'reachable_size', field: 'reachable_size'},
              {id: 'reachable_native', field: 'reachable_native'},
              {id: 'reachable_count', field: 'reachable_count'},
              {id: 'len', field: 'len'},
              {id: 'heap', field: 'heap'},
            ],
            filters: [],
            disableFilterControls: true,
            showExportButton: true,
          }),
        ],
      );
    },
  };
}
