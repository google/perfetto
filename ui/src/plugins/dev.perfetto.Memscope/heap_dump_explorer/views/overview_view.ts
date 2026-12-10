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
import {Duration} from '../../../../base/time';
import type {SqlValue, Row} from '../../../../trace_processor/query_result';
import {DataGrid} from '../../../../components/widgets/datagrid/datagrid';
import type {ColumnSchema} from '../../../../components/widgets/datagrid/datagrid_schema';
import type {OverviewData} from '../types';
import type {Engine} from '../../../../trace_processor/engine';
import {AsyncMemo} from '../../../../base/async_memo';
import {Spinner} from '../../../../widgets/spinner';
import * as queries from '../queries';
import {fmtSize} from '../format';
import {type HeapLinks, sizeRenderer} from '../components';
import type {HeapDump} from '../types';
import {
  Grid,
  GridCell,
  GridHeaderCell,
  type GridRow,
} from '../../../../widgets/grid';
import {removeFalsyValues} from '../../../../base/array_utils';
import {
  OOME_DETAILS_TITLE,
  renderOomeDetailsGrid,
} from '../../../dev.perfetto.HeapProfile/oome_callstack_common';
import {Anchor} from '../../../../widgets/anchor';
import {DetailsShell} from '../../../../widgets/details_shell';

const HEAP_SCHEMA: ColumnSchema = {
  heap: {
    title: 'Heap',
    columnType: 'text',
  },
  java_size: {
    title: 'Java Size',
    columnType: 'quantitative',
    cellRenderer: sizeRenderer,
  },
  native_size: {
    title: 'Native Size',
    columnType: 'quantitative',
    cellRenderer: sizeRenderer,
  },
  total_size: {
    title: 'Total Size',
    columnType: 'quantitative',
    cellRenderer: sizeRenderer,
  },
};

function makeDuplicateBitmapSchema(links: HeapLinks): ColumnSchema {
  return {
    dimensions: {
      title: 'Dimensions',
      columnType: 'text',
      cellRenderer: (value: SqlValue, row) => {
        const width = Number(row.width);
        const height = Number(row.height);
        if (!Number.isFinite(width) || !Number.isFinite(height)) {
          return String(value ?? '');
        }
        return m(
          Anchor,
          {
            href: links.href({
              view: 'bitmaps',
              params: {dimensions: {width, height}},
            }),
          },
          String(value ?? ''),
        );
      },
    },
    copies: {
      title: 'Copies',
      columnType: 'quantitative',
      cellRenderer: (value: SqlValue, row) =>
        m(
          Anchor,
          {
            href: links.href({
              view: 'bitmaps',
              params: {filterKey: String(row.groupKey ?? '')},
            }),
          },
          String(value),
        ),
    },
    total_bytes: {
      title: 'Total',
      columnType: 'quantitative',
      cellRenderer: sizeRenderer,
    },
    wasted_bytes: {
      title: 'Wasted',
      columnType: 'quantitative',
      cellRenderer: sizeRenderer,
    },
  };
}

function makeDuplicateArraySchema(links: HeapLinks): ColumnSchema {
  return {
    className: {
      title: 'Array Type',
      columnType: 'text',
      cellRenderer: (value: SqlValue) =>
        m(
          Anchor,
          {
            href: links.href({
              view: 'objects',
              params: {cls: String(value ?? ''), matchMode: 'exact'},
            }),
          },
          String(value ?? ''),
        ),
    },
    arrayHash: {
      title: 'Hash',
      columnType: 'text',
    },
    copies: {
      title: 'Copies',
      columnType: 'quantitative',
      cellRenderer: (value: SqlValue, row) =>
        m(
          Anchor,
          {
            href: links.href({
              view: 'arrays',
              params: {arrayHash: String(row.arrayHash ?? '')},
            }),
          },
          String(value),
        ),
    },
    total_bytes: {
      title: 'Total',
      columnType: 'quantitative',
      cellRenderer: sizeRenderer,
    },
    wasted_bytes: {
      title: 'Wasted',
      columnType: 'quantitative',
      cellRenderer: sizeRenderer,
    },
  };
}

function makeDuplicateStringSchema(links: HeapLinks): ColumnSchema {
  return {
    value: {
      title: 'Value',
      columnType: 'text',
      cellRenderer: (value: SqlValue) =>
        m(
          Anchor,
          {
            class: 'pf-hde-break-all pf-hde-str-color',
            href: links.href({
              view: 'strings',
              params: {q: String(value ?? '')},
            }),
          },
          '"' +
            (String(value ?? '').length > 200
              ? String(value).slice(0, 200) + '\u2026'
              : String(value ?? '')) +
            '"',
        ),
    },
    copies: {
      title: 'Copies',
      columnType: 'quantitative',
      cellRenderer: (value: SqlValue, row) =>
        m(
          Anchor,
          {
            href: links.href({
              view: 'strings',
              params: {q: String(row.value ?? '')},
            }),
          },
          String(value),
        ),
    },
    total_bytes: {
      title: 'Total',
      columnType: 'quantitative',
      cellRenderer: sizeRenderer,
    },
    wasted_bytes: {
      title: 'Wasted',
      columnType: 'quantitative',
      cellRenderer: sizeRenderer,
    },
  };
}

function renderDuplicateSection(
  title: string,
  groupCount: number,
  totalWasted: number,
  targetHref: string,
  linkLabel: string,
  schema: ColumnSchema,
  data: Row[],
  columns: Array<{id: string; field: string}>,
): m.Children {
  return m('.pf-hde-card.pf-hde-mt-4', [
    m('h3', {class: 'pf-hde-sub-heading'}, title),
    m('p', {class: 'pf-hde-desc'}, [
      groupCount +
        ' group' +
        (groupCount > 1 ? 's' : '') +
        ' detected, wasting ',
      m('span.pf-hde-mono.pf-hde-semibold', fmtSize(totalWasted)),
      '. ',
      m(Anchor, {href: targetHref}, linkLabel),
    ]),
    m('.pf-hde-dup-grid-container', [
      m(DataGrid, {
        schema,
        data,
        initialColumns: columns,
        fillHeight: true,
      }),
    ]),
  ]);
}

interface OverviewViewAttrs {
  readonly engine: Engine;
  readonly activeDump: HeapDump;
  readonly hasFieldValues: boolean;
  readonly links: HeapLinks;
  readonly callout?: m.Children;
}
export function OverviewView(): m.Component<OverviewViewAttrs> {
  // Loaded here rather than up front, so it's only computed if the overview is
  // actually opened.
  const overviewMemo = new AsyncMemo<OverviewData>();
  return {
    onremove() {
      overviewMemo.dispose();
    },
    view(vnode) {
      const {engine, activeDump, hasFieldValues, links, callout} = vnode.attrs;
      const {data: overview} = overviewMemo.use({
        key: {upid: activeDump.upid, ts: activeDump.ts},
        compute: () => queries.getOverview(engine, activeDump, hasFieldValues),
      });
      if (overview === undefined) {
        return m('.pf-hde-loading', m(Spinner, {easing: true}));
      }
      const heapIndices: number[] = [];
      for (let i = 0; i < overview.heaps.length; i++) {
        const h = overview.heaps[i]!;
        if (h.java + h.native_ > 0) {
          heapIndices.push(i);
        }
      }
      const heaps = heapIndices.map((i) => overview.heaps[i]);

      const heapRows: Row[] = heaps.map((h) => ({
        heap: h!.name,
        java_size: h!.java,
        native_size: h!.native_,
        total_size: h!.java + h!.native_,
      }));

      const processLabel =
        (activeDump.processName ?? '<unknown>') +
        (activeDump.pid !== null ? ` (pid ${activeDump.pid})` : '');
      const infoRow = (property: string, value: string): GridRow => [
        m(GridCell, property),
        m(GridCell, value),
      ];

      return m(
        DetailsShell,
        {
          title: 'Overview',
          fillHeight: true,
          className: 'pf-hde-tab--padded',
        },
        [
          callout !== undefined &&
            callout !== null &&
            callout !== false &&
            m('.pf-hde-mb-4', callout),

          m('.pf-hde-card.pf-hde-mb-4', [
            m('h3', {class: 'pf-hde-sub-heading'}, 'General Information'),
            m(Grid, {
              columns: [
                {key: 'property', header: m(GridHeaderCell, 'Property')},
                {key: 'value', header: m(GridHeaderCell, 'Value')},
              ],
              rowData: removeFalsyValues([
                infoRow('Process', processLabel),
                overview.processUptime !== null &&
                  infoRow('Uptime', Duration.format(overview.processUptime)),
                overview.oomBucket !== null &&
                  infoRow(
                    'OOM score',
                    `${overview.oomBucket} (${overview.oomScore})`,
                  ),
                infoRow('Classes', overview.classCount.toLocaleString()),
                infoRow(
                  'Reachable instances',
                  overview.reachableInstanceCount.toLocaleString(),
                ),
                infoRow(
                  'Unreachable instances',
                  overview.unreachableInstanceCount.toLocaleString(),
                ),
                overview.anonRssAndSwapSize !== null &&
                  infoRow(
                    'Anon RSS + Swap',
                    fmtSize(Number(overview.anonRssAndSwapSize)),
                  ),
                overview.dmabufRssSize !== null &&
                  infoRow(
                    'DMA Buffer RSS',
                    fmtSize(Number(overview.dmabufRssSize)),
                  ),
              ]),
            }),
          ]),
          m('.pf-hde-card', [
            m('h3', {class: 'pf-hde-sub-heading'}, 'Bytes Retained by Heap'),
            m(DataGrid, {
              schema: HEAP_SCHEMA,
              data: heapRows,
              initialColumns: [
                {id: 'heap', field: 'heap'},
                {id: 'java_size', field: 'java_size', aggregate: 'SUM'},
                {id: 'native_size', field: 'native_size', aggregate: 'SUM'},
                {id: 'total_size', field: 'total_size', aggregate: 'SUM'},
              ],
            }),
          ]),
          overview.oome !== undefined
            ? m('.pf-hde-card.pf-hde-mt-4', [
                m('h3', {class: 'pf-hde-sub-heading'}, OOME_DETAILS_TITLE),
                renderOomeDetailsGrid(overview.oome),
              ])
            : null,
          overview.duplicateBitmaps && overview.duplicateBitmaps.length > 0
            ? renderDuplicateSection(
                'Duplicate Bitmaps',
                overview.duplicateBitmaps.length,
                overview.duplicateBitmaps.reduce(
                  (a, g) => a + g.wastedBytes,
                  0,
                ),
                links.href({view: 'bitmaps', params: {}}),
                'View Bitmaps',
                makeDuplicateBitmapSchema(links),
                overview.duplicateBitmaps.map((g) => ({
                  dimensions: `${g.width} \u00d7 ${g.height}`,
                  width: g.width,
                  height: g.height,
                  groupKey: g.groupKey,
                  copies: g.count,
                  total_bytes: g.totalBytes,
                  wasted_bytes: g.wastedBytes,
                })),
                [
                  {id: 'dimensions', field: 'dimensions'},
                  {id: 'groupKey', field: 'groupKey'},
                  {id: 'copies', field: 'copies'},
                  {id: 'total_bytes', field: 'total_bytes'},
                  {id: 'wasted_bytes', field: 'wasted_bytes'},
                ],
              )
            : hasFieldValues
              ? m(
                  '.pf-hde-card.pf-hde-mt-4.pf-hde-mb-4',
                  m(
                    'p',
                    {class: 'pf-hde-muted'},
                    'No duplicate bitmaps found.',
                  ),
                )
              : null,
          overview.duplicateStrings && overview.duplicateStrings.length > 0
            ? renderDuplicateSection(
                'Duplicate Strings',
                overview.duplicateStrings.length,
                overview.duplicateStrings.reduce(
                  (a, g) => a + g.wastedBytes,
                  0,
                ),
                links.href({view: 'strings', params: {}}),
                'View Strings',
                makeDuplicateStringSchema(links),
                overview.duplicateStrings.map((g) => ({
                  value: g.value,
                  copies: g.count,
                  total_bytes: g.totalBytes,
                  wasted_bytes: g.wastedBytes,
                })),
                [
                  {id: 'value', field: 'value'},
                  {id: 'copies', field: 'copies'},
                  {id: 'total_bytes', field: 'total_bytes'},
                  {id: 'wasted_bytes', field: 'wasted_bytes'},
                ],
              )
            : hasFieldValues
              ? m(
                  '.pf-hde-card.pf-hde-mb-4',
                  m(
                    'p',
                    {class: 'pf-hde-muted'},
                    'No duplicate strings found.',
                  ),
                )
              : null,
          overview.duplicateArrays && overview.duplicateArrays.length > 0
            ? renderDuplicateSection(
                'Duplicate Primitive Arrays',
                overview.duplicateArrays.length,
                overview.duplicateArrays.reduce((a, g) => a + g.wastedBytes, 0),
                links.href({view: 'arrays', params: {}}),
                'View Arrays',
                makeDuplicateArraySchema(links),
                overview.duplicateArrays.map((g) => ({
                  className: g.className,
                  arrayHash: g.arrayHash,
                  copies: g.count,
                  total_bytes: g.totalBytes,
                  wasted_bytes: g.wastedBytes,
                })),
                [
                  {id: 'className', field: 'className'},
                  {id: 'arrayHash', field: 'arrayHash'},
                  {id: 'copies', field: 'copies'},
                  {id: 'total_bytes', field: 'total_bytes'},
                  {id: 'wasted_bytes', field: 'wasted_bytes'},
                ],
              )
            : null,
        ],
      );
    },
  };
}
