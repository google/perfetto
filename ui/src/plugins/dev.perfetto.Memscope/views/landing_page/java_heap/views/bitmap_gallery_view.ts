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
import type {Row} from '../../../../../../trace_processor/query_result';
import {Spinner} from '../../../../../../widgets/spinner';
import {EmptyState} from '../../../../../../widgets/empty_state';
import {Select} from '../../../../../../widgets/select';
import {Button, ButtonVariant} from '../../../../../../widgets/button';
import {Icon} from '../../../../../../widgets/icon';
import {DataGrid} from '../../../../../../components/widgets/datagrid/datagrid';
import type {ColumnSchema} from '../../../../../../components/widgets/datagrid/datagrid_schema';
import type {Filter} from '../../../../../../components/widgets/datagrid/model';
import type {BitmapListRow, InstanceDetail} from '../types';
import {fmtSize, fmtHex} from '../format';
import {
  type HrefFn,
  sizeRenderer,
  countRenderer,
  shortClassName,
  BitmapImage,
  renderPath,
  colHeader,
  COL_INFO,
} from '../components';
import type {PathEntry} from '../types';
import * as queries from '../queries';
import type {HeapDump} from '../types';
import {Anchor} from '../../../../../../widgets/anchor';
import {DetailsShell} from '../../../../../../widgets/details_shell';

const SUMMARY_SCHEMA: ColumnSchema = {
  property: {title: 'Property', columnType: 'text'},
  value: {title: 'Value', columnType: 'text'},
};

function bitmapRowToRow(r: BitmapListRow): Row {
  let retained = 0;
  let retainedNative = 0;
  for (const h of r.row.retainedByHeap) {
    retained += h.java;
    retainedNative += h.native_;
  }
  return {
    id: r.row.id,
    cls: r.row.className,
    dimensions: `${r.width}\u00d7${r.height}`,
    pixel_count: r.pixelCount,
    self_size: r.row.shallowJava,
    native_size: r.row.shallowNative,
    retained,
    retained_native: retainedNative,
    retained_count: r.row.retainedCount,
    reachable_size: r.row.reachableSize,
    reachable_native: r.row.reachableNative,
    reachable_count: r.row.reachableCount,
    heap: r.row.heap,
    buffer_hash: r.bufferHash,
    storage: r.storageType,
    bitmap_id: r.bitmapId === null ? null : r.bitmapId.toString(),
    source_id: r.sourceId === null ? null : r.sourceId.toString(),
    source_process_name: r.sourceProcessName,
    source_pid: r.sourcePid,
    source_storage: r.sourceStorageType,
  };
}

function makeBitmapListSchema(hrefFor: HrefFn): ColumnSchema {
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
    dimensions: {
      title: 'Dimensions',
      columnType: 'text',
      cellRenderer: (value: SqlValue) => String(value ?? ''),
    },
    self_size: {
      title: 'Shallow',
      columnType: 'quantitative',
      cellRenderer: sizeRenderer,
    },
    native_size: {
      title: 'Native',
      columnType: 'quantitative',
      cellRenderer: sizeRenderer,
    },
    retained: {
      title: 'Retained',
      columnType: 'quantitative',
      cellRenderer: sizeRenderer,
    },
    retained_native: {
      title: 'Retained Native',
      columnType: 'quantitative',
      cellRenderer: sizeRenderer,
    },
    retained_count: {
      title: 'Retained #',
      columnType: 'quantitative',
      cellRenderer: countRenderer,
    },
    reachable_size: {
      title: 'Reachable',
      columnType: 'quantitative',
      cellRenderer: sizeRenderer,
    },
    reachable_native: {
      title: 'Reachable Native',
      columnType: 'quantitative',
      cellRenderer: sizeRenderer,
    },
    reachable_count: {
      title: 'Reachable #',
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
    },
    pixel_count: {
      title: 'Pixels',
      columnType: 'quantitative',
    },
    storage: {
      title: colHeader('Storage', COL_INFO.bitmapStorage),
      columnType: 'text',
      cellRenderer: (value: SqlValue) => String(value ?? ''),
    },
    bitmap_id: {
      title: colHeader('Bitmap ID', COL_INFO.bitmapId),
      columnType: 'text',
      cellRenderer: (value: SqlValue) => String(value ?? ''),
    },
    source_id: {
      title: colHeader('Source ID', COL_INFO.bitmapSource),
      columnType: 'text',
      cellRenderer: (value: SqlValue) => String(value ?? ''),
    },
    source_process_name: {
      title: colHeader('Source Process', COL_INFO.bitmapSource),
      columnType: 'text',
      cellRenderer: (value: SqlValue) => String(value ?? ''),
    },
    source_pid: {
      title: colHeader('Source PID', COL_INFO.bitmapSource),
      columnType: 'quantitative',
      cellRenderer: (value: SqlValue) => String(value ?? ''),
    },
    source_storage: {
      title: colHeader('Source Storage', COL_INFO.bitmapSource),
      columnType: 'text',
      cellRenderer: (value: SqlValue) => String(value ?? ''),
    },
  };
}

type PathMode = 'none' | 'shortest' | 'dominator';

const PATH_HEADING: Record<Exclude<PathMode, 'none'>, string> = {
  shortest: 'Shortest Path',
  dominator: 'Dominator Path',
};

interface BitmapCardAttrs {
  readonly row: BitmapListRow;
  readonly engine: Engine;
  readonly activeDump: HeapDump;
  readonly hrefFor: HrefFn;
  readonly pathMode: PathMode;
  readonly pathData?: readonly PathEntry[] | null;
}

function BitmapCard(): m.Component<BitmapCardAttrs> {
  let obs: IntersectionObserver | null = null;
  let bitmap: InstanceDetail['bitmap'] | null | 'loading' | 'error' = null;

  function load(engine: Engine, activeDump: HeapDump, id: number) {
    if (bitmap !== null) return;
    bitmap = 'loading';
    queries
      .getBitmapPixels(engine, activeDump, id)
      .then((result) => {
        bitmap = result ?? 'error';
        m.redraw();
      })
      .catch(() => {
        bitmap = 'error';
        m.redraw();
      });
  }

  return {
    oncreate(vnode) {
      if (!vnode.attrs.row.hasPixelData) return;
      obs = new IntersectionObserver(
        ([entry]) => {
          if (entry!.isIntersecting) {
            load(
              vnode.attrs.engine,
              vnode.attrs.activeDump,
              vnode.attrs.row.row.id,
            );
            obs!.disconnect();
          }
        },
        {rootMargin: '400px'},
      );
      obs.observe(vnode.dom as Element);
    },
    onremove() {
      obs?.disconnect();
    },
    view(vnode) {
      const {row, hrefFor} = vnode.attrs;
      const dpi = row.density > 0 ? row.density : 420;
      const scale = dpi / 160;
      const dpW = Math.round(row.width / scale);
      const dpH = Math.round(row.height / scale);

      const imageArea =
        bitmap !== null && typeof bitmap === 'object'
          ? m(BitmapImage, {
              width: bitmap.width,
              height: bitmap.height,
              format: bitmap.format,
              data: bitmap.data,
            })
          : bitmap === 'loading'
            ? m('span.pf-hde-bitmap-card__secondary', '\u2026')
            : bitmap === 'error'
              ? m('span.pf-hde-bitmap-card__secondary', 'no data')
              : !row.hasPixelData
                ? m('span.pf-hde-bitmap-card__secondary', 'no pixel data')
                : null;

      return m(
        '.pf-hde-bitmap-card',
        m(
          '.pf-hde-bitmap-card__image',
          {
            style: {
              maxWidth: `${dpW}px`,
              maxHeight: '45vh',
              aspectRatio: `${row.width} / ${row.height}`,
            },
          },
          imageArea,
        ),
        m(
          '.pf-hde-bitmap-card__info',
          m(
            'div',
            null,
            m('span.pf-hde-mono', `${row.width}\u00d7${row.height} px`),
            m('span.pf-hde-bitmap-card__secondary', `${dpW}\u00d7${dpH} dp`),
            m('span.pf-hde-bitmap-card__secondary', `@${dpi}dpi`),
            m(
              'span.pf-hde-bitmap-card__secondary',
              fmtSize(row.row.retainedTotal),
            ),
            row.storageType !== null
              ? m('span.pf-hde-bitmap-card__secondary', row.storageType)
              : null,
            row.sourceId !== null
              ? m(
                  'span.pf-hde-bitmap-card__secondary',
                  `from ${row.sourceProcessName ?? '?'} (${row.sourcePid ?? '?'})`,
                )
              : null,
          ),
          m(
            Anchor,
            {
              href: hrefFor({kind: 'java-object', id: row.row.id}),
            },
            'Details',
          ),
        ),
        vnode.attrs.pathMode !== 'none' &&
          vnode.attrs.pathData !== undefined &&
          vnode.attrs.pathData !== null
          ? m(
              '.pf-hde-bitmap-card__path',
              m('.pf-hde-muted-heading', PATH_HEADING[vnode.attrs.pathMode]),
              vnode.attrs.pathData.length > 0
                ? renderPath(vnode.attrs.pathData, hrefFor)
                : m('span.pf-hde-muted', 'No path to GC root.'),
            )
          : null,
      );
    },
  };
}

function globToRegExp(pattern: string): RegExp {
  const escaped = pattern.replace(/[.+^${}()|[\]\\]/g, '\\$&');
  const rx = escaped.replace(/\*/g, '.*').replace(/\?/g, '.');
  return new RegExp(`^${rx}$`);
}

function matchesFilter(row: Row, filter: Filter): boolean {
  const val = row[filter.field];
  switch (filter.op) {
    case 'is null':
      return val === null || val === undefined;
    case 'is not null':
      return val !== null && val !== undefined;
    case '=':
      return val === filter.value;
    case '!=':
      return val !== filter.value;
    case '<':
      return (
        val !== null &&
        val !== undefined &&
        filter.value !== null &&
        val < filter.value
      );
    case '<=':
      return (
        val !== null &&
        val !== undefined &&
        filter.value !== null &&
        val <= filter.value
      );
    case '>':
      return (
        val !== null &&
        val !== undefined &&
        filter.value !== null &&
        val > filter.value
      );
    case '>=':
      return (
        val !== null &&
        val !== undefined &&
        filter.value !== null &&
        val >= filter.value
      );
    case 'in':
      return filter.value.includes(val ?? null);
    case 'not in':
      return !filter.value.includes(val ?? null);
    case 'glob':
      return (
        typeof val === 'string' &&
        typeof filter.value === 'string' &&
        globToRegExp(filter.value).test(val)
      );
    case 'not glob':
      return (
        typeof val !== 'string' ||
        typeof filter.value !== 'string' ||
        !globToRegExp(filter.value).test(val)
      );
  }
}

function formatBitmapFilterChip(filter: Filter): string {
  const label =
    filter.field === 'buffer_hash' ? 'duplicate pixel group' : filter.field;
  switch (filter.op) {
    case 'is null':
    case 'is not null':
      return `${label} ${filter.op}`;
    case 'in':
    case 'not in':
      return `${label} ${filter.op} (${filter.value.length})`;
    default: {
      const raw = String(filter.value ?? '');
      const val =
        filter.field === 'buffer_hash' && raw.length > 14
          ? `${raw.slice(0, 12)}…`
          : raw;
      return `${label} ${filter.op} ${val}`;
    }
  }
}

interface BitmapGalleryViewAttrs {
  readonly engine: Engine;
  readonly activeDump: HeapDump;
  readonly hrefFor: HrefFn;
  readonly clearNavParams: (...keys: string[]) => void;
  readonly hasFieldValues?: boolean;
  readonly filterKey?: string;
  readonly filterDimensions?: string;
}

export function BitmapGalleryView(): m.Component<BitmapGalleryViewAttrs> {
  let rows: readonly BitmapListRow[] | null = null;
  let alive = true;
  let pathMode: PathMode = 'none';
  const pathsFetched: Record<Exclude<PathMode, 'none'>, boolean> = {
    shortest: false,
    dominator: false,
  };
  const pathMaps: Record<
    Exclude<PathMode, 'none'>,
    Map<number, readonly PathEntry[]>
  > = {
    shortest: new Map(),
    dominator: new Map(),
  };
  let localFilters: Filter[] = [];

  function fetchPaths(
    engine: Engine,
    bitmaps: readonly BitmapListRow[],
    mode: Exclude<PathMode, 'none'>,
  ) {
    const ids = bitmaps.map((b) => b.row.id);
    if (ids.length === 0) return;
    const fetcher =
      mode === 'shortest'
        ? queries.fetchShortestPaths
        : queries.fetchDominatorPaths;
    fetcher(engine, ids)
      .then((paths) => {
        if (!alive) return;
        for (const id of ids) {
          pathMaps[mode].set(id, paths.get(id) ?? []);
        }
        pathsFetched[mode] = true;
      })
      .catch(console.error);
  }

  return {
    oninit(vnode) {
      queries
        .getBitmapList(vnode.attrs.engine, vnode.attrs.activeDump)
        .then((r) => {
          if (!alive) return;
          rows = r;
          // Enrich with reachable sizes asynchronously.
          queries
            .enrichWithReachable(
              vnode.attrs.engine,
              r.map((b) => b.row),
            )
            .catch(console.error);
        })
        .catch(console.error);
    },
    onremove() {
      alive = false;
    },
    view(vnode) {
      const {
        engine,
        activeDump,
        hrefFor,
        clearNavParams,
        filterKey,
        filterDimensions,
      } = vnode.attrs;

      if (!rows) {
        return m(
          DetailsShell,
          {title: 'Bitmaps', fillHeight: true, className: 'pf-hde-tab--padded'},
          m('.pf-hde-loading', m(Spinner, {easing: true})),
        );
      }

      if (vnode.attrs.hasFieldValues === false || rows.length === 0) {
        return m(
          DetailsShell,
          {title: 'Bitmaps', fillHeight: true, className: 'pf-hde-tab--padded'},
          m(EmptyState, {
            icon: 'image',
            title:
              vnode.attrs.hasFieldValues === false
                ? 'Bitmap data requires an ART heap dump (.hprof)'
                : 'No bitmap data available',
            fillHeight: true,
          }),
        );
      }

      const urlFilters: Filter[] = [];
      if (filterKey !== undefined) {
        urlFilters.push({field: 'buffer_hash', op: '=', value: filterKey});
      }
      if (filterDimensions !== undefined) {
        urlFilters.push({field: 'dimensions', op: '=', value: filterDimensions});
      }
      const filters: readonly Filter[] = [...urlFilters, ...localFilters];

      const isFiltered = filters.length > 0;
      const withPixels = rows.filter((r) => r.hasPixelData);
      const withoutPixels = rows.filter((r) => !r.hasPixelData);
      const filteredRows = isFiltered
        ? rows.filter((r) => {
            const rowObj = bitmapRowToRow(r);
            return filters.every((f) => matchesFilter(rowObj, f));
          })
        : rows;
      const filteredWithPixels = filteredRows.filter((r) => r.hasPixelData);
      const filteredWithoutPixels = filteredRows.filter((r) => !r.hasPixelData);
      const totalRetained = filteredRows.reduce(
        (sum, r) => sum + r.row.retainedTotal,
        0,
      );

      const bitmapSchema = makeBitmapListSchema(hrefFor);
      const bitmapColumns = [
        {id: 'id', field: 'id'},
        {id: 'cls', field: 'cls'},
        {id: 'dimensions', field: 'dimensions'},
        {id: 'storage', field: 'storage'},
        {id: 'source_process_name', field: 'source_process_name'},
        {id: 'source_pid', field: 'source_pid'},
        {id: 'source_storage', field: 'source_storage'},
        {id: 'self_size', field: 'self_size'},
        {id: 'native_size', field: 'native_size'},
        {id: 'retained', field: 'retained'},
        {id: 'retained_native', field: 'retained_native'},
        {id: 'retained_count', field: 'retained_count'},
        {id: 'reachable_size', field: 'reachable_size'},
        {id: 'reachable_native', field: 'reachable_native'},
        {id: 'reachable_count', field: 'reachable_count'},
        {id: 'bitmap_id', field: 'bitmap_id'},
        {id: 'source_id', field: 'source_id'},
        {id: 'buffer_hash', field: 'buffer_hash'},
      ];
      const clearAllFilters = () => {
        localFilters = [];
        const keysToClear: string[] = [];
        if (filterKey !== undefined) keysToClear.push('filterKey');
        if (filterDimensions !== undefined) keysToClear.push('dimensions');
        if (keysToClear.length > 0) clearNavParams(...keysToClear);
      };
      const onFiltersChanged = (f: readonly Filter[]) => {
        const remaining = [...f];
        const keysToClear: string[] = [];
        if (filterKey !== undefined) {
          const idx = remaining.findIndex(
            (flt) =>
              flt.field === 'buffer_hash' &&
              flt.op === '=' &&
              flt.value === filterKey,
          );
          if (idx === -1) {
            keysToClear.push('filterKey');
          } else {
            remaining.splice(idx, 1);
          }
        }
        if (filterDimensions !== undefined) {
          const idx = remaining.findIndex(
            (flt) =>
              flt.field === 'dimensions' &&
              flt.op === '=' &&
              flt.value === filterDimensions,
          );
          if (idx === -1) {
            keysToClear.push('dimensions');
          } else {
            remaining.splice(idx, 1);
          }
        }
        localFilters = remaining;
        if (keysToClear.length > 0) clearNavParams(...keysToClear);
      };

      const showWithPixelsGrid =
        withPixels.length > 0 && (!isFiltered || filteredWithPixels.length > 0);
      const showWithoutPixelsGrid =
        withoutPixels.length > 0 &&
        (!isFiltered || filteredWithoutPixels.length > 0);

      return m(
        DetailsShell,
        {
          title: isFiltered
            ? `Bitmaps (${filteredRows.length.toLocaleString()} of ${rows.length.toLocaleString()})`
            : `Bitmaps (${rows.length.toLocaleString()})`,
          fillHeight: true,
          className: 'pf-hde-tab--padded',
          buttons: m(
            'label',
            {class: 'pf-hde-heading-control'},
            m('span.pf-hde-heading-control__label', 'Path'),
            m(
              Select,
              {
                onchange: (e: Event) => {
                  const value = (e.target as HTMLSelectElement)
                    .value as PathMode;
                  pathMode = value;
                  if (value !== 'none' && !pathsFetched[value]) {
                    fetchPaths(engine, rows!, value);
                  }
                },
              },
              [
                m(
                  'option',
                  {value: 'none', selected: pathMode === 'none'},
                  'None',
                ),
                m(
                  'option',
                  {value: 'shortest', selected: pathMode === 'shortest'},
                  'Shortest path',
                ),
                m(
                  'option',
                  {value: 'dominator', selected: pathMode === 'dominator'},
                  'Dominator path',
                ),
              ],
            ),
          ),
        },
        [
          isFiltered &&
            m('.pf-hde-bitmap-filter-bar.pf-hde-mb-4', [
              m('.pf-hde-bitmap-filter-bar__info', [
                m(Icon, {icon: 'filter_list'}),
                m(
                  'span',
                  `Showing ${filteredRows.length.toLocaleString()} of ${rows.length.toLocaleString()} bitmaps`,
                ),
                filters.map((f, i) =>
                  m(
                    'span.pf-hde-bitmap-filter-bar__chip',
                    {key: `${f.field}-${i}`},
                    formatBitmapFilterChip(f),
                  ),
                ),
              ]),
              m(Button, {
                label: 'Show all bitmaps',
                icon: 'close',
                variant: ButtonVariant.Outlined,
                compact: true,
                onclick: clearAllFilters,
              }),
            ]),
          m('.pf-hde-card.pf-hde-mb-4', [
            m(DataGrid, {
              schema: SUMMARY_SCHEMA,
              data: [
                {
                  property: isFiltered ? 'Matching bitmaps' : 'Total bitmaps',
                  value: isFiltered
                    ? `${filteredRows.length.toLocaleString()} of ${rows.length.toLocaleString()}`
                    : String(rows.length),
                },
                ...(filteredWithPixels.length > 0
                  ? [
                      {
                        property: 'With pixel data',
                        value: String(filteredWithPixels.length),
                      },
                    ]
                  : []),
                {
                  property: isFiltered
                    ? 'Retained (filtered)'
                    : 'Total retained',
                  value: fmtSize(totalRetained),
                },
              ],
              initialColumns: [
                {id: 'property', field: 'property'},
                {id: 'value', field: 'value'},
              ],
            }),
          ]),
          isFiltered &&
            filteredRows.length === 0 &&
            m(
              '.pf-hde-card.pf-hde-mb-4',
              m(
                EmptyState,
                {
                  icon: 'filter_list_off',
                  title: 'No bitmaps match the current filter',
                },
                m(Button, {
                  label: 'Show all bitmaps',
                  variant: ButtonVariant.Outlined,
                  onclick: clearAllFilters,
                }),
              ),
            ),
          filteredWithPixels.length > 0
            ? m(
                '.pf-hde-mb-4',
                filteredWithPixels.map((r) =>
                  m(BitmapCard, {
                    key: r.row.id,
                    row: r,
                    engine,
                    activeDump,
                    hrefFor,
                    pathMode,
                    pathData:
                      pathMode === 'none'
                        ? undefined
                        : (pathMaps[pathMode].get(r.row.id) ?? null),
                  }),
                ),
              )
            : null,
          showWithPixelsGrid
            ? m('.pf-hde-mb-4', [
                m(
                  'h3',
                  {class: 'pf-hde-muted-heading'},
                  `${filteredWithPixels.length} bitmap${filteredWithPixels.length === 1 ? '' : 's'} with pixel data`,
                ),
                m(DataGrid, {
                  schema: bitmapSchema,
                  data: withPixels.map(bitmapRowToRow),
                  initialColumns: bitmapColumns,
                  filters,
                  onFiltersChanged,
                }),
              ])
            : null,
          showWithoutPixelsGrid
            ? m('.pf-hde-mb-4', [
                m(
                  'h3',
                  {class: 'pf-hde-muted-heading pf-hde-mt-4'},
                  `${filteredWithoutPixels.length} bitmap${filteredWithoutPixels.length === 1 ? '' : 's'} without pixel data`,
                ),
                m(DataGrid, {
                  schema: bitmapSchema,
                  data: withoutPixels.map(bitmapRowToRow),
                  initialColumns: bitmapColumns,
                  filters,
                  onFiltersChanged,
                }),
              ])
            : null,
        ],
      );
    },
  };
}
