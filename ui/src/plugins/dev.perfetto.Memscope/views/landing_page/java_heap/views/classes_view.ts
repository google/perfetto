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
import {AtomicTaskQueue} from '../../../../../../base/async_memo';
import {Memo} from '../../../../../../base/memo';
import {sqliteString} from '../../../../../../base/string_utils';
import type {Engine} from '../../../../../../trace_processor/engine';
import type {SqlValue} from '../../../../../../trace_processor/query_result';
import {DataGrid} from '../../../../../../components/widgets/datagrid/datagrid';
import {SQLDataSource} from '../../../../../../components/widgets/datagrid/sql_data_source';
import type {Column} from '../../../../../../components/widgets/datagrid/model';
import {SqlCombobox} from '../../../../../../components/widgets/sql_combobox';
import {
  type HrefFn,
  sizeRenderer,
  countRenderer,
  COL_INFO,
  colHeader,
} from '../components';
import {dumpFilterSql} from '../queries';
import type {HeapDump} from '../types';
import type {ColumnSchema} from '../../../../../../components/widgets/datagrid/datagrid_schema';
import {Anchor} from '../../../../../../widgets/anchor';
import {Button} from '../../../../../../widgets/button';
import {ClassNameWithWarning} from '../../../../../../components/merged_class_warning';

interface ClassesViewAttrs {
  readonly engine: Engine;
  readonly activeDump: HeapDump;
  readonly hrefFor: HrefFn;
  readonly rootClassFilter?: string;
  readonly onRootClassFilterChange: (rootClass: string | undefined) => void;
  readonly potentiallyMergedClasses: ReadonlySet<string>;
}

const BASE_PREAMBLE =
  'INCLUDE PERFETTO MODULE android.memory.heap_graph.heap_graph_class_aggregation';

const ROOT_CLASSES_QUERY = `
  SELECT DISTINCT coalesce(deobfuscated_name, name) AS value
  FROM heap_graph_class
  WHERE coalesce(deobfuscated_name, name) IS NOT NULL
`;

const ROOT_SUBCLASSES_TABLE = '_hde_classes_root_subclasses';

function buildPreamble(rootClassFilter?: string): string {
  if (rootClassFilter === undefined) {
    return BASE_PREAMBLE;
  }
  return `
    ${BASE_PREAMBLE};
    CREATE OR REPLACE PERFETTO TABLE ${ROOT_SUBCLASSES_TABLE} AS
    GRAPH DFS TREE
      NODES heap_graph_class
      EDGES (
        SELECT superclass_id AS src, id AS dst
        FROM heap_graph_class
        WHERE superclass_id IS NOT NULL
      )
      FROM (
        SELECT id FROM heap_graph_class
        WHERE coalesce(deobfuscated_name, name) = ${sqliteString(rootClassFilter)}
      )
    |> SELECT id;
  `;
}

function buildQuery(activeDump: HeapDump, rootClassFilter?: string): string {
  const joinClause =
    rootClassFilter !== undefined
      ? `\n    JOIN ${ROOT_SUBCLASSES_TABLE} s ON a.type_id = s.id`
      : '';
  return `
    SELECT
      a.type_name AS cls,
      a.reachable_obj_count AS cnt,
      a.reachable_size_bytes AS shallow,
      a.reachable_native_size_bytes AS native_shallow,
      a.dominated_size_bytes AS retained,
      a.dominated_native_size_bytes AS retained_native,
      a.dominated_obj_count AS retained_count
    FROM android_heap_graph_class_aggregation a${joinClause}
    WHERE a.reachable_obj_count > 0 AND ${dumpFilterSql(activeDump, 'a')}
  `;
}

function makeUiSchema(
  hrefFor: HrefFn,
  potentiallyMergedClasses: ReadonlySet<string>,
): ColumnSchema {
  return {
    cls: {
      title: 'Class',
      columnType: 'text',
      cellRenderer: (value: SqlValue) =>
        m(ClassNameWithWarning, {
          name: m(
            Anchor,
            {
              href: hrefFor({kind: 'java-objects', cls: String(value)}),
            },
            String(value),
          ),
          potentiallyMerged: potentiallyMergedClasses.has(String(value)),
        }),
    },
    cnt: {
      title: 'Count',
      columnType: 'quantitative',
      cellRenderer: countRenderer,
    },
    shallow: {
      title: colHeader('Shallow', COL_INFO.shallow),
      titleString: 'Shallow',
      columnType: 'quantitative',
      cellRenderer: sizeRenderer,
    },
    native_shallow: {
      title: colHeader('Shallow Native', COL_INFO.shallowNative),
      titleString: 'Shallow Native',
      columnType: 'quantitative',
      cellRenderer: sizeRenderer,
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
    retained_count: {
      title: colHeader('Retained #', COL_INFO.retainedCount),
      titleString: 'Retained #',
      columnType: 'quantitative',
      cellRenderer: countRenderer,
    },
  };
}

const INITIAL_COLUMNS: readonly Column[] = [
  {id: 'cls', field: 'cls'},
  {id: 'cnt', field: 'cnt'},
  {id: 'shallow', field: 'shallow'},
  {id: 'native_shallow', field: 'native_shallow'},
  {id: 'retained', field: 'retained', sort: 'DESC' as const},
  {id: 'retained_native', field: 'retained_native'},
  {id: 'retained_count', field: 'retained_count'},
];

export function ClassesView(): m.Component<ClassesViewAttrs> {
  const queue = new AtomicTaskQueue();
  const datasourceMemo = new Memo<SQLDataSource>();

  return {
    onremove() {
      datasourceMemo.dispose();
    },
    view(vnode) {
      const {
        engine,
        activeDump,
        hrefFor,
        rootClassFilter,
        onRootClassFilterChange,
        potentiallyMergedClasses,
      } = vnode.attrs;

      const datasource = datasourceMemo.use({
        key: {upid: activeDump.upid, ts: activeDump.ts, rootClassFilter},
        compute: () =>
          new SQLDataSource({
            engine,
            queue,
            tableOrSubquery: buildQuery(activeDump, rootClassFilter),
            preamble: buildPreamble(rootClassFilter),
          }),
      });

      const toolbarFilters = m('.pf-hde-objects-filters', [
        m('label.pf-hde-heading-control', [
          m(SqlCombobox, {
            className: 'pf-hde-objects-class-filter',
            engine,
            query: ROOT_CLASSES_QUERY,
            cacheKey: `${activeDump.upid}:${activeDump.ts}`,
            value: rootClassFilter ?? '',
            placeholder: 'Filter by root class...',
            icon: 'account_tree',
            onChange: (value: string) =>
              onRootClassFilterChange(value !== '' ? value : undefined),
          }),
        ]),
        rootClassFilter !== undefined &&
          m(Button, {
            icon: 'close',
            title: 'Clear root class filter',
            onclick: () => onRootClassFilterChange(undefined),
          }),
      ]);

      return m(DataGrid, {
        schema: makeUiSchema(hrefFor, potentiallyMergedClasses),
        data: datasource,
        fillHeight: true,
        initialColumns: INITIAL_COLUMNS,
        filters: [],
        disableFilterControls: true,
        toolbarItemsLeft: toolbarFilters,
      });
    },
  };
}
