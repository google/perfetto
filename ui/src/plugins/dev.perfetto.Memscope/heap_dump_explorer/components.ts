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
import {AsyncMemo} from '../../../base/async_memo';
import {ClassNameWithWarning} from '../../../components/merged_class_warning';
import type {CellRenderResult} from '../../../components/widgets/datagrid/datagrid_schema';
import type {Filter} from '../../../components/widgets/datagrid/model';
import {filterToSql} from '../../../components/widgets/datagrid/sql_utils';
import {sqliteString} from '../../../base/string_utils';
import {SqlCombobox} from '../../../components/widgets/sql_combobox';
import type {Engine} from '../../../trace_processor/engine';
import {NUM, type SqlValue} from '../../../trace_processor/query_result';
import {Anchor} from '../../../widgets/anchor';
import {Button, ButtonVariant} from '../../../widgets/button';
import {Icon} from '../../../widgets/icon';
import {RadioGroup} from '../../../widgets/radio_group';
import {Tooltip} from '../../../widgets/tooltip';
import {fmtSize} from './format';
import {type NavState, readStickyParam, replaceMatrixParam} from './nav_state';
import type {InstanceRow, PathEntry, PrimOrRef} from './types';

export interface HeapLinks {
  // Returns the `#!...` href for any HDE view.
  readonly href: (state: NavState) => string;
  // Returns `{href, onclick}` attrs for linking to an object tab: the browser
  // follows `href` natively while `onclick` records the tab's display label in
  // session storage (skipped on modified clicks so opening in a new tab does
  // not mutate the current tab's sidebar).
  readonly objectAttrs: (
    id: number,
    label?: string,
  ) => {readonly href: string; readonly onclick: (e: PointerEvent) => void};
}

export type ObjLinkRef = {
  id: number;
  display: string;
  str?: string | null;
};

interface InstanceLinkAttrs {
  readonly row: InstanceRow | ObjLinkRef | null;
  readonly links: HeapLinks;
}
export function InstanceLink(): m.Component<InstanceLinkAttrs> {
  return {
    view(vnode) {
      const {row, links} = vnode.attrs;
      if (!row || row.id === 0) {
        return m('span.pf-hde-badge-referent', 'ROOT');
      }
      const full = 'className' in row ? (row as InstanceRow) : null;
      return m(
        'span',
        full &&
          full.reachabilityName !== 'unreachable' &&
          full.reachabilityName !== 'strong'
          ? m('span.pf-hde-badge-reachability', full.reachabilityName)
          : null,
        full?.isRoot ? m('span.pf-hde-badge-root', 'root') : null,
        m(Anchor, links.objectAttrs(row.id, row.display), row.display),
        row.str != null
          ? m(
              'span.pf-hde-badge-string',
              {title: row.str.length > 80 ? row.str : undefined},
              '"' +
                (row.str.length > 80
                  ? row.str.slice(0, 80) + '\u2026'
                  : row.str) +
                '"',
            )
          : null,
        full?.referent
          ? m(
              'span.pf-hde-badge-referent',
              ' for ',
              m(InstanceLink, {
                row: full.referent,
                links,
              }),
            )
          : null,
      );
    },
  };
}

interface SectionAttrs {
  readonly title: string;
  readonly defaultOpen?: boolean;
  // Optional inline actions rendered to the right of the title. Action
  // clicks are isolated from the section toggle.
  readonly actions?: m.Children;
}
export function Section(): m.Component<SectionAttrs> {
  let open = true;
  return {
    oninit(vnode) {
      open = vnode.attrs.defaultOpen !== false;
    },
    view(vnode) {
      return m(
        '.pf-hde-section',
        m(
          '.pf-hde-section__header',
          m(
            'button',
            {
              'class': 'pf-hde-section__toggle',
              'onclick': () => {
                open = !open;
              },
              'aria-expanded': open,
            },
            m('span.pf-hde-section__title', vnode.attrs.title),
            m(
              'svg',
              {
                class: `pf-hde-section__chevron${open ? ' pf-hde-section__chevron--open' : ''}`,
                viewBox: '0 0 20 20',
                fill: 'currentColor',
              },
              m('path', {
                'fill-rule': 'evenodd',
                'd': 'M7.21 14.77a.75.75 0 01.02-1.06L11.168 10 7.23 6.29a.75.75 0 111.04-1.08l4.5 4.25a.75.75 0 010 1.08l-4.5 4.25a.75.75 0 01-1.06-.02z',
                'clip-rule': 'evenodd',
              }),
            ),
          ),
          vnode.attrs.actions !== undefined
            ? m(
                '.pf-hde-section__actions',
                {onclick: (e: Event) => e.stopPropagation()},
                vnode.attrs.actions,
              )
            : null,
        ),
        open ? m('.pf-hde-section__body', vnode.children) : null,
      );
    },
  };
}

/** Renders a size value as a right-aligned formatted byte string. */
export function sizeRenderer(value: SqlValue): CellRenderResult {
  return {
    content: fmtSize(Number(value ?? 0)),
    align: 'right',
  };
}

/**
 * Returns a cell renderer for plain-text class name columns that adds the
 * merged class warning icon to classes in `potentiallyMergedClasses`.
 */
export function classNameCellRenderer(
  potentiallyMergedClasses: ReadonlySet<string>,
): (value: SqlValue) => m.Children {
  return (value) => {
    const cls = String(value ?? '');
    return m(ClassNameWithWarning, {
      name: cls,
      potentiallyMerged: potentiallyMergedClasses.has(cls),
    });
  };
}

/** Renders a numeric count value as a right-aligned locale string. */
export function countRenderer(value: SqlValue): CellRenderResult {
  return {
    content: Number(value ?? 0).toLocaleString(),
    align: 'right',
  };
}

/**
 * Returns the short (unqualified) class name, preserving generics and array
 *  brackets. Each fully-qualified segment between `<>`, `,` delimiters is
 *  shortened independently so `java.util.Map<java.lang.String, int[]>` becomes
 *  `Map<String, int[]>`.
 */
export function shortClassName(full: string): string {
  const bracket = full.indexOf('[');
  const base = bracket >= 0 ? full.slice(0, bracket) : full;
  const suffix = bracket >= 0 ? full.slice(bracket) : '';
  // Shorten each qualified-name token; delimiters (<>,) are preserved.
  const short = base.replace(/[\w$.]+/g, (tok) => {
    const dot = tok.lastIndexOf('.');
    return dot >= 0 ? tok.slice(dot + 1) : tok;
  });
  return short + suffix;
}

// Hover-help text for size/count columns, shared across HDE views.
export const COL_INFO = {
  shallow:
    'Java memory used by this object alone, excluding referenced objects.',
  shallowNative:
    'Native memory attributed to this object alone (e.g. a Bitmap pixel ' +
    'buffer). Zero for most plain Java objects.',
  retained:
    'Java size of every object exclusively held by this one (dominator ' +
    'subtree, self inclusive). If something is reachable from multiple ' +
    'paths, it is not retained here — it is retained higher up at the ' +
    'common ancestor.',
  retainedNative:
    'Native size of every object exclusively held by this one (dominator ' +
    'subtree, self inclusive). Often zero in multi-rooted graphs where ' +
    'native-bearing objects (e.g. Bitmaps) are reachable via multiple ' +
    'paths — try Reachable Native if you expected a non-zero value.',
  retainedCount:
    'Number of objects exclusively held by this one (dominator subtree, ' +
    'self inclusive).',
  reachable:
    'Java size of every object reachable from this one along the heap ' +
    "graph's BFS shortest-path tree. Includes objects also reachable via " +
    'other paths. Matches the flamegraph "Object Size" cumulative.',
  reachableNative:
    'Native size of every object reachable from this one (BFS tree). ' +
    'Includes objects also reachable via other paths.',
  reachableCount: 'Count of objects reachable from this one (BFS tree).',
  bitmapStorage:
    'Pixel-storage backing decoded from Bitmap.mId. ' +
    "'heap' = malloc'd in this process — each duplicate is real RAM cost. " +
    "'ashmem' = shared kernel memory — duplicates with the same source_id " +
    'are kernel-shared (PSS-attributed), no real RAM cost. ' +
    "'hardware' = AHardwareBuffer — duplicates may share GPU memory if " +
    'they wrap the same buffer handle.',
  bitmapId:
    'Encoded Bitmap.mId — process-monotonic instance counter (' +
    'pid·10⁷ + storage_type·10⁶ + counter). Stable identifier within one ' +
    "process; it's never a dedup key (every Bitmap allocation gets a " +
    'fresh value).',
  bitmapSource:
    'Parcel sender derived from Bitmap.mSourceId. Blank when this Bitmap ' +
    "was allocated locally. When present, it's the sender's process name " +
    'and pid at writeToParcel time. Multiple Bitmaps with the same ' +
    'source_id and same content_hash are kernel-shared, NOT duplicated.',
} as const;

// Label + info icon for DataGrid column titles.
export function colHeader(label: string, info: m.Children): m.Children {
  return m(
    'span.pf-hde-col-header',
    label,
    m(
      Tooltip,
      {trigger: m(Icon, {className: 'pf-hde-col-header__info', icon: 'info'})},
      info,
    ),
  );
}

/** SQL preamble that includes dominator tree and shortest-path tree modules. */
export const SQL_PREAMBLE =
  'INCLUDE PERFETTO MODULE android.memory.heap_graph.dominator_tree;\n' +
  'INCLUDE PERFETTO MODULE android.memory.heap_graph.shortest_path_tree';

export interface RowCountArgs {
  readonly engine: Engine;
  // The (unfiltered) query backing the grid.
  readonly query: string;
  readonly preamble?: string;
  // The grid's current filters.
  readonly filters: readonly Filter[];
  // Optional extra SQL WHERE expression (without leading `WHERE`) combined with
  // `filters` when computing the filtered row count.
  readonly whereSql?: string;
}

export interface RowCount {
  // Undefined until loaded (or if the count failed).
  readonly total?: number;
  // Undefined when there are no filters, or until loaded.
  readonly filtered?: number;
}

/**
 * Total and filtered row counts for a SQL-backed DataGrid view.
 * Call `use()` every render with the current query and filters, and pass the
 * result to `rowCountHeading()`. Call `dispose()` in onremove.
 */
export class RowCounter {
  private readonly totalMemo = new AsyncMemo<number | undefined>();
  private readonly filteredMemo = new AsyncMemo<number | undefined>();

  use({engine, query, preamble, filters, whereSql}: RowCountArgs): RowCount {
    const prefix = preamble ? `${preamble};\n` : '';
    const total = this.totalMemo.use({
      key: {prefix, query},
      compute: () =>
        countRows(engine, `${prefix}SELECT COUNT(*) AS cnt FROM (${query})`),
    }).data;

    const parts = filters.map((f) => filterToSql(f, f.field));
    if (whereSql !== undefined && whereSql !== '') {
      parts.push(`(${whereSql})`);
    }
    if (parts.length === 0) return {total};

    const where = parts.join(' AND ');
    const filtered = this.filteredMemo.use({
      key: {prefix, query, where},
      // Keep showing the previous filtered count while the filters change.
      retainOn: ['where'],
      compute: () =>
        countRows(
          engine,
          `${prefix}SELECT COUNT(*) AS cnt FROM (${query}) WHERE ${where}`,
        ),
    }).data;
    return {total, filtered};
  }

  dispose(): void {
    this.totalMemo.dispose();
    this.filteredMemo.dispose();
  }
}

async function countRows(
  engine: Engine,
  sql: string,
): Promise<number | undefined> {
  try {
    const r = await engine.query(sql);
    return r.firstRow({cnt: NUM}).cnt;
  } catch (e) {
    console.error(e);
    return undefined;
  }
}

/** Format a heading like "Objects (1,234)" or "Objects (42 / 1,234)". */
export function rowCountHeading(label: string, count: RowCount): string {
  const {total, filtered} = count;
  if (total === undefined) return label;
  if (filtered !== undefined && filtered !== total) {
    return `${label} (${filtered.toLocaleString()} / ${total.toLocaleString()})`;
  }
  return `${label} (${total.toLocaleString()})`;
}

interface PrimOrRefCellAttrs {
  readonly v: PrimOrRef;
  readonly links: HeapLinks;
}
export function PrimOrRefCell(): m.Component<PrimOrRefCellAttrs> {
  return {
    view(vnode) {
      const {v, links} = vnode.attrs;
      if (v.kind === 'ref') {
        return m(InstanceLink, {
          row: {id: v.id, display: v.display, str: v.str},
          links,
        });
      }
      return v.v;
    },
  };
}

interface BitmapImageAttrs {
  readonly width: number;
  readonly height: number;
  readonly format: string;
  readonly data: Uint8Array;
}

export function BitmapImage(): m.Component<BitmapImageAttrs> {
  let blobUrl: string | null = null;

  return {
    oncreate(vnode) {
      const {width, height, format, data} = vnode.attrs;
      if (format === 'rgba') {
        const canvas = vnode.dom as HTMLCanvasElement;
        canvas.width = width;
        canvas.height = height;
        const ctx = canvas.getContext('2d');
        if (!ctx) return;
        const clamped = new Uint8ClampedArray(data.length);
        clamped.set(data);
        ctx.putImageData(new ImageData(clamped, width, height), 0, 0);
        return;
      }
      const mimeMap: Record<string, string> = {
        png: 'image/png',
        jpeg: 'image/jpeg',
        webp: 'image/webp',
      };
      const copy = new Uint8Array(data.length);
      copy.set(data);
      const blob = new Blob([copy], {
        type: mimeMap[format] ?? 'image/png',
      });
      blobUrl = URL.createObjectURL(blob);
      m.redraw();
    },
    onremove() {
      if (blobUrl) {
        URL.revokeObjectURL(blobUrl);
        blobUrl = null;
      }
    },
    view(vnode) {
      const {format} = vnode.attrs;
      if (format === 'rgba') {
        return m('canvas', {class: 'pf-hde-bitmap-image'});
      }
      // Always render the img element so oncreate fires and creates the blob URL.
      // Before the blob URL is ready, src is empty (blank image).
      return m('img', {src: blobUrl ?? '', class: 'pf-hde-bitmap-image'});
    },
  };
}

/** Renders a single dominator-tree path as an indented arrow chain. */
export function renderPath(
  path: readonly PathEntry[],
  links: HeapLinks,
): m.Children {
  return m(
    '.pf-hde-view-stack--tight',
    path.map((pe, i) =>
      m(
        'div',
        {
          key: i,
          class: `pf-hde-path-entry${pe.isDominator ? ' pf-hde-semibold' : ''}`,
          style: {'--pf-hde-depth': String(i)},
        },
        [
          m('span.pf-hde-path-arrow', i === 0 ? '' : '\u2192'),
          m(InstanceLink, {row: pe.row, links}),
          pe.field ? m('span.pf-hde-path-field', pe.field) : null,
        ],
      ),
    ),
  );
}

export type TextMatchMode = 'contains' | 'exact';

function escapeSqlLikePattern(term: string): string {
  return term.replace(/[\\%_]/g, '\\$&');
}

/** Case-insensitive SQL substring predicate for `columnExpr` containing `term`. */
export function sqlContainsLike(columnExpr: string, term: string): string {
  const pattern = `%${escapeSqlLikePattern(term.toLowerCase())}%`;
  return `LOWER(CAST(${columnExpr} AS TEXT)) LIKE ${sqliteString(pattern)} ESCAPE '\\'`;
}

/** Builds a SQL WHERE predicate (without `WHERE`) for exact or contains mode. */
export function buildTextMatchSql(
  columnExpr: string,
  value: string | undefined,
  mode: TextMatchMode,
): string | undefined {
  if (value === undefined) return undefined;
  const trimmed = value.trim();
  if (trimmed === '') return undefined;
  if (mode === 'exact') {
    return `${columnExpr} = ${sqliteString(value)}`;
  }
  return sqlContainsLike(columnExpr, trimmed);
}

/** Reads a sticky matrix value + match mode pair from URL hash / initial prop. */
export function readStickyTextFilter(
  initialValue: string | undefined,
  valueKey: string,
  matchKey: string,
): {readonly value: string | undefined; readonly mode: TextMatchMode} {
  const rawVal = readStickyParam(valueKey, initialValue);
  const value = rawVal !== undefined && rawVal !== '' ? rawVal : undefined;
  const rawMatch = readStickyParam(matchKey);
  const mode: TextMatchMode =
    rawMatch === 'contains' || rawMatch === 'exact'
      ? rawMatch
      : initialValue !== undefined && initialValue !== ''
        ? 'exact'
        : 'contains';
  return {value, mode};
}

/** Persists text filter value and match mode via history.replaceState. */
export function updateStickyTextFilter(
  valueKey: string,
  matchKey: string,
  nextValue: string | undefined,
  nextMode: TextMatchMode | undefined,
): void {
  replaceMatrixParam(
    valueKey,
    nextValue !== undefined && nextValue !== '' ? nextValue : undefined,
  );
  if (nextMode !== undefined) {
    replaceMatrixParam(matchKey, nextMode);
  }
}

export interface ClassFilterBarAttrs {
  readonly engine: Engine;
  readonly comboboxQuery: string;
  readonly preamble?: string;
  readonly cacheKey?: string;
  readonly value: string | undefined;
  readonly mode: TextMatchMode;
  readonly label?: string;
  readonly placeholder?: string;
  readonly icon?: string;
  readonly card?: boolean;
  readonly onValueChange: (next: string | undefined) => void;
  readonly onModeChange: (next: TextMatchMode) => void;
  readonly extraControls?: m.Children;
  readonly rightControls?: m.Children;
  readonly hasExtraFilters?: boolean;
  readonly onClearAll?: () => void;
}

/**
 * Opinionated standalone filter bar rendered directly above HDE DataGrids.
 * Pairs a SQL-backed class combobox with Contains / Exact matching and optional
 * view-specific filter controls.
 */
export const ClassFilterBar: m.Component<ClassFilterBarAttrs> = {
  view({attrs}) {
    const {
      engine,
      comboboxQuery,
      preamble,
      cacheKey,
      value,
      mode,
      label = 'Class',
      placeholder = 'Filter by class…',
      icon = 'category',
      card = false,
      onValueChange,
      onModeChange,
      extraControls,
      rightControls,
      hasExtraFilters = false,
      onClearAll,
    } = attrs;

    const isFiltered = value !== undefined || hasExtraFilters;

    return m(
      '.pf-hde-filter-bar',
      {className: card ? 'pf-hde-filter-bar--card' : undefined},
      [
        m('.pf-hde-filter-bar__group.pf-hde-filter-bar__group--grow', [
          m('span.pf-hde-filter-bar__label', label),
          m(SqlCombobox, {
            engine,
            query: comboboxQuery,
            preamble,
            cacheKey,
            value: value ?? '',
            placeholder,
            icon,
            onChange: (next) => onValueChange(next !== '' ? next : undefined),
          }),
        ]),
        m(
          '.pf-hde-filter-bar__group',
          m(
            RadioGroup,
            {
              selectedValue: mode,
              onValueChange: (v) => onModeChange(v as TextMatchMode),
            },
            [
              m(RadioGroup.Button, {value: 'contains'}, 'Contains'),
              m(RadioGroup.Button, {value: 'exact'}, 'Exact'),
            ],
          ),
        ),
        extraControls,
        isFiltered &&
          m(Button, {
            icon: 'close',
            label: 'Clear',
            variant: ButtonVariant.Minimal,
            compact: true,
            onclick: () => {
              onValueChange(undefined);
              onClearAll?.();
            },
          }),
        rightControls !== undefined && [
          m('.pf-hde-filter-bar__spacer'),
          rightControls,
        ],
      ],
    );
  },
};
