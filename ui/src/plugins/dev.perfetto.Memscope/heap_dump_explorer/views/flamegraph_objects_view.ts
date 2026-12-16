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
import {DataGrid} from '../../../../components/widgets/datagrid/datagrid';
import type {ColumnSchema} from '../../../../components/widgets/datagrid/datagrid_schema';
import {SQLDataSource} from '../../../../components/widgets/datagrid/sql_data_source';
import type {Engine} from '../../../../trace_processor/engine';
import type {SqlValue} from '../../../../trace_processor/query_result';
import {Anchor} from '../../../../widgets/anchor';
import {DetailsShell} from '../../../../widgets/details_shell';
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
import {parsePathHashes} from '../nav_state';

interface FlamegraphObjectsViewAttrs {
  readonly engine: Engine;
  readonly links: HeapLinks;
  readonly pathHashes?: string;
  readonly isDominator: boolean;
  readonly showBackToTimeline?: boolean;
  readonly potentiallyMergedClasses: ReadonlySet<string>;
}

export function flamegraphObjectsPreamble(isDominator: boolean): string {
  const hashModule = isDominator
    ? 'android.memory.heap_graph.dominator_class_tree'
    : 'android.memory.heap_graph.class_tree';
  return `${SQL_PREAMBLE};\nINCLUDE PERFETTO MODULE ${hashModule}`;
}

export function flamegraphQuery(
  pathHashes: string,
  isDominator: boolean,
): string | undefined {
  const parsed = parsePathHashes(pathHashes);
  if (parsed === undefined) return undefined;
  const hashTable = isDominator
    ? '_heap_graph_dominator_path_hashes'
    : '_heap_graph_path_hashes';
  const values = parsed.map((v) => `(${v})`).join(', ');
  return `
    WITH _hde_sel(path_hash) AS (VALUES ${values})
    SELECT
      o.id,
      ifnull(c.deobfuscated_name, c.name) AS cls,
      o.self_size,
      o.native_size,
      ifnull(d.dominated_size_bytes, o.self_size) AS retained,
      ifnull(d.dominated_native_size_bytes, o.native_size) AS retained_native,
      ifnull(d.dominated_obj_count, 1) AS retained_count,
      a.cumulative_size AS reachable_size,
      a.cumulative_native_size AS reachable_native,
      CAST(a.cumulative_count AS INT) AS reachable_count,
      ifnull(o.heap_type, 'default') AS heap,
      od.value_string AS str
    FROM _hde_sel f
    JOIN ${hashTable} h ON h.path_hash = f.path_hash
    JOIN heap_graph_object o ON o.id = h.id
    JOIN heap_graph_class c ON o.type_id = c.id
    LEFT JOIN heap_graph_dominator_tree d ON d.id = o.id
    LEFT JOIN heap_graph_object_data od ON o.object_data_id = od.id
    LEFT JOIN heap_graph_shortest_path_tree a ON a.id = o.id
  `;
}

function buildFilteredFlamegraphQuery(
  baseQuery: string,
  whereSql?: string,
): string {
  if (whereSql === undefined || whereSql === '') return baseQuery;
  return `SELECT * FROM (${baseQuery}) WHERE ${whereSql}`;
}

function buildDistinctFlamegraphClassesQuery(
  pathHashes: string,
  isDominator: boolean,
): string | undefined {
  const parsed = parsePathHashes(pathHashes);
  if (parsed === undefined) return undefined;
  const hashTable = isDominator
    ? '_heap_graph_dominator_path_hashes'
    : '_heap_graph_path_hashes';
  const values = parsed.map((v) => `(${v})`).join(', ');
  return `
    WITH _hde_sel(path_hash) AS (VALUES ${values})
    SELECT DISTINCT ifnull(c.deobfuscated_name, c.name) AS value
    FROM _hde_sel f
    JOIN ${hashTable} h ON h.path_hash = f.path_hash
    JOIN heap_graph_object o ON o.id = h.id
    JOIN heap_graph_class c ON o.type_id = c.id
  `;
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

export function FlamegraphObjectsView(): m.Component<FlamegraphObjectsViewAttrs> {
  // The data source depends on the selected flamegraph node (pathHashes),
  // which changes within this component's lifetime. Memo recreates it on
  // change and disposes the previous one (SQLDataSource is a Disposable).
  const datasourceMemo = new Memo<SQLDataSource>();
  const counter = new RowCounter();

  return {
    onremove() {
      datasourceMemo.dispose();
      counter.dispose();
    },
    view(vnode) {
      const {links, showBackToTimeline, potentiallyMergedClasses} = vnode.attrs;
      const {pathHashes, isDominator, engine} = vnode.attrs;

      const {value: classFilter, mode} = readStickyTextFilter(
        undefined,
        'class',
        'match',
      );
      const whereSql = buildTextMatchSql('cls', classFilter, mode);

      const preamble = flamegraphObjectsPreamble(isDominator);
      const baseQuery = pathHashes
        ? flamegraphQuery(pathHashes, isDominator)
        : undefined;
      const classesQuery = pathHashes
        ? buildDistinctFlamegraphClassesQuery(pathHashes, isDominator)
        : undefined;
      const datasource =
        baseQuery !== undefined
          ? datasourceMemo.use({
              key: {pathHashes, isDominator, whereSql},
              compute: () =>
                new SQLDataSource({
                  engine,
                  tableOrSubquery: buildFilteredFlamegraphQuery(
                    baseQuery,
                    whereSql,
                  ),
                  preamble,
                }),
            })
          : undefined;

      if (
        datasource === undefined ||
        baseQuery === undefined ||
        classesQuery === undefined
      ) {
        return m(
          DetailsShell,
          {
            title: 'Flamegraph Objects',
            fillHeight: true,
            className: 'pf-hde-tab--padded',
          },
          m(
            '.pf-hde-card.pf-hde-mb-3',
            m(
              'p',
              'No flamegraph selection found. Select a node in the ',
              'flamegraph and choose "Open in Memory Explorer" to see objects here.',
            ),
          ),
        );
      }

      const setClass = (next: string | undefined) =>
        updateStickyTextFilter('class', 'match', next, mode);
      const setMode = (nextMode: TextMatchMode) =>
        updateStickyTextFilter('class', 'match', classFilter, nextMode);

      return m(
        DetailsShell,
        {
          title: rowCountHeading(
            'Flamegraph Objects',
            counter.use({
              engine,
              query: baseQuery,
              preamble,
              filters: [],
              whereSql,
            }),
          ),
          fillHeight: true,
          buttons: showBackToTimeline
            ? m(
                Anchor,
                {class: 'pf-hde-download-link', href: '#!/viewer'},
                'Back to Timeline',
              )
            : null,
        },
        m('.pf-hde-grid-layout', [
          m(ClassFilterBar, {
            engine,
            comboboxQuery: classesQuery,
            preamble,
            cacheKey: `${isDominator ? '1' : '0'}:${pathHashes}`,
            value: classFilter,
            mode,
            onValueChange: setClass,
            onModeChange: setMode,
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
                {id: 'self_size', field: 'self_size'},
                {id: 'native_size', field: 'native_size'},
                {id: 'retained', field: 'retained'},
                {id: 'retained_native', field: 'retained_native'},
                {id: 'retained_count', field: 'retained_count'},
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
