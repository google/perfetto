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
import {classNames} from '../../../../base/classnames';
import {Callout} from '../../../../widgets/callout';
import {Intent} from '../../../../widgets/common';
import {EmptyState} from '../../../../widgets/empty_state';
import {Stack} from '../../../../widgets/stack';
import {Panel} from '../../components/panel';
import {Table} from '../../components/table';
import {deltaColor, formatBytes, formatDelta} from './mem_format';
import {memoryOverviewHref} from './memory_overview_route';
import type {SnapshotSelection} from './snapshot_clusters';

// Insight callout used at the top of summary sections. A single item renders
// inline; multiple items render as a titled bullet list so each finding gets
// its own line.
export function insightCallout(
  items: ReadonlyArray<m.Children>,
  title = 'Insights',
): m.Child {
  if (items.length === 0) return null;
  if (items.length === 1) {
    return m(Callout, {intent: Intent.Primary, icon: 'lightbulb'}, items[0]);
  }
  return m(Callout, {intent: Intent.Primary, title, icon: 'lightbulb'}, [
    m(
      'ul.pf-memscope-insights__list',
      items.map((item) => m('li', item)),
    ),
  ]);
}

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

const DEFAULT_TOP_TABLE_LIMIT = 5;
const DEFAULT_TOP_TABLE_PAGE_SIZE = 10;

export interface TopTableAttrs {
  readonly title: string;
  readonly controls?: m.Children;
  readonly cols: ReadonlyArray<{
    readonly label: string;
    readonly num?: boolean;
  }>;
  readonly totalRows: number;
  readonly renderRows: (limit: number) => ReadonlyArray<m.Children[]>;
  readonly initialLimit?: number;
  readonly pageSize?: number;
  readonly emptyMessage?: string;
}

// Compact titled table used by the Java / bitmaps / native sections, with
// built-in "Show more" / "Show fewer" pagination.
export class TopTable implements m.ClassComponent<TopTableAttrs> {
  private limit?: number;

  view({attrs}: m.Vnode<TopTableAttrs>): m.Children {
    const {
      title,
      controls,
      cols,
      totalRows,
      renderRows,
      initialLimit = DEFAULT_TOP_TABLE_LIMIT,
      pageSize = DEFAULT_TOP_TABLE_PAGE_SIZE,
      emptyMessage,
    } = attrs;
    const limit = this.limit ?? initialLimit;
    const isEmpty = totalRows === 0 && emptyMessage !== undefined;
    const rows = isEmpty ? [] : renderRows(limit);
    const remaining = Math.max(0, totalRows - rows.length);
    const canCollapse = limit > initialLimit && totalRows > initialLimit;

    return m(
      '.pf-memscope-toptable',
      {className: classNames(isEmpty && 'pf-memscope-toptable--empty')},
      [
        m('.pf-memscope-toptable__header', [
          m('.pf-memscope-toptable__title', title),
          controls,
        ]),
        m(
          '.pf-memscope-toptable__frame',
          m(
            Table,
            {className: 'pf-memscope-table--flush'},
            m(
              'thead',
              m(
                'tr',
                cols.map((c) =>
                  m(c.num ? 'th.pf-memscope-table__num' : 'th', c.label),
                ),
              ),
            ),
            !isEmpty &&
              m(
                'tbody',
                rows.map((cells) =>
                  m(
                    'tr',
                    cells.map((cell, i) =>
                      m(
                        cols[i]!.num ? 'td.pf-memscope-table__num' : 'td',
                        cell,
                      ),
                    ),
                  ),
                ),
              ),
            !isEmpty &&
              (remaining > 0 || canCollapse) &&
              m(
                'tfoot',
                m(
                  'tr',
                  m(
                    'td',
                    {colspan: cols.length},
                    m('.pf-memscope-toptable__footer', [
                      remaining > 0 &&
                        m(
                          'a.pf-memscope-show-more',
                          {
                            href: '#',
                            onclick: (e: Event) => {
                              e.preventDefault();
                              this.limit = limit + pageSize;
                            },
                          },
                          `Show more (${remaining.toLocaleString()} remaining)…`,
                        ),
                      canCollapse &&
                        m(
                          'a.pf-memscope-show-more',
                          {
                            href: '#',
                            onclick: (e: Event) => {
                              e.preventDefault();
                              this.limit = initialLimit;
                            },
                          },
                          'Show fewer',
                        ),
                    ]),
                  ),
                ),
              ),
          ),
          isEmpty && m('.pf-memscope-toptable__empty', emptyMessage),
        ),
      ],
    );
  }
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
        {title: `Retained via ${r.name}: ${formatBytes(r.bytes)}`},
        [
          '↳ via ',
          m(
            'a.pf-memscope-classcell__vialink',
            {href: memoryOverviewHref.javaClassObjects(upid, snap, r.name)},
            shortClassName(r.name),
          ),
          showBytes ? ` - ${formatBytes(r.bytes)}` : '',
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
