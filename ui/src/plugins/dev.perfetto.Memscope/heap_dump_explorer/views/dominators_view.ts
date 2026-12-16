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

interface DominatorsViewAttrs {
  readonly engine: Engine;
  readonly activeDump: HeapDump;
  readonly links: HeapLinks;
  readonly initialClass?: string;
  readonly potentiallyMergedClasses: ReadonlySet<string>;
}

function buildBaseQuery(activeDump: HeapDump): string {
  return `
    SELECT
      o.id,
      ifnull(c.deobfuscated_name, c.name) AS cls,
      o.self_size,
      o.native_size,
      ifnull(d.dominated_size_bytes, o.self_size) AS retained,
      ifnull(d.dominated_native_size_bytes, o.native_size) AS retained_native,
      d.dominated_obj_count AS retained_count,
      ifnull(o.heap_type, 'default') AS heap,
      o.root_type,
      a.cumulative_size AS reachable_size,
      a.cumulative_native_size AS reachable_native,
      a.cumulative_count AS reachable_count
    FROM heap_graph_dominator_tree d
    JOIN heap_graph_object o ON d.id = o.id
    JOIN heap_graph_class c ON o.type_id = c.id
    LEFT JOIN heap_graph_shortest_path_tree a ON a.id = o.id
    WHERE d.idom_id IS NULL
      AND ${dumpFilterSql(activeDump, 'o')}
  `;
}

function buildFilteredQuery(activeDump: HeapDump, whereSql?: string): string {
  const base = buildBaseQuery(activeDump);
  if (whereSql === undefined || whereSql === '') return base;
  return `SELECT * FROM (${base}) WHERE ${whereSql}`;
}

function buildDistinctDominatorClassesQuery(activeDump: HeapDump): string {
  return `
    SELECT DISTINCT ifnull(c.deobfuscated_name, c.name) AS value
    FROM heap_graph_dominator_tree d
    JOIN heap_graph_object o ON d.id = o.id
    JOIN heap_graph_class c ON o.type_id = c.id
    WHERE d.idom_id IS NULL
      AND ${dumpFilterSql(activeDump, 'o')}
  `;
}

async function loadDistinctRootTypes(
  engine: Engine,
  activeDump: HeapDump,
): Promise<readonly string[]> {
  await engine.query(SQL_PREAMBLE);
  const res = await engine.query(`
    SELECT DISTINCT o.root_type AS root_type
    FROM heap_graph_dominator_tree d
    JOIN heap_graph_object o ON d.id = o.id
    WHERE d.idom_id IS NULL
      AND ${dumpFilterSql(activeDump, 'o')}
      AND o.root_type IS NOT NULL
    ORDER BY o.root_type ASC
  `);
  const roots: string[] = [];
  for (const it = res.iter({root_type: STR_NULL}); it.valid(); it.next()) {
    if (it.root_type !== null) roots.push(it.root_type);
  }
  return roots;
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
        return m(Anchor, links.objectAttrs(id, display), display);
      },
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
    self_size: {
      title: 'Shallow',
      description: COL_INFO.shallow,
      columnType: 'quantitative',
      cellRenderer: sizeRenderer,
    },
    native_size: {
      title: 'Shallow Native',
      description: COL_INFO.shallowNative,
      columnType: 'quantitative',
      cellRenderer: sizeRenderer,
    },
    retained_count: {
      title: 'Retained Count',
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
      title: 'Reachable Count',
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
    root_type: {
      title: 'Root Type',
      columnType: 'text',
    },
  };
}

export function DominatorsView(): m.Component<DominatorsViewAttrs> {
  const datasourceMemo = new Memo<SQLDataSource>();
  const rootTypesMemo = new AsyncMemo<readonly string[]>();
  const counter = new RowCounter();

  return {
    onremove() {
      datasourceMemo.dispose();
      rootTypesMemo.dispose();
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
      const rootTypeFilter = readStickyParam('rt');

      const rootTypes =
        rootTypesMemo.use({
          key: {upid: activeDump.upid, ts: activeDump.ts},
          compute: () => loadDistinctRootTypes(engine, activeDump),
        }).data ?? [];

      const whereParts: string[] = [];
      const classWhere = buildTextMatchSql('cls', classFilter, mode);
      if (classWhere !== undefined) whereParts.push(classWhere);
      if (rootTypeFilter !== undefined && rootTypeFilter !== '') {
        whereParts.push(`root_type = ${sqliteString(rootTypeFilter)}`);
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

      const setClass = (next: string | undefined) =>
        updateStickyTextFilter('class', 'match', next, mode);
      const setMode = (nextMode: TextMatchMode) =>
        updateStickyTextFilter('class', 'match', classFilter, nextMode);
      const setRootType = (next: string | undefined) =>
        replaceMatrixParam('rt', next !== '' ? next : undefined);

      return m(
        DetailsShell,
        {
          title: rowCountHeading(
            'Dominators',
            counter.use({
              engine,
              query: baseQuery,
              preamble: SQL_PREAMBLE,
              filters: [],
              whereSql,
            }),
          ),
          fillHeight: true,
        },
        m('.pf-hde-grid-layout', [
          m(ClassFilterBar, {
            engine,
            comboboxQuery: buildDistinctDominatorClassesQuery(activeDump),
            preamble: SQL_PREAMBLE,
            cacheKey: `${activeDump.upid}:${activeDump.ts}:dominators`,
            value: classFilter,
            mode,
            onValueChange: setClass,
            onModeChange: setMode,
            hasExtraFilters: rootTypeFilter !== undefined,
            onClearAll: () => setRootType(undefined),
            extraControls:
              rootTypes.length > 0 || rootTypeFilter !== undefined
                ? m('.pf-hde-filter-bar__group', [
                    m('span.pf-hde-filter-bar__label', 'Root type'),
                    m(
                      Select,
                      {
                        value: rootTypeFilter ?? '',
                        onchange: (e: Event) => {
                          const v = (e.target as HTMLSelectElement).value;
                          setRootType(v !== '' ? v : undefined);
                        },
                      },
                      [
                        m(
                          'option',
                          {value: '', selected: rootTypeFilter === undefined},
                          'All roots',
                        ),
                        rootTypes.map((rt) =>
                          m(
                            'option',
                            {value: rt, selected: rootTypeFilter === rt},
                            rt,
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
                {id: 'reachable_size', field: 'reachable_size'},
                {id: 'reachable_native', field: 'reachable_native'},
                {id: 'reachable_count', field: 'reachable_count'},
                {id: 'heap', field: 'heap'},
                {id: 'root_type', field: 'root_type'},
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
