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
import type {Engine} from '../../../../../../trace_processor/engine';
import type {SqlValue} from '../../../../../../trace_processor/query_result';
import {DataGrid} from '../../../../../../components/widgets/datagrid/datagrid';
import {SQLDataSource} from '../../../../../../components/widgets/datagrid/sql_data_source';
import type {ColumnSchema} from '../../../../../../components/widgets/datagrid/datagrid_schema';
import {fmtHex} from '../format';
import {
  type HrefFn,
  sizeRenderer,
  countRenderer,
  shortClassName,
  SQL_PREAMBLE,
  RowCounter,
  rowCountHeading,
  COL_INFO,
  colHeader,
  classNameCellRenderer,
} from '../components';
import {dumpFilterSql} from '../queries';
import type {HeapDump} from '../types';
import type {Filter} from '../../../../../../components/widgets/datagrid/model';
import {Anchor} from '../../../../../../widgets/anchor';
import {DetailsShell} from '../../../../../../widgets/details_shell';

interface DominatorsViewAttrs {
  readonly engine: Engine;
  readonly activeDump: HeapDump;
  readonly hrefFor: HrefFn;
  readonly potentiallyMergedClasses: ReadonlySet<string>;
}

function buildQuery(activeDump: HeapDump): string {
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

function makeUiSchema(
  hrefFor: HrefFn,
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
        return m(
          Anchor,
          {
            href: hrefFor({kind: 'java-object', id}),
          },
          display,
        );
      },
    },
    retained: {
      title: colHeader('Retained', COL_INFO.retained),
      titleString: 'Retained',
      columnType: 'quantitative',
      cellRenderer: sizeRenderer,
    },
    retained_native: {
      title: colHeader('Retained Native', COL_INFO.retainedNative),
      titleString: 'Retained Native',
      columnType: 'quantitative',
      cellRenderer: sizeRenderer,
    },
    self_size: {
      title: colHeader('Shallow', COL_INFO.shallow),
      titleString: 'Shallow',
      columnType: 'quantitative',
      cellRenderer: sizeRenderer,
    },
    native_size: {
      title: colHeader('Shallow Native', COL_INFO.shallowNative),
      titleString: 'Shallow Native',
      columnType: 'quantitative',
      cellRenderer: sizeRenderer,
    },
    retained_count: {
      title: colHeader('Retained Count', COL_INFO.retainedCount),
      titleString: 'Retained Count',
      columnType: 'quantitative',
      cellRenderer: countRenderer,
    },
    reachable_size: {
      title: colHeader('Reachable', COL_INFO.reachable),
      titleString: 'Reachable',
      columnType: 'quantitative',
      cellRenderer: sizeRenderer,
    },
    reachable_native: {
      title: colHeader('Reachable Native', COL_INFO.reachableNative),
      titleString: 'Reachable Native',
      columnType: 'quantitative',
      cellRenderer: sizeRenderer,
    },
    reachable_count: {
      title: colHeader('Reachable Count', COL_INFO.reachableCount),
      titleString: 'Reachable Count',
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

export function DominatorsView({
  attrs: {engine, activeDump},
}: m.Vnode<DominatorsViewAttrs>): m.Component<DominatorsViewAttrs> {
  const query = buildQuery(activeDump);
  const datasource = new SQLDataSource({
    engine,
    tableOrSubquery: query,
    preamble: SQL_PREAMBLE,
  });
  const counter = new RowCounter();
  // The grid owns its filters; this mirrors them for the row count.
  let filters: readonly Filter[] = [];

  return {
    onremove() {
      datasource.dispose();
      counter.dispose();
    },
    view(vnode) {
      const {hrefFor, potentiallyMergedClasses} = vnode.attrs;

      return m(
        DetailsShell,
        {
          title: rowCountHeading(
            'Dominators',
            counter.use({engine, query, preamble: SQL_PREAMBLE, filters}),
          ),
          fillHeight: true,
        },
        m(DataGrid, {
          schema: makeUiSchema(hrefFor, potentiallyMergedClasses),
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
          onFiltersChanged: (f) => {
            filters = f;
          },
        }),
      );
    },
  };
}
