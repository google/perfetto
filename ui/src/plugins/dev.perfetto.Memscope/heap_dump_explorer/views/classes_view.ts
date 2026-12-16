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
import {AtomicTaskQueue} from '../../../../base/async_memo';
import {Memo} from '../../../../base/memo';
import {sqliteString} from '../../../../base/string_utils';
import {ClassNameWithWarning} from '../../../../components/merged_class_warning';
import {DataGrid} from '../../../../components/widgets/datagrid/datagrid';
import type {ColumnSchema} from '../../../../components/widgets/datagrid/datagrid_schema';
import {SQLDataSource} from '../../../../components/widgets/datagrid/sql_data_source';
import {SqlCombobox} from '../../../../components/widgets/sql_combobox';
import type {Engine} from '../../../../trace_processor/engine';
import type {SqlValue} from '../../../../trace_processor/query_result';
import {Anchor} from '../../../../widgets/anchor';
import {Button, ButtonVariant} from '../../../../widgets/button';
import {DetailsShell} from '../../../../widgets/details_shell';
import {TextInput} from '../../../../widgets/text_input';
import {
  COL_INFO,
  countRenderer,
  type HeapLinks,
  RowCounter,
  rowCountHeading,
  sizeRenderer,
  sqlContainsLike,
} from '../components';
import {readStickyParam, replaceMatrixParam} from '../nav_state';
import {dumpFilterSql} from '../queries';
import type {HeapDump} from '../types';

interface ClassesViewAttrs {
  readonly engine: Engine;
  readonly activeDump: HeapDump;
  readonly links: HeapLinks;
  readonly initialRootClass?: string;
  readonly initialQuery?: string;
  readonly potentiallyMergedClasses: ReadonlySet<string>;
}

const BASE_PREAMBLE =
  'INCLUDE PERFETTO MODULE android.memory.heap_graph.heap_graph_class_aggregation';

const ROOT_SUBCLASSES_TABLE = '_hde_classes_root_subclasses';

const ROOT_CLASSES_QUERY = `
  SELECT DISTINCT coalesce(deobfuscated_name, name) AS value
  FROM heap_graph_class
  WHERE coalesce(deobfuscated_name, name) IS NOT NULL
`;

function buildPreamble(rootClass?: string): string {
  if (rootClass === undefined || rootClass === '') {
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
        WHERE coalesce(deobfuscated_name, name) = ${sqliteString(rootClass)}
      )
    |> SELECT id;
  `;
}

function buildBaseQuery(activeDump: HeapDump): string {
  return `
    SELECT
      a.type_name AS cls,
      a.reachable_obj_count AS cnt,
      a.reachable_size_bytes AS shallow,
      a.reachable_native_size_bytes AS native_shallow,
      a.dominated_size_bytes AS retained,
      a.dominated_native_size_bytes AS retained_native,
      a.dominated_obj_count AS retained_count
    FROM android_heap_graph_class_aggregation a
    WHERE a.reachable_obj_count > 0 AND ${dumpFilterSql(activeDump, 'a')}
  `;
}

function buildFilteredQuery(
  activeDump: HeapDump,
  rootClass?: string,
  nameQuery?: string,
): string {
  const joinClause =
    rootClass !== undefined && rootClass !== ''
      ? `\n    JOIN ${ROOT_SUBCLASSES_TABLE} s ON a.type_id = s.id`
      : '';
  const nameWhere =
    nameQuery !== undefined && nameQuery.trim() !== ''
      ? `\n      AND ${sqlContainsLike('a.type_name', nameQuery.trim())}`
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
    WHERE a.reachable_obj_count > 0 AND ${dumpFilterSql(activeDump, 'a')}${nameWhere}
  `;
}

function makeUiSchema(
  links: HeapLinks,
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
              href: links.href({view: 'objects', params: {cls: String(value)}}),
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
      title: 'Shallow',
      description: COL_INFO.shallow,
      columnType: 'quantitative',
      cellRenderer: sizeRenderer,
    },
    native_shallow: {
      title: 'Shallow Native',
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
  };
}

export function ClassesView(): m.Component<ClassesViewAttrs> {
  const queue = new AtomicTaskQueue();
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
        initialRootClass,
        initialQuery,
        potentiallyMergedClasses,
      } = vnode.attrs;

      const rootClass = readStickyParam('root', initialRootClass);
      const nameQuery = readStickyParam('q', initialQuery);
      const normalizedRoot =
        rootClass !== undefined && rootClass !== '' ? rootClass : undefined;
      const normalizedName =
        nameQuery !== undefined && nameQuery.trim() !== ''
          ? nameQuery
          : undefined;

      const preamble = buildPreamble(normalizedRoot);
      const filteredQuery = buildFilteredQuery(
        activeDump,
        normalizedRoot,
        normalizedName,
      );

      const datasource = datasourceMemo.use({
        key: {
          upid: activeDump.upid,
          ts: activeDump.ts,
          root: normalizedRoot,
          name: normalizedName,
        },
        compute: () =>
          new SQLDataSource({
            engine,
            queue,
            tableOrSubquery: filteredQuery,
            preamble,
          }),
      });

      const whereSql =
        normalizedName !== undefined
          ? sqlContainsLike('cls', normalizedName.trim())
          : undefined;
      // When no superclass filter is active, show (filtered / total) against the
      // full class list; when a superclass filter is active, count the subtree.
      const count = counter.use({
        engine,
        query:
          normalizedRoot !== undefined
            ? filteredQuery
            : buildBaseQuery(activeDump),
        preamble,
        filters: [],
        whereSql: normalizedRoot !== undefined ? undefined : whereSql,
      });

      const isFiltered =
        normalizedRoot !== undefined || normalizedName !== undefined;

      return m(
        DetailsShell,
        {
          title: rowCountHeading('Classes', count),
          fillHeight: true,
        },
        m('.pf-hde-grid-layout', [
          m('.pf-hde-filter-bar', [
            m('.pf-hde-filter-bar__group.pf-hde-filter-bar__group--grow', [
              m('span.pf-hde-filter-bar__label', 'Search'),
              m(TextInput, {
                leftIcon: 'search',
                placeholder: 'Search classes…',
                value: nameQuery ?? '',
                onInput: (next) =>
                  replaceMatrixParam('q', next !== '' ? next : undefined),
              }),
            ]),
            m('.pf-hde-filter-bar__group.pf-hde-filter-bar__group--grow', [
              m('span.pf-hde-filter-bar__label', 'Subclass of'),
              m(SqlCombobox, {
                engine,
                query: ROOT_CLASSES_QUERY,
                cacheKey: `${activeDump.upid}:${activeDump.ts}:root`,
                value: rootClass ?? '',
                placeholder: 'Filter by superclass…',
                icon: 'account_tree',
                onChange: (next) =>
                  replaceMatrixParam('root', next !== '' ? next : undefined),
              }),
            ]),
            isFiltered &&
              m(Button, {
                icon: 'close',
                label: 'Clear',
                variant: ButtonVariant.Minimal,
                compact: true,
                onclick: () => {
                  replaceMatrixParam('q', undefined);
                  replaceMatrixParam('root', undefined);
                },
              }),
          ]),
          m(
            '.pf-hde-grid-layout__body',
            m(DataGrid, {
              schema: makeUiSchema(links, potentiallyMergedClasses),
              data: datasource,
              fillHeight: true,
              initialColumns: [
                {id: 'cls', field: 'cls'},
                {id: 'cnt', field: 'cnt'},
                {id: 'shallow', field: 'shallow'},
                {id: 'native_shallow', field: 'native_shallow'},
                {id: 'retained', field: 'retained', sort: 'DESC' as const},
                {id: 'retained_native', field: 'retained_native'},
                {id: 'retained_count', field: 'retained_count'},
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
