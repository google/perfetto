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
import {Memo} from '../../../../base/memo';
import {sqliteString} from '../../../../base/string_utils';
import {DataGrid} from '../../../../components/widgets/datagrid/datagrid';
import type {ColumnSchema} from '../../../../components/widgets/datagrid/datagrid_schema';
import {SQLDataSource} from '../../../../components/widgets/datagrid/sql_data_source';
import type {Engine} from '../../../../trace_processor/engine';
import type {SqlValue} from '../../../../trace_processor/query_result';
import {Anchor} from '../../../../widgets/anchor';
import {Button, ButtonVariant} from '../../../../widgets/button';
import {DetailsShell} from '../../../../widgets/details_shell';
import {EmptyState} from '../../../../widgets/empty_state';
import {
  buildTextMatchSql,
  ClassFilterBar,
  COL_INFO,
  countRenderer,
  type HeapLinks,
  readStickyTextFilter,
  RowCounter,
  rowCountHeading,
  shortClassName,
  sizeRenderer,
  type TextMatchMode,
  updateStickyTextFilter,
} from '../components';
import {fmtHex} from '../format';
import {readStickyParam, replaceMatrixParam} from '../nav_state';
import {dumpFilterSql} from '../queries';
import type {HeapDump} from '../types';

function buildBaseQuery(activeDump: HeapDump): string {
  return `
    SELECT
      o.id,
      ifnull(c.deobfuscated_name, c.name) AS cls,
      o.self_size,
      o.native_size,
      od.array_element_count AS element_count,
      ifnull(o.heap_type, 'default') AS heap,
      CAST(od.array_data_hash AS TEXT) AS array_hash
    FROM heap_graph_object o
    JOIN heap_graph_class c ON o.type_id = c.id
    LEFT JOIN heap_graph_object_data od ON o.object_data_id = od.id
    WHERE o.reachable != 0
      AND ${dumpFilterSql(activeDump, 'o')}
      AND od.array_data_hash IS NOT NULL
  `;
}

function buildFilteredQuery(activeDump: HeapDump, whereSql?: string): string {
  const base = buildBaseQuery(activeDump);
  if (whereSql === undefined || whereSql === '') return base;
  return `SELECT * FROM (${base}) WHERE ${whereSql}`;
}

function buildDistinctArrayClassesQuery(activeDump: HeapDump): string {
  return `
    SELECT DISTINCT ifnull(c.deobfuscated_name, c.name) AS value
    FROM heap_graph_object o
    JOIN heap_graph_class c ON o.type_id = c.id
    JOIN heap_graph_object_data od ON o.object_data_id = od.id
    WHERE o.reachable != 0
      AND ${dumpFilterSql(activeDump, 'o')}
      AND od.array_data_hash IS NOT NULL
  `;
}

function makeUiSchema(links: HeapLinks): ColumnSchema {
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
    cls: {
      title: 'Class',
      columnType: 'text',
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
    element_count: {
      title: 'Elements',
      columnType: 'quantitative',
      cellRenderer: countRenderer,
    },
    heap: {
      title: 'Heap',
      columnType: 'text',
    },
    array_hash: {
      title: 'Content Hash',
      columnType: 'text',
    },
  };
}

interface ArraysViewAttrs {
  readonly engine: Engine;
  readonly activeDump: HeapDump;
  readonly links: HeapLinks;
  readonly initialClass?: string;
  readonly initialArrayHash?: string;
  readonly hasFieldValues?: boolean;
}

export function ArraysView(): m.Component<ArraysViewAttrs> {
  const datasourceMemo = new Memo<SQLDataSource>();
  const counter = new RowCounter();

  return {
    onremove() {
      datasourceMemo.dispose();
      counter.dispose();
    },
    view(vnode) {
      const {
        engine,
        activeDump,
        links,
        initialClass,
        initialArrayHash,
        hasFieldValues,
      } = vnode.attrs;

      if (hasFieldValues === false) {
        return m(
          DetailsShell,
          {title: 'Arrays', fillHeight: true},
          m(EmptyState, {
            icon: 'data_array',
            title: 'Array data requires an ART heap dump (.hprof)',
            fillHeight: true,
          }),
        );
      }

      const {value: classFilter, mode} = readStickyTextFilter(
        initialClass,
        'class',
        'match',
      );
      const arrayHash = readStickyParam('ah', initialArrayHash);
      const normalizedHash =
        arrayHash !== undefined && arrayHash !== '' ? arrayHash : undefined;

      const whereParts: string[] = [];
      const classWhere = buildTextMatchSql('cls', classFilter, mode);
      if (classWhere !== undefined) whereParts.push(classWhere);
      if (normalizedHash !== undefined) {
        whereParts.push(`array_hash = ${sqliteString(normalizedHash)}`);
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
          }),
      });

      const setClass = (next: string | undefined) =>
        updateStickyTextFilter('class', 'match', next, mode);
      const setMode = (nextMode: TextMatchMode) =>
        updateStickyTextFilter('class', 'match', classFilter, nextMode);
      const clearHash = () => replaceMatrixParam('ah', undefined);

      return m(
        DetailsShell,
        {
          title: rowCountHeading(
            'Arrays',
            counter.use({engine, query: baseQuery, filters: [], whereSql}),
          ),
          fillHeight: true,
        },
        m('.pf-hde-grid-layout', [
          m(ClassFilterBar, {
            engine,
            comboboxQuery: buildDistinctArrayClassesQuery(activeDump),
            cacheKey: `${activeDump.upid}:${activeDump.ts}:arrays`,
            value: classFilter,
            mode,
            label: 'Array class',
            placeholder: 'Filter by array class…',
            icon: 'data_array',
            onValueChange: setClass,
            onModeChange: setMode,
            hasExtraFilters: normalizedHash !== undefined,
            onClearAll: clearHash,
            extraControls:
              normalizedHash !== undefined
                ? m('.pf-hde-filter-bar__chip', [
                    `hash=${normalizedHash}`,
                    m(Button, {
                      icon: 'close',
                      compact: true,
                      variant: ButtonVariant.Minimal,
                      title: 'Clear content hash filter',
                      onclick: clearHash,
                    }),
                  ])
                : undefined,
          }),
          m(
            '.pf-hde-grid-layout__body',
            m(DataGrid, {
              schema: makeUiSchema(links),
              data: datasource,
              fillHeight: true,
              initialColumns: [
                {id: 'id', field: 'id'},
                {id: 'cls', field: 'cls'},
                {id: 'self_size', field: 'self_size'},
                {id: 'native_size', field: 'native_size'},
                {id: 'element_count', field: 'element_count'},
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
