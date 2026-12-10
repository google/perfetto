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
import type {Engine} from '../../../../trace_processor/engine';
import type {SqlValue} from '../../../../trace_processor/query_result';
import type {Row} from '../../../../trace_processor/query_result';
import {Spinner} from '../../../../widgets/spinner';
import {EmptyState} from '../../../../widgets/empty_state';
import {Select} from '../../../../widgets/select';
import {DataGrid} from '../../../../components/widgets/datagrid/datagrid';
import type {ColumnSchema} from '../../../../components/widgets/datagrid/datagrid_schema';
import type {Filter} from '../../../../components/widgets/datagrid/model';
import type {BitmapListRow, InstanceDetail} from '../types';
import {fmtSize, fmtHex} from '../format';
import {
  type HeapLinks,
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
import {
  type BitmapDimensions,
  formatBitmapDimensions,
  parseBitmapDimensions,
} from '../nav_state';
import {Anchor} from '../../../../widgets/anchor';
import {DetailsShell} from '../../../../widgets/details_shell';

const SUMMARY_SCHEMA: ColumnSchema = {
  property: {title: 'Property', columnType: 'text'},
  value: {title: 'Value', columnType: 'text'},
};

function describeDimensionsFilter(dims: BitmapDimensions): string {
  if (dims.width !== undefined && dims.height !== undefined) {
    return `dimensions ${dims.width}\u00d7${dims.height}`;
  }
  if (dims.width !== undefined) {
    return `width ${dims.width}`;
  }
  return `height ${dims.height}`;
}

function formatDimensionsLabel(dims: BitmapDimensions): string {
  return `${dims.width ?? '*'}\u00d7${dims.height ?? '*'}`;
}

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
  readonly clearNavParam: (key: string) => void;
  readonly hasFieldValues?: boolean;
  readonly filterKey?: string;
  readonly dimensions?: BitmapDimensions;
  readonly onDimensionsChange: (dimensions?: BitmapDimensions) => void;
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
  let filters: Filter[] = [];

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

  function applyNavFilter(
    fk: string | undefined,
    clearNavParam: (key: string) => void,
  ) {
    if (!fk) return;
    filters = [{field: 'buffer_hash', op: '=' as const, value: fk}];
    clearNavParam('fk');
  }

  return {
    oninit(vnode) {
      applyNavFilter(vnode.attrs.filterKey, vnode.attrs.clearNavParam);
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
    onbeforeupdate(vnode) {
      applyNavFilter(vnode.attrs.filterKey, vnode.attrs.clearNavParam);
    },
    onremove() {
      alive = false;
    },
    view(vnode) {
      const {engine, activeDump, links, dimensions, onDimensionsChange} =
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

      const dimCounts = new Map<
        string,
        {width: number; height: number; count: number; bytes: number}
      >();
      for (const r of rows) {
        const value = formatBitmapDimensions({
          width: r.width,
          height: r.height,
        });
        const existing = dimCounts.get(value);
        if (existing !== undefined) {
          existing.count += 1;
          existing.bytes += r.row.retainedTotal;
        } else {
          dimCounts.set(value, {
            width: r.width,
            height: r.height,
            count: 1,
            bytes: r.row.retainedTotal,
          });
        }
      }
      const dimOptions = Array.from(dimCounts.entries())
        .map(([value, d]) => ({
          value,
          label: `${d.width}\u00d7${d.height} (${d.count})`,
          count: d.count,
          bytes: d.bytes,
          pixels: d.width * d.height,
        }))
        .sort(
          (a, b) =>
            b.bytes - a.bytes ||
            b.count - a.count ||
            b.pixels - a.pixels ||
            a.value.localeCompare(b.value),
        );

      const hasDimFilter =
        dimensions !== undefined &&
        (dimensions.width !== undefined || dimensions.height !== undefined);

      const visibleRows = hasDimFilter
        ? rows.filter(
            (r) =>
              (dimensions.width === undefined ||
                r.width === dimensions.width) &&
              (dimensions.height === undefined ||
                r.height === dimensions.height),
          )
        : rows;

      const selectedDimValue = hasDimFilter
        ? formatBitmapDimensions(dimensions)
        : '';
      if (hasDimFilter && !dimCounts.has(selectedDimValue)) {
        dimOptions.unshift({
          value: selectedDimValue,
          label: `${formatDimensionsLabel(dimensions)} (${visibleRows.length})`,
          count: visibleRows.length,
          bytes: 0,
          pixels: 0,
        });
      }

      const totalRetained = visibleRows.reduce(
        (sum, r) => sum + r.row.retainedTotal,
        0,
      );
      const withPixels = visibleRows.filter((r) => r.hasPixelData);
      const withoutPixels = visibleRows.filter((r) => !r.hasPixelData);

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
      const onFiltersChanged = (f: readonly Filter[]) => {
        filters = [...f];
      };

      const title = hasDimFilter
        ? `Bitmaps (${visibleRows.length.toLocaleString()} / ${rows.length.toLocaleString()})`
        : `Bitmaps (${rows.length.toLocaleString()})`;

      return m(
        DetailsShell,
        {
          title,
          fillHeight: true,
          className: 'pf-hde-tab--padded',
          buttons: [
            m(
              'label',
              {class: 'pf-hde-heading-control'},
              m('span.pf-hde-heading-control__label', 'Dimensions'),
              m(
                Select,
                {
                  value: selectedDimValue,
                  onchange: (e: Event) => {
                    const value = (e.target as HTMLSelectElement).value;
                    onDimensionsChange(parseBitmapDimensions(value));
                  },
                },
                [
                  m(
                    'option',
                    {value: '', selected: selectedDimValue === ''},
                    `All (${rows.length.toLocaleString()})`,
                  ),
                  ...dimOptions.map((opt) =>
                    m(
                      'option',
                      {
                        value: opt.value,
                        selected: selectedDimValue === opt.value,
                      },
                      opt.label,
                    ),
                  ),
                ],
              ),
            ),
            m(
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
          ],
        },
        visibleRows.length === 0 && hasDimFilter
          ? m(EmptyState, {
              icon: 'image',
              title: `No bitmaps with ${describeDimensionsFilter(dimensions)}`,
              fillHeight: true,
            })
          : [
              m('.pf-hde-card.pf-hde-mb-4', [
                m(DataGrid, {
                  schema: SUMMARY_SCHEMA,
                  data: [
                    {
                      property: 'Total bitmaps',
                      value: hasDimFilter
                        ? `${visibleRows.length} / ${rows.length}`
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
                    {property: 'Total retained', value: fmtSize(totalRetained)},
                  ],
                  initialColumns: [
                    {id: 'property', field: 'property'},
                    {id: 'value', field: 'value'},
                  ],
                }),
              ]),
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
                      filters,
                      onFiltersChanged,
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
                      filters,
                      onFiltersChanged,
                      showExportButton: true,
                    }),
                  ])
                : null,
            ],
      );
    },
  };
}
