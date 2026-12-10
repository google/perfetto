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
import {Icons} from '../../../../base/semantic_icons';
import {ClassNameWithWarning} from '../../../../components/merged_class_warning';
import type {
  DataSource,
  DataSourceModel,
} from '../../../../components/widgets/datagrid/data_source';
import {DataGrid} from '../../../../components/widgets/datagrid/datagrid';
import type {ColumnSchema} from '../../../../components/widgets/datagrid/datagrid_schema';
import type {Filter} from '../../../../components/widgets/datagrid/model';
import {SQLDataSource} from '../../../../components/widgets/datagrid/sql_data_source';
import type {Engine} from '../../../../trace_processor/engine';
import type {SqlValue} from '../../../../trace_processor/query_result';
import {Anchor} from '../../../../widgets/anchor';
import {Button, ButtonVariant} from '../../../../widgets/button';
import {DetailsShell} from '../../../../widgets/details_shell';
import {Menu, MenuItem} from '../../../../widgets/menu';
import {Popup, PopupPosition} from '../../../../widgets/popup';
import {TextInput} from '../../../../widgets/text_input';
import {
  ClassSearchFilter,
  COL_INFO,
  colHeader,
  countRenderer,
  type HeapLinks,
  RowCounter,
  rowCountHeading,
  shortClassName,
  sizeRenderer,
} from '../components';
import * as queries from '../queries';
import {dumpFilterSql} from '../queries';
import type {HeapDump} from '../types';

const BASE_CLASS_DEBOUNCE_MS = 150;
const MAX_BASE_CLASS_SUGGESTIONS = 25;
const EMPTY_FILTERS: readonly Filter[] = [];

interface ClassesViewAttrs {
  readonly engine: Engine;
  readonly activeDump: HeapDump;
  readonly links: HeapLinks;
  readonly rootClass: string;
  readonly onRootClassChange: (rootClass: string) => void;
  readonly potentiallyMergedClasses: ReadonlySet<string>;
}

const PREAMBLE =
  'INCLUDE PERFETTO MODULE android.memory.heap_graph.heap_graph_class_aggregation';

function buildQuery(activeDump: HeapDump): string {
  return `
    SELECT
      a.type_id,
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

function filterBaseClasses(
  all: readonly string[],
  query: string,
): readonly string[] {
  const q = query.trim().toLowerCase();
  if (q === '') return all.slice(0, MAX_BASE_CLASS_SUGGESTIONS);
  const shortMatches: string[] = [];
  const fullMatches: string[] = [];
  for (const name of all) {
    if (!name.toLowerCase().includes(q)) continue;
    if (shortClassName(name).toLowerCase().includes(q)) {
      shortMatches.push(name);
    } else {
      fullMatches.push(name);
    }
    if (shortMatches.length >= MAX_BASE_CLASS_SUGGESTIONS) break;
  }
  const combined =
    shortMatches.length >= MAX_BASE_CLASS_SUGGESTIONS
      ? shortMatches
      : [...shortMatches, ...fullMatches];
  return combined.slice(0, MAX_BASE_CLASS_SUGGESTIONS);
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
              href: links.href({
                view: 'objects',
                params: {cls: String(value), matchMode: 'exact'},
              }),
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

export function ClassesView({
  attrs: {engine, activeDump},
}: m.Vnode<ClassesViewAttrs>): m.Component<ClassesViewAttrs> {
  const query = buildQuery(activeDump);
  const rawDatasource = new SQLDataSource({
    engine,
    tableOrSubquery: query,
    preamble: PREAMBLE,
  });
  const classSearch = new ClassSearchFilter();
  const classDatasource = classSearch.wrapDataSource(rawDatasource);
  const counter = new RowCounter();
  const baseClassesMemo = new AsyncMemo<readonly string[]>();
  const subclassIdsMemo = new AsyncMemo<readonly number[]>();

  let rootInput = '';
  let appliedRoot = '';
  let rootDebounceTimer: ReturnType<typeof setTimeout> | undefined;
  let rootPopupOpen = false;
  let rootHighlightIdx = 0;
  let baseClassesRequested = false;

  let baseClassPending = false;
  let baseClassFilter: Filter | undefined;

  function withBaseClassFilter(model: DataSourceModel): DataSourceModel {
    if (baseClassFilter === undefined) return model;
    return {
      ...model,
      filters: [...(model.filters ?? []), baseClassFilter],
    };
  }

  const datasource: DataSource = {
    useRows: (model) => {
      if (baseClassPending) return {isPending: true};
      return classDatasource.useRows(withBaseClassFilter(model));
    },
    useAggregateSummaries: (model) => {
      if (baseClassPending) return {isPending: true};
      return classDatasource.useAggregateSummaries(withBaseClassFilter(model));
    },
    useDistinctValues: (col) => classDatasource.useDistinctValues(col),
    useParameterKeys: (prefix) => classDatasource.useParameterKeys(prefix),
    exportData: (model) =>
      classDatasource.exportData(withBaseClassFilter(model)),
  };

  return {
    onremove() {
      clearTimeout(rootDebounceTimer);
      rootDebounceTimer = undefined;
      baseClassesMemo.dispose();
      subclassIdsMemo.dispose();
      classSearch.dispose();
      rawDatasource.dispose();
      counter.dispose();
    },
    view(vnode) {
      const {links, potentiallyMergedClasses, rootClass, onRootClassChange} =
        vnode.attrs;

      if (rootClass !== rootInput) {
        clearTimeout(rootDebounceTimer);
        rootDebounceTimer = undefined;
        rootInput = rootClass;
        appliedRoot = rootClass;
      }

      const trimmedRoot = appliedRoot.trim();
      const subclassIds =
        trimmedRoot !== ''
          ? subclassIdsMemo.use({
              key: {
                upid: activeDump.upid,
                ts: activeDump.ts,
                root: trimmedRoot,
              },
              compute: () =>
                queries.getSubclassTypeIds(engine, activeDump, trimmedRoot),
            }).data
          : undefined;

      baseClassPending = trimmedRoot !== '' && subclassIds === undefined;
      baseClassFilter =
        trimmedRoot === '' || subclassIds === undefined
          ? undefined
          : subclassIds.length === 0
            ? {field: 'type_id', op: '=' as const, value: -1}
            : {field: 'type_id', op: 'in' as const, value: subclassIds};

      const baseClasses = baseClassesRequested
        ? baseClassesMemo.use({
            key: {upid: activeDump.upid, ts: activeDump.ts},
            compute: () => queries.getBaseClassNames(engine, activeDump),
          }).data
        : undefined;
      const suggestions =
        rootPopupOpen && baseClasses !== undefined
          ? filterBaseClasses(baseClasses, rootInput)
          : [];
      if (rootHighlightIdx >= suggestions.length) {
        rootHighlightIdx = 0;
      }

      const setRootImmediate = (text: string) => {
        clearTimeout(rootDebounceTimer);
        rootDebounceTimer = undefined;
        rootInput = text;
        appliedRoot = text;
        rootPopupOpen = false;
        rootHighlightIdx = 0;
        onRootClassChange(text);
      };

      const onRootInput = (text: string) => {
        rootInput = text;
        baseClassesRequested = true;
        rootPopupOpen = true;
        rootHighlightIdx = 0;
        clearTimeout(rootDebounceTimer);
        rootDebounceTimer = setTimeout(() => {
          rootDebounceTimer = undefined;
          appliedRoot = rootInput;
          m.redraw();
        }, BASE_CLASS_DEBOUNCE_MS);
        onRootClassChange(text);
      };

      const openBaseClassPopup = () => {
        baseClassesRequested = true;
        if (!rootPopupOpen) {
          rootPopupOpen = true;
          rootHighlightIdx = 0;
        }
      };

      const baseClassInput = m(
        Popup,
        {
          isOpen: rootPopupOpen,
          onChange: (shouldOpen: boolean) => {
            if (!shouldOpen) {
              rootPopupOpen = false;
              rootHighlightIdx = 0;
            }
          },
          position: PopupPosition.BottomStart,
          closeOnEscape: true,
          closeOnOutsideClick: true,
          showArrow: false,
          trigger: m(TextInput, {
            className: 'pf-hde-class-search__input',
            leftIcon: 'account_tree',
            placeholder: 'Subclasses of\u2026',
            value: rootInput,
            rightContent:
              rootInput !== '' &&
              m(Button, {
                icon: Icons.Close,
                variant: ButtonVariant.Minimal,
                compact: true,
                title: 'Clear subclass filter',
                onmousedown: (e: MouseEvent) => e.preventDefault(),
                onpointerdown: (e: PointerEvent) => e.stopPropagation(),
                onclick: () => setRootImmediate(''),
              }),
            onInput: onRootInput,
            onfocus: openBaseClassPopup,
            onpointerdown: openBaseClassPopup,
            onblur: () => {
              rootPopupOpen = false;
              rootHighlightIdx = 0;
            },
            onkeydown: (e: KeyboardEvent) => {
              if (e.key === 'ArrowDown') {
                e.preventDefault();
                openBaseClassPopup();
                if (suggestions.length > 0) {
                  rootHighlightIdx = Math.min(
                    rootHighlightIdx + 1,
                    suggestions.length - 1,
                  );
                }
              } else if (e.key === 'ArrowUp') {
                e.preventDefault();
                rootHighlightIdx = Math.max(rootHighlightIdx - 1, 0);
              } else if (e.key === 'Enter') {
                e.preventDefault();
                const picked = rootPopupOpen
                  ? suggestions[rootHighlightIdx]
                  : undefined;
                setRootImmediate(picked ?? rootInput);
              } else if (e.key === 'Escape') {
                if (rootPopupOpen) {
                  rootPopupOpen = false;
                  rootHighlightIdx = 0;
                } else if (rootInput !== '') {
                  setRootImmediate('');
                }
              }
            },
          }),
        },
        m(
          Menu,
          {
            className: 'pf-hde-base-class-menu',
            onmousedown: (e: MouseEvent) => e.preventDefault(),
          },
          baseClasses === undefined
            ? m(MenuItem, {label: 'Loading superclasses\u2026', disabled: true})
            : suggestions.length === 0
              ? m(MenuItem, {label: 'No matching superclasses', disabled: true})
              : suggestions.map((name, idx) =>
                  m(MenuItem, {
                    key: name,
                    label: name,
                    active: idx === rootHighlightIdx,
                    onclick: () => setRootImmediate(name),
                  }),
                ),
        ),
      );

      const combinedFilters = classSearch.combineFilters(EMPTY_FILTERS);
      const countFilters =
        baseClassFilter !== undefined
          ? [...combinedFilters, baseClassFilter]
          : combinedFilters;

      const emptyStateMessage =
        classSearch.emptyStateMessage('classes') ??
        (trimmedRoot !== ''
          ? `No classes extending "${trimmedRoot}"`
          : undefined);

      return m(
        DetailsShell,
        {
          title: rowCountHeading(
            'Classes',
            counter.use({
              engine,
              query,
              preamble: PREAMBLE,
              filters: countFilters,
            }),
          ),
          fillHeight: true,
        },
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
          filters: EMPTY_FILTERS,
          disableFilterControls: true,
          toolbarItemsLeft: [classSearch.renderToolbarInput(), baseClassInput],
          emptyStateMessage,
          showExportButton: true,
        }),
      );
    },
  };
}
