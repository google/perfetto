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
import {DataGrid} from '../../../../../../components/widgets/datagrid/datagrid';
import type {ColumnSchema} from '../../../../../../components/widgets/datagrid/datagrid_schema';
import type {Engine} from '../../../../../../trace_processor/engine';
import type {
  Row,
  SqlValue,
} from '../../../../../../trace_processor/query_result';
import {Anchor} from '../../../../../../widgets/anchor';
import {DetailsShell} from '../../../../../../widgets/details_shell';
import {Spinner} from '../../../../../../widgets/spinner';
import type {MemoryView} from '../../memory_route';
import {type HrefFn, sizeRenderer} from '../components';
import {fmtSize} from '../format';
import * as queries from '../queries';
import type {DuplicatesData, HeapDump} from '../types';

function makeDuplicateArraySchema(hrefFor: HrefFn): ColumnSchema {
  return {
    className: {
      title: 'Array Type',
      columnType: 'text',
      cellRenderer: (value: SqlValue) =>
        m(
          Anchor,
          {
            href: hrefFor({kind: 'java-objects', cls: String(value ?? '')}),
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
            href: hrefFor({
              kind: 'java-arrays',
              arrayHash: String(row.arrayHash ?? ''),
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

function makeDuplicateStringSchema(hrefFor: HrefFn): ColumnSchema {
  return {
    value: {
      title: 'Value',
      columnType: 'text',
      cellRenderer: (value: SqlValue) =>
        m(
          Anchor,
          {
            class: 'pf-hde-break-all pf-hde-str-color',
            href: hrefFor({
              kind: 'java-strings',
              q: String(value ?? ''),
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
            href: hrefFor({kind: 'java-strings', q: String(row.value ?? '')}),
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
  targetView: MemoryView,
  linkLabel: string,
  hrefFor: HrefFn,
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
      m(
        Anchor,
        {
          href: hrefFor(targetView),
        },
        linkLabel,
      ),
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
  readonly hrefFor: HrefFn;
}

export function OverviewView(): m.Component<OverviewViewAttrs> {
  const duplicatesMemo = new AsyncMemo<DuplicatesData>();
  return {
    onremove() {
      duplicatesMemo.dispose();
    },
    view(vnode) {
      const {engine, activeDump, hasFieldValues, hrefFor} = vnode.attrs;
      const {data: duplicates} = duplicatesMemo.use({
        key: {upid: activeDump.upid, ts: activeDump.ts},
        compute: () =>
          queries.getDuplicates(engine, activeDump, hasFieldValues),
      });
      if (duplicates === undefined) {
        return m('.pf-hde-loading', m(Spinner, {easing: true}));
      }

      return m(
        DetailsShell,
        {
          title: 'Duplicate Strings & Arrays',
          fillHeight: true,
          className: 'pf-hde-tab--padded',
        },
        [
          duplicates.duplicateStrings && duplicates.duplicateStrings.length > 0
            ? renderDuplicateSection(
                'Duplicate Strings',
                duplicates.duplicateStrings.length,
                duplicates.duplicateStrings.reduce(
                  (a, g) => a + g.wastedBytes,
                  0,
                ),
                {kind: 'java-strings'},
                'View Strings',
                hrefFor,
                makeDuplicateStringSchema(hrefFor),
                duplicates.duplicateStrings.map((g) => ({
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
          duplicates.duplicateArrays && duplicates.duplicateArrays.length > 0
            ? renderDuplicateSection(
                'Duplicate Primitive Arrays',
                duplicates.duplicateArrays.length,
                duplicates.duplicateArrays.reduce(
                  (a, g) => a + g.wastedBytes,
                  0,
                ),
                {kind: 'java-arrays'},
                'View Arrays',
                hrefFor,
                makeDuplicateArraySchema(hrefFor),
                duplicates.duplicateArrays.map((g) => ({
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
