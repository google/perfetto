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
import {AsyncMemo} from '../../../../../../base/async_memo';
import type {Engine} from '../../../../../../trace_processor/engine';
import type {SqlValue} from '../../../../../../trace_processor/query_result';
import {DataGrid} from '../../../../../../components/widgets/datagrid/datagrid';
import {SQLDataSource} from '../../../../../../components/widgets/datagrid/sql_data_source';
import type {Column, Filter} from '../../../../../../components/widgets/datagrid/model';
import {
  type HrefFn,
  sizeRenderer,
  countRenderer,
  RowCounter,
  rowCountHeading,
  COL_INFO,
  colHeader,
} from '../components';
import * as queries from '../queries';
import {dumpFilterSql} from '../queries';
import type {HeapDump} from '../types';
import type {ColumnSchema} from '../../../../../../components/widgets/datagrid/datagrid_schema';
import {Anchor} from '../../../../../../widgets/anchor';
import {DetailsShell} from '../../../../../../widgets/details_shell';
import {ClassNameWithWarning} from '../../../../../../components/merged_class_warning';

interface ClassesViewAttrs {
  readonly engine: Engine;
  readonly activeDump: HeapDump;
  readonly hrefFor: HrefFn;
  readonly clearNavParams: (...keys: string[]) => void;
  readonly rootClassFilter?: string;
  readonly potentiallyMergedClasses: ReadonlySet<string>;
}

const PREAMBLE =
  'INCLUDE PERFETTO MODULE android.memory.heap_graph.heap_graph_class_aggregation';

function buildQuery(activeDump: HeapDump): string {
  return `
    SELECT
      type_name AS cls,
      reachable_obj_count AS cnt,
      reachable_size_bytes AS shallow,
      reachable_native_size_bytes AS native_shallow,
      dominated_size_bytes AS retained,
      dominated_native_size_bytes AS retained_native,
      dominated_obj_count AS retained_count
    FROM android_heap_graph_class_aggregation a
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

export function ClassesView({
  attrs: {engine, activeDump},
}: m.Vnode<ClassesViewAttrs>): m.Component<ClassesViewAttrs> {
  const query = buildQuery(activeDump);
  const datasource = new SQLDataSource({
    engine,
    tableOrSubquery: query,
    preamble: PREAMBLE,
  });
  const counter = new RowCounter();
  const subclassMemo = new AsyncMemo<readonly string[]>();
  let localFilters: Filter[] = [];

  return {
    onremove() {
      datasource.dispose();
      counter.dispose();
      subclassMemo.dispose();
    },
    view(vnode) {
      const {hrefFor, clearNavParams, rootClassFilter, potentiallyMergedClasses} =
        vnode.attrs;
      const subclassNames =
        rootClassFilter !== undefined
          ? subclassMemo.use({
              key: rootClassFilter,
              compute: () =>
                queries.getSubclassNames(engine, activeDump, rootClassFilter),
            }).data
          : undefined;
      const urlFilter: Filter | undefined =
        subclassNames !== undefined && subclassNames.length > 0
          ? {field: 'cls', op: 'in', value: subclassNames}
          : undefined;
      const filters: readonly Filter[] =
        urlFilter !== undefined ? [urlFilter, ...localFilters] : localFilters;

      return m(
        DetailsShell,
        {
          title: rowCountHeading(
            'Classes',
            counter.use({
              engine,
              query,
              preamble: PREAMBLE,
              filters,
            }),
          ),
          fillHeight: true,
        },
        m(DataGrid, {
          schema: makeUiSchema(hrefFor, potentiallyMergedClasses),
          data: datasource,
          fillHeight: true,
          initialColumns: INITIAL_COLUMNS,
          filters,
          onFiltersChanged: (f) => {
            if (urlFilter !== undefined) {
              const urlIdx = f.findIndex(
                (flt) => flt.field === 'cls' && flt.op === 'in',
              );
              if (urlIdx === -1) {
                localFilters = [...f];
                clearNavParams('rootClass');
              } else {
                localFilters = f.filter((_, i) => i !== urlIdx);
              }
            } else {
              localFilters = [...f];
            }
          },
        }),
      );
    },
  };
}
