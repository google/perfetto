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
import {Panel} from '../../components/panel';
import {Table} from '../../components/table';
import {deltaColor, formatBytes, formatDelta} from './mem_format';
import {memoryHref} from './memory_route';
import {EmptyState} from '../../../../widgets/empty_state';
import {Spinner} from '../../../../widgets/spinner';
import {Stack} from '../../../../widgets/stack';

// A section panel shown when the trace has no data for it: keeps the panel's
// title (so the page reads consistently) and states what's missing in the
// body, rather than rendering nothing.
export function emptyPanel(opts: {
  title: string;
  help?: m.Children;
  message: string;
  detail?: m.Children;
}): m.Child {
  return m(
    Panel,
    {className: 'pf-memscope-panel--empty'},
    m(Panel.Header, {title: opts.title, help: opts.help}),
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

// Centered loading spinner + caption used inside overview section panels.
export function loadingPlaceholder(label = 'Loading…'): m.Child {
  return m('.pf-memscope-loading', [
    m(Spinner, {easing: true}),
    m('span.pf-memscope-loading__label', label),
  ]);
}

// A section panel shown while its data is loading: the panel is laid out
// immediately with a loading placeholder in the body, so the page doesn't
// jump as sections resolve.
export function loadingPanel(opts: {
  title: string;
  help?: m.Children;
}): m.Child {
  return m(
    Panel,
    m(Panel.Header, {title: opts.title, help: opts.help}),
    m(Panel.Body, loadingPlaceholder()),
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

export interface TopTableRow {
  readonly cells: readonly m.Children[];
  readonly onclick?: () => void;
  readonly title?: string;
}

// Compact titled table used by the Java / bitmaps / native sections.
export function topTable(opts: {
  title: string;
  controls?: m.Children;
  cols: {label: string; num?: boolean}[];
  rows: ReadonlyArray<readonly m.Children[] | TopTableRow>;
}): m.Child {
  return m('.pf-memscope-toptable', [
    m('.pf-memscope-toptable__header', [
      m('.pf-memscope-toptable__title', opts.title),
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
            m(c.num ? 'th.pf-memscope-table__num' : 'th', c.label),
          ),
        ),
      ),
      m(
        'tbody',
        opts.rows.map((row) => {
          const isRowObj = !Array.isArray(row);
          const cells: readonly m.Children[] = isRowObj
            ? (row as TopTableRow).cells
            : (row as readonly m.Children[]);
          const onclick = isRowObj ? (row as TopTableRow).onclick : undefined;
          const title = isRowObj ? (row as TopTableRow).title : undefined;
          const rowAttrs: m.Attributes =
            onclick !== undefined
              ? {
                  className: 'pf-memscope-table__row--clickable',
                  tabindex: 0,
                  role: 'button',
                  title,
                  onclick,
                  onkeydown: (e: KeyboardEvent) => {
                    if (e.key === 'Enter' || e.key === ' ') {
                      e.preventDefault();
                      onclick();
                    }
                  },
                }
              : title !== undefined
                ? {title}
                : {};
          return m(
            'tr',
            rowAttrs,
            cells.map((cell, i) =>
              m(opts.cols[i]!.num ? 'td.pf-memscope-table__num' : 'td', cell),
            ),
          );
        }),
      ),
    ),
  ]);
}

// Link to the Java heap objects list, filtered to one class.
export function heapDumpClassHref(cls: string, upid: number): string {
  return memoryHref(upid, {kind: 'java-objects', cls});
}

// Link to the Java heap bitmaps view, optionally filtered.
export function heapDumpBitmapsHref(
  upid: number,
  filter?: {readonly filterKey?: string; readonly dimensions?: string},
): string {
  return memoryHref(upid, {
    kind: 'java-bitmaps',
    ...(filter?.filterKey !== undefined ? {filterKey: filter.filterKey} : {}),
    ...(filter?.dimensions !== undefined
      ? {dimensions: filter.dimensions}
      : {}),
  });
}

// A class-name cell. The class name links to that class's instances in Java →
// Objects. When `retainers` are given, each one adds a `↳ via <owner>` line
// naming an app-side class that dominates this (library) class's instances up
// the dominator chain, with the bytes attributed to that owner; the owner name
// links to its objects too. A class held through several owners shows several
// lines, so a single misleading "via" can't imply all the retained bytes flow
// through one owner. `onclick` runs before any of the links is followed.
export function classNameCell(
  full: string,
  upid: number,
  retainers?: ReadonlyArray<{name: string; bytes: number}>,
  onclick?: () => void,
): m.Child {
  const vias = (retainers ?? []).filter((r) => r.name !== full);
  // With one owner the byte count just echoes the row's retained size, so omit
  // it; with several, the split is the whole point, so show each owner's bytes.
  const showBytes = vias.length > 1;
  return m('.pf-memscope-classcell', [
    m(
      'a.pf-memscope-classname',
      {
        href: heapDumpClassHref(full, upid),
        title: full,
        onclick,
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
            {
              href: heapDumpClassHref(r.name, upid),
              onclick,
            },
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
