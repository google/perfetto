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
import {DataGrid} from '../../../../components/widgets/datagrid/datagrid';
import type {ColumnSchema} from '../../../../components/widgets/datagrid/datagrid_schema';
import type {Engine} from '../../../../trace_processor/engine';
import type {Row, SqlValue} from '../../../../trace_processor/query_result';
import {Anchor} from '../../../../widgets/anchor';
import {Button, ButtonVariant} from '../../../../widgets/button';
import {DetailsShell} from '../../../../widgets/details_shell';
import {EmptyState} from '../../../../widgets/empty_state';
import {RadioGroup} from '../../../../widgets/radio_group';
import {Select} from '../../../../widgets/select';
import {Spinner} from '../../../../widgets/spinner';
import {TextInput} from '../../../../widgets/text_input';
import {
  BitmapImage,
  COL_INFO,
  countRenderer,
  type HeapLinks,
  renderPath,
  shortClassName,
  sizeRenderer,
} from '../components';
import {fmtHex, fmtSize} from '../format';
import {readStickyParam, replaceMatrixParam} from '../nav_state';
import * as queries from '../queries';
import type {
  BitmapListRow,
  HeapDump,
  InstanceDetail,
  PathEntry,
} from '../types';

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

function makeBitmapListSchema(links: HeapLinks): ColumnSchema {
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
          links.objectAttrs(id, `Bitmap ${row.dimensions}`),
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
      title: 'Storage',
      description: COL_INFO.bitmapStorage,
      columnType: 'text',
      cellRenderer: (value: SqlValue) => String(value ?? ''),
    },
    bitmap_id: {
      title: 'Bitmap ID',
      description: COL_INFO.bitmapId,
      columnType: 'text',
      cellRenderer: (value: SqlValue) => String(value ?? ''),
    },
    source_id: {
      title: 'Source ID',
      description: COL_INFO.bitmapSource,
      columnType: 'text',
      cellRenderer: (value: SqlValue) => String(value ?? ''),
    },
    source_process_name: {
      title: 'Source Process',
      description: COL_INFO.bitmapSource,
      columnType: 'text',
      cellRenderer: (value: SqlValue) => String(value ?? ''),
    },
    source_pid: {
      title: 'Source PID',
      description: COL_INFO.bitmapSource,
      columnType: 'quantitative',
      cellRenderer: (value: SqlValue) => String(value ?? ''),
    },
    source_storage: {
      title: 'Source Storage',
      description: COL_INFO.bitmapSource,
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
  readonly links: HeapLinks;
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
      const {row, links} = vnode.attrs;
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
            links.objectAttrs(
              row.row.id,
              `Bitmap ${row.width}\u00d7${row.height}`,
            ),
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
                ? renderPath(vnode.attrs.pathData, links)
                : m('span.pf-hde-muted', 'No path to GC root.'),
            )
          : null,
      );
    },
  };
}

interface BitmapGalleryViewAttrs {
  readonly engine: Engine;
  readonly activeDump: HeapDump;
  readonly links: HeapLinks;
  readonly hasFieldValues?: boolean;
  readonly filterKey?: string;
  readonly initialDim?: string;
  readonly initialQuery?: string;
}

type PixelFilterMode = 'all' | 'with' | 'without';

function bitmapDimensionsLabel(r: BitmapListRow): string {
  return `${r.width}x${r.height}`;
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
      const {engine, activeDump, links, filterKey, initialDim, initialQuery} =
        vnode.attrs;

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

      const activeFk = readStickyParam('fk', filterKey);
      const activeDim = readStickyParam('dim', initialDim);
      const activeQuery = readStickyParam('q', initialQuery);
      const rawPx = readStickyParam('px');
      const activePx: PixelFilterMode =
        rawPx === 'with' || rawPx === 'without' ? rawPx : 'all';

      const dimCounts = new Map<string, number>();
      for (const r of rows) {
        const d = bitmapDimensionsLabel(r);
        dimCounts.set(d, (dimCounts.get(d) ?? 0) + 1);
      }
      const dimensions = Array.from(dimCounts.entries()).sort(
        (a, b) => b[1] - a[1],
      );

      const queryLower =
        activeQuery !== undefined && activeQuery.trim() !== ''
          ? activeQuery.trim().toLowerCase()
          : undefined;
      const isFiltered =
        activeFk !== undefined ||
        activeDim !== undefined ||
        queryLower !== undefined ||
        activePx !== 'all';

      const filteredRows = isFiltered
        ? rows.filter((r) => {
            if (activeFk !== undefined && r.bufferHash !== activeFk) {
              return false;
            }
            if (
              activeDim !== undefined &&
              bitmapDimensionsLabel(r) !== activeDim
            ) {
              return false;
            }
            if (activePx === 'with' && !r.hasPixelData) return false;
            if (activePx === 'without' && r.hasPixelData) return false;
            if (queryLower !== undefined) {
              const hay = [
                r.row.className,
                fmtHex(r.row.id),
                bitmapDimensionsLabel(r),
                r.storageType,
                r.sourceProcessName ?? '',
                r.sourceStorageType ?? '',
              ]
                .join('\n')
                .toLowerCase();
              if (!hay.includes(queryLower)) return false;
            }
            return true;
          })
        : rows;

      const totalRetained = filteredRows.reduce(
        (sum, r) => sum + r.row.retainedTotal,
        0,
      );
      const withPixels = filteredRows.filter((r) => r.hasPixelData);
      const withoutPixels = filteredRows.filter((r) => !r.hasPixelData);

      const bitmapSchema = makeBitmapListSchema(links);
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

      const clearAll = () => {
        replaceMatrixParam('fk', undefined);
        replaceMatrixParam('dim', undefined);
        replaceMatrixParam('q', undefined);
        replaceMatrixParam('px', undefined);
      };

      const title = isFiltered
        ? `Bitmaps (${filteredRows.length.toLocaleString()} / ${rows.length.toLocaleString()})`
        : `Bitmaps (${rows.length.toLocaleString()})`;

      return m(
        DetailsShell,
        {
          title,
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
          m('.pf-hde-filter-bar.pf-hde-filter-bar--card', [
            m('.pf-hde-filter-bar__group.pf-hde-filter-bar__group--grow', [
              m('span.pf-hde-filter-bar__label', 'Search'),
              m(TextInput, {
                leftIcon: 'search',
                placeholder: 'Filter class, id, source…',
                value: activeQuery ?? '',
                onInput: (next) =>
                  replaceMatrixParam('q', next !== '' ? next : undefined),
              }),
            ]),
            m('.pf-hde-filter-bar__group', [
              m('span.pf-hde-filter-bar__label', 'Dimensions'),
              m(
                Select,
                {
                  value: activeDim ?? '',
                  onchange: (e: Event) => {
                    const v = (e.target as HTMLSelectElement).value;
                    replaceMatrixParam('dim', v !== '' ? v : undefined);
                  },
                },
                [
                  m(
                    'option',
                    {value: '', selected: activeDim === undefined},
                    `All (${rows.length})`,
                  ),
                  dimensions.map(([dim, cnt]) =>
                    m(
                      'option',
                      {value: dim, selected: activeDim === dim},
                      `${dim} (${cnt})`,
                    ),
                  ),
                ],
              ),
            ]),
            m(
              '.pf-hde-filter-bar__group',
              m(
                RadioGroup,
                {
                  selectedValue: activePx,
                  onValueChange: (v) =>
                    replaceMatrixParam('px', v !== 'all' ? v : undefined),
                },
                [
                  m(RadioGroup.Button, {value: 'all'}, 'All'),
                  m(RadioGroup.Button, {value: 'with'}, 'With pixels'),
                  m(RadioGroup.Button, {value: 'without'}, 'No pixels'),
                ],
              ),
            ),
            activeFk !== undefined &&
              m('.pf-hde-filter-bar__chip', [
                `pixels=${activeFk.slice(0, 12)}`,
                m(Button, {
                  icon: 'close',
                  compact: true,
                  variant: ButtonVariant.Minimal,
                  title: 'Clear duplicate pixel group filter',
                  onclick: () => replaceMatrixParam('fk', undefined),
                }),
              ]),
            isFiltered &&
              m(Button, {
                icon: 'close',
                label: 'Clear',
                variant: ButtonVariant.Minimal,
                compact: true,
                onclick: clearAll,
              }),
          ]),
          m('.pf-hde-card.pf-hde-mb-4', [
            m(DataGrid, {
              schema: SUMMARY_SCHEMA,
              data: [
                {
                  property: isFiltered ? 'Matching bitmaps' : 'Total bitmaps',
                  value: isFiltered
                    ? `${filteredRows.length.toLocaleString()} / ${rows.length.toLocaleString()}`
                    : String(rows.length),
                },
                ...(withPixels.length > 0
                  ? [
                      {
                        property: 'With pixel data',
                        value: String(withPixels.length),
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
              filters: [],
              disableFilterControls: true,
            }),
          ]),
          filteredRows.length === 0
            ? m(EmptyState, {
                icon: 'filter_list',
                title: 'No bitmaps match the active filter',
              })
            : null,
          withPixels.length > 0
            ? m(
                '.pf-hde-mb-4',
                withPixels.map((r) =>
                  m(BitmapCard, {
                    key: r.row.id,
                    row: r,
                    engine,
                    activeDump,
                    links,
                    pathMode,
                    pathData:
                      pathMode === 'none'
                        ? undefined
                        : (pathMaps[pathMode].get(r.row.id) ?? null),
                  }),
                ),
              )
            : null,
          withPixels.length > 0
            ? m('.pf-hde-mb-4', [
                m(
                  'h3',
                  {class: 'pf-hde-muted-heading'},
                  `${withPixels.length} bitmap${withPixels.length > 1 ? 's' : ''} with pixel data`,
                ),
                m(DataGrid, {
                  schema: bitmapSchema,
                  data: withPixels.map(bitmapRowToRow),
                  initialColumns: bitmapColumns,
                  filters: [],
                  disableFilterControls: true,
                  showExportButton: true,
                }),
              ])
            : null,
          withoutPixels.length > 0
            ? m('.pf-hde-mb-4', [
                m(
                  'h3',
                  {class: 'pf-hde-muted-heading pf-hde-mt-4'},
                  `${withoutPixels.length} bitmap${withoutPixels.length > 1 ? 's' : ''} without pixel data`,
                ),
                m(DataGrid, {
                  schema: bitmapSchema,
                  data: withoutPixels.map(bitmapRowToRow),
                  initialColumns: bitmapColumns,
                  filters: [],
                  disableFilterControls: true,
                  showExportButton: true,
                }),
              ])
            : null,
        ],
      );
    },
  };
}
