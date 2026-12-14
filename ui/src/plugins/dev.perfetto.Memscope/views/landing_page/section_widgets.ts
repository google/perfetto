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

// Presentational widgets shared by the Memscope per-section panels (Java,
// bitmaps, native): the compact top-N table, class-name cells, the delta cell
// and the single-ratio bar.

import m from 'mithril';
import {Icons} from '../../../../base/semantic_icons';
import {DataGrid} from '../../../../components/widgets/datagrid/datagrid';
import type {ColumnSchema} from '../../../../components/widgets/datagrid/datagrid_schema';
import type {Row} from '../../../../trace_processor/query_result';
import {Anchor} from '../../../../widgets/anchor';
import {EmptyState} from '../../../../widgets/empty_state';
import {HelpTooltip} from '../../../../widgets/help_tooltip';
import {Stack} from '../../../../widgets/stack';
import {Panel} from '../../components/panel';
import {Table} from '../../components/table';
import {fmtSize} from '../../heap_dump_explorer/format';
import {deltaColor, formatDelta} from './mem_format';
import {memoryOverviewHref} from './memory_overview_route';
import type {SnapshotSelection} from './snapshot_clusters';
import {formatBytesIec} from '../../../../base/bytes_format';

// A section panel shown when the trace has no data for it: keeps the panel's
// title (so the page reads consistently) and states what's missing in the
// body, rather than rendering nothing.
export function emptyPanel(opts: {
  title: string;
  message: string;
  detail?: m.Children;
}): m.Child {
  return m(
    Panel,
    {className: 'pf-memscope-panel--empty'},
    m(Panel.Header, {title: opts.title}),
    m(
      Panel.Body,
      m(
        Stack,
        {spacing: 'large'},
        m(
          '.pf-memscope-landing__empty',
          m(EmptyState, {title: opts.message}, opts.detail),
        ),
      ),
    ),
  );
}

// A section panel shown while its data is loading: the panel is laid out
// immediately with a loading placeholder in the body, so the page doesn't
// jump as sections resolve.
export function loadingPanel(opts: {title: string}): m.Child {
  return m(
    Panel,
    m(Panel.Header, {title: opts.title}),
    m(
      Panel.Body,
      m(
        Stack,
        {spacing: 'large'},
        m(
          '.pf-memscope-placeholder',
          m(EmptyState, {icon: 'hourglass', title: 'Loading...'}),
        ),
      ),
    ),
  );
}

// Trims a fully-qualified class name to its last segment(s) for legends, e.g.
// 'java.util.HashMap$Node' -> 'HashMap$Node'. Arrays and 'Other' pass through.
export function shortClassName(name: string): string {
  if (name === 'Other') return name;
  const arrayDepth = (name.match(/\[\]/g) ?? []).length;
  const base = name.replace(/\[\]/g, '');
  const last = base.slice(base.lastIndexOf('.') + 1);
  return last + '[]'.repeat(arrayDepth);
}

// Compact titled table used by the Java / bitmaps / native sections.
export function topTable(opts: {
  title: string;
  help?: m.Children;
  controls?: m.Children;
  cols: {label: string; num?: boolean; help?: m.Children}[];
  rows: m.Children[][];
}): m.Child {
  return m('.pf-memscope-toptable', [
    m('.pf-memscope-toptable__header', [
      m('.pf-memscope-toptable__title-row', [
        m('.pf-memscope-toptable__title', opts.title),
        opts.help !== undefined && m(HelpTooltip, opts.help),
      ]),
      opts.controls,
    ]),
    m(
      Table,
      {className: 'pf-memscope-table--flush'},
      m(
        'thead',
        m(
          'tr',
          opts.cols.map((c) =>
            m(
              c.num ? 'th.pf-memscope-table__num' : 'th',
              c.help !== undefined
                ? m('span.pf-memscope-toptable__col-label', [
                    c.label,
                    m(HelpTooltip, c.help),
                  ])
                : c.label,
            ),
          ),
        ),
      ),
      m(
        'tbody',
        opts.rows.map((cells) =>
          m(
            'tr',
            cells.map((cell, i) =>
              m(opts.cols[i]!.num ? 'td.pf-memscope-table__num' : 'td', cell),
            ),
          ),
        ),
      ),
    ),
  ]);
}

// A class-name cell. The class name links to that class's instances in the Heap
// Dump Explorer. When `retainers` are given, each one adds a `↳ via <owner>`
// line naming an app-side class that dominates this (library) class's instances
// up the dominator chain, with the bytes attributed to that owner; the owner
// name links to the explorer too. A class held through several owners shows
// several lines, so a single misleading "via" can't imply all the retained
// bytes flow through one owner.
export function classNameCell(
  upid: number,
  snap: SnapshotSelection,
  full: string,
  retainers?: ReadonlyArray<{name: string; bytes: number}>,
): m.Child {
  const vias = (retainers ?? []).filter((r) => r.name !== full);
  // With one owner the byte count just echoes the row's retained size, so omit
  // it; with several, the split is the whole point, so show each owner's bytes.
  const showBytes = vias.length > 1;
  return m('.pf-memscope-classcell', [
    m(
      'a.pf-memscope-classname',
      {
        href: memoryOverviewHref.javaClassObjects(upid, snap, full),
        title: full,
      },
      shortClassName(full),
    ),
    ...vias.map((r) =>
      m(
        'span.pf-memscope-classcell__via',
        {title: `Retained via ${r.name}: ${formatBytesIec(r.bytes)}`},
        [
          '↳ via ',
          m(
            'a.pf-memscope-classcell__vialink',
            {href: memoryOverviewHref.javaClassObjects(upid, snap, r.name)},
            shortClassName(r.name),
          ),
          showBytes ? ` - ${formatBytesIec(r.bytes)}` : '',
        ],
      ),
    ),
  ]);
}

// Two-line table cell: value on top, signed Δ vs baseline below (colored
// red up / green down, "new" when the row has no baseline). When not
// comparing, just the value.
export function deltaCell(
  text: m.Children,
  delta: number | undefined,
  comparing: boolean,
  fmt: (n: number) => string = formatDelta,
): m.Children {
  if (!comparing) return text;
  return [
    m('div', text),
    m(
      'div.pf-memscope-table__delta',
      {style: {color: delta === undefined ? undefined : deltaColor(delta)}},
      delta === undefined ? 'new' : fmt(delta),
    ),
  ];
}

// Summary card wrapping a duplicate-objects DataGrid (duplicate bitmaps,
// strings, etc.) with a header drill-down link and total wasted bytes count.
export function duplicatePanel(opts: {
  readonly title: string;
  readonly groupCount: number;
  readonly totalWasted: number;
  readonly targetHref: string;
  readonly linkLabel: string;
  readonly schema: ColumnSchema;
  readonly data: Row[];
  readonly columns: Array<{id: string; field: string}>;
}): m.Child {
  const {
    title,
    groupCount,
    totalWasted,
    targetHref,
    linkLabel,
    schema,
    data,
    columns,
  } = opts;
  return m(
    Panel,
    m(Panel.Header, {
      title,
      controls: m(
        Anchor,
        {
          href: targetHref,
          icon: Icons.UpdateSelection,
        },
        linkLabel,
      ),
    }),
    m(
      Panel.Body,
      m(Stack, {spacing: 'medium'}, [
        m('p.pf-hde-desc', [
          `${groupCount.toLocaleString()} group${groupCount === 1 ? '' : 's'} detected, wasting `,
          m('span.pf-hde-mono.pf-hde-semibold', fmtSize(totalWasted)),
          '.',
        ]),
        m(
          '.pf-hde-dup-grid-container',
          m(DataGrid, {
            schema,
            data,
            initialColumns: columns,
            fillHeight: true,
          }),
        ),
      ]),
    ),
  );
}
