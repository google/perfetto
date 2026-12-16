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
import {sqliteString} from '../../../../base/string_utils';
import {DataGrid} from '../../../../components/widgets/datagrid/datagrid';
import type {ColumnSchema} from '../../../../components/widgets/datagrid/datagrid_schema';
import {SQLDataSource} from '../../../../components/widgets/datagrid/sql_data_source';
import type {Engine} from '../../../../trace_processor/engine';
import {
  STR_NULL,
  type SqlValue,
} from '../../../../trace_processor/query_result';
import {Anchor} from '../../../../widgets/anchor';
import {DetailsShell} from '../../../../widgets/details_shell';
import {Select} from '../../../../widgets/select';
import {
  buildTextMatchSql,
  ClassFilterBar,
  classNameCellRenderer,
  COL_INFO,
  countRenderer,
  type HeapLinks,
  readStickyTextFilter,
  RowCounter,
  rowCountHeading,
  shortClassName,
  sizeRenderer,
  SQL_PREAMBLE,
  type TextMatchMode,
  updateStickyTextFilter,
} from '../components';
import {fmtHex} from '../format';
import {readStickyParam, replaceMatrixParam} from '../nav_state';
import {dumpFilterSql} from '../queries';
import type {HeapDump} from '../types';

interface AllObjectsViewAttrs {
  readonly engine: Engine;
  readonly activeDump: HeapDump;
  readonly links: HeapLinks;
  readonly initialClass?: string;
  readonly potentiallyMergedClasses: ReadonlySet<string>;
}

function buildBaseQuery(activeDump: HeapDump): string {
  return `
    SELECT
      base.*,
      a.cumulative_size AS reachable_size,
      a.cumulative_native_size AS reachable_native,
      a.cumulative_count AS reachable_count
    FROM (
      SELECT
        o.id,
        ifnull(c.deobfuscated_name, c.name) AS cls,
        o.self_size,
        o.native_size,
        ifnull(d.dominated_size_bytes, o.self_size) AS retained,
        ifnull(d.dominated_native_size_bytes, o.native_size) AS retained_native,
        ifnull(d.dominated_obj_count, 1) AS retained_count,
        ifnull(o.heap_type, 'default') AS heap,
        od.value_string AS str
      FROM heap_graph_object o
      JOIN heap_graph_class c ON o.type_id = c.id
      LEFT JOIN heap_graph_dominator_tree d ON d.id = o.id
      LEFT JOIN heap_graph_object_data od ON o.object_data_id = od.id
      WHERE o.reachable != 0
        AND ${dumpFilterSql(activeDump, 'o')}
    ) base
    LEFT JOIN heap_graph_shortest_path_tree a ON a.id = base.id
  `;
}

function buildFilteredQuery(activeDump: HeapDump, whereSql?: string): string {
  const base = buildBaseQuery(activeDump);
  if (whereSql === undefined || whereSql === '') return base;
  return `SELECT * FROM (${base}) WHERE ${whereSql}`;
}

function buildDistinctClassesQuery(activeDump: HeapDump): string {
  return `
    SELECT DISTINCT ifnull(c.deobfuscated_name, c.name) AS value
    FROM heap_graph_object o
    JOIN heap_graph_class c ON o.type_id = c.id
    WHERE o.reachable != 0
      AND ${dumpFilterSql(activeDump, 'o')}
  `;
}

async function loadDistinctHeaps(
  engine: Engine,
  activeDump: HeapDump,
): Promise<readonly string[]> {
  const res = await engine.query(`
    SELECT DISTINCT ifnull(o.heap_type, 'default') AS heap
    FROM heap_graph_object o
    WHERE o.reachable != 0 AND ${dumpFilterSql(activeDump, 'o')}
    ORDER BY heap ASC
  `);
  const heaps: string[] = [];
  for (const it = res.iter({heap: STR_NULL}); it.valid(); it.next()) {
    if (it.heap !== null) heaps.push(it.heap);
  }
  return heaps;
}

function makeUiSchema(
  links: HeapLinks,
  potentiallyMergedClasses: ReadonlySet<string>,
): ColumnSchema {
  return {
    id: {
      title: 'Object',
      columnType: 'identifier',
      cellRenderer: (value: SqlValue, row) => {
        const id = Number(value);
        const cls = String(row.cls ?? '');
        const display = `${shortClassName(cls)} ${fmtHex(id)}`;
        const str = row.str != null ? String(row.str) : null;
        return m('span', [
          m(Anchor, links.objectAttrs(id, str ? `"${str}"` : display), display),
          str
            ? m(
                'span.pf-hde-str-badge',
                ` "${str.length > 40 ? str.slice(0, 40) + '\u2026' : str}"`,
              )
            : null,
        ]);
      },
    },
    self_size: {
      title: 'Shallow',
      description: COL_INFO.shallow,
      columnType: 'quantitative',
      cellRenderer: sizeRenderer,
    },
    native_size: {
      title: 'Native',
      description: COL_INFO.shallowNative,
      columnType: 'quantitative',
      cellRenderer: sizeRenderer,
    },
    retained: {
      title: 'Retained',
      description: COL_INFO.retained,
      columnType: 'quantitative',
      cellRenderer: sizeRenderer,
    },
    retained_native: {
      title: 'Retained Native',
      description: COL_INFO.retainedNative,
      columnType: 'quantitative',
      cellRenderer: sizeRenderer,
    },
    retained_count: {
      title: 'Retained #',
      description: COL_INFO.retainedCount,
      columnType: 'quantitative',
      cellRenderer: countRenderer,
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
    heap: {
      title: 'Heap',
      columnType: 'text',
    },
    cls: {
      title: 'Class',
      columnType: 'text',
      cellRenderer: classNameCellRenderer(potentiallyMergedClasses),
    },
    str: {
      title: 'String Value',
      columnType: 'text',
    },
  };
}

export function AllObjectsView(): m.Component<AllObjectsViewAttrs> {
  const datasourceMemo = new Memo<SQLDataSource>();
  const heapsMemo = new AsyncMemo<readonly string[]>();
  const counter = new RowCounter();

  return {
    onremove() {
      datasourceMemo.dispose();
      heapsMemo.dispose();
      counter.dispose();
    },
    view(vnode) {
      const {
        engine,
        activeDump,
        links,
        initialClass,
        potentiallyMergedClasses,
      } = vnode.attrs;
      const {value: classFilter, mode} = readStickyTextFilter(
        initialClass,
        'class',
        'match',
      );
      const heapFilter = readStickyParam('heap');

      const heaps =
        heapsMemo.use({
          key: {upid: activeDump.upid, ts: activeDump.ts},
          compute: () => loadDistinctHeaps(engine, activeDump),
        }).data ?? [];

      const whereParts: string[] = [];
      const classWhere = buildTextMatchSql('cls', classFilter, mode);
      if (classWhere !== undefined) whereParts.push(classWhere);
      if (heapFilter !== undefined && heapFilter !== '') {
        whereParts.push(`heap = ${sqliteString(heapFilter)}`);
      }
      const whereSql =
        whereParts.length > 0 ? whereParts.join(' AND ') : undefined;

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

      const count = counter.use({
        engine,
        query: baseQuery,
        preamble: SQL_PREAMBLE,
        filters: [],
        whereSql,
      });

      const setClass = (next: string | undefined) =>
        updateStickyTextFilter('class', 'match', next, mode);
      const setMode = (nextMode: TextMatchMode) =>
        updateStickyTextFilter('class', 'match', classFilter, nextMode);
      const setHeap = (next: string | undefined) =>
        replaceMatrixParam('heap', next !== '' ? next : undefined);

      return m(
        DetailsShell,
        {
          title: rowCountHeading('Objects', count),
          fillHeight: true,
        },
        m('.pf-hde-grid-layout', [
          m(ClassFilterBar, {
            engine,
            comboboxQuery: buildDistinctClassesQuery(activeDump),
            cacheKey: `${activeDump.upid}:${activeDump.ts}:objects`,
            value: classFilter,
            mode,
            onValueChange: setClass,
            onModeChange: setMode,
            hasExtraFilters: heapFilter !== undefined,
            onClearAll: () => setHeap(undefined),
            extraControls:
              heaps.length > 1 || heapFilter !== undefined
                ? m('.pf-hde-filter-bar__group', [
                    m('span.pf-hde-filter-bar__label', 'Heap'),
                    m(
                      Select,
                      {
                        value: heapFilter ?? '',
                        onchange: (e: Event) => {
                          const v = (e.target as HTMLSelectElement).value;
                          setHeap(v !== '' ? v : undefined);
                        },
                      },
                      [
                        m(
                          'option',
                          {value: '', selected: heapFilter === undefined},
                          'All heaps',
                        ),
                        heaps.map((h) =>
                          m(
                            'option',
                            {value: h, selected: heapFilter === h},
                            h,
                          ),
                        ),
                      ],
                    ),
                  ])
                : undefined,
          }),
          m(
            '.pf-hde-grid-layout__body',
            m(DataGrid, {
              schema: makeUiSchema(links, potentiallyMergedClasses),
              data: datasource,
              fillHeight: true,
              initialColumns: [
                {id: 'id', field: 'id'},
                {id: 'cls', field: 'cls'},
                {id: 'retained', field: 'retained', sort: 'DESC' as const},
                {id: 'retained_native', field: 'retained_native'},
                {id: 'retained_count', field: 'retained_count'},
                {id: 'self_size', field: 'self_size'},
                {id: 'native_size', field: 'native_size'},
                {id: 'reachable_size', field: 'reachable_size'},
                {id: 'reachable_native', field: 'reachable_native'},
                {id: 'reachable_count', field: 'reachable_count'},
                {id: 'heap', field: 'heap'},
              ],
              filters: [],
              disableFilterControls: true,
              showExportButton: true,
            }),
          ),
        ]),
      );
    },
  };
}
