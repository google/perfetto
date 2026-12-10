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
import {Icons} from '../../../base/semantic_icons';
import {ClassNameWithWarning} from '../../../components/merged_class_warning';
import type {
  DataSource,
  DataSourceModel,
} from '../../../components/widgets/datagrid/data_source';
import type {CellRenderResult} from '../../../components/widgets/datagrid/datagrid_schema';
import type {Filter} from '../../../components/widgets/datagrid/model';
import type {SQLDataSource} from '../../../components/widgets/datagrid/sql_data_source';
import {filterToSql} from '../../../components/widgets/datagrid/sql_utils';
import type {Engine} from '../../../trace_processor/engine';
import {NUM, type SqlValue} from '../../../trace_processor/query_result';
import {Anchor} from '../../../widgets/anchor';
import {Button, ButtonVariant} from '../../../widgets/button';
import {Icon} from '../../../widgets/icon';
import {TextInput} from '../../../widgets/text_input';
import {Tooltip} from '../../../widgets/tooltip';
import {fmtSize} from './format';
import type {ClassSearchMatchMode, NavState} from './nav_state';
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

  use({engine, query, preamble, filters}: RowCountArgs): RowCount {
    const prefix = preamble ? `${preamble};\n` : '';
    const total = this.totalMemo.use({
      key: {prefix, query},
      compute: () =>
        countRows(engine, `${prefix}SELECT COUNT(*) AS cnt FROM (${query})`),
    }).data;

    if (filters.length === 0) return {total};

    const where = filters.map((f) => filterToSql(f, f.field)).join(' AND ');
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

const CLASS_SEARCH_DEBOUNCE_MS = 150;

// Builds a case-insensitive SQLite GLOB substring pattern for `cls`, escaping
// glob metacharacters so literal class syntax like `byte[]` matches cleanly.
function classSearchGlob(query: string): string {
  const escaped = query
    .replaceAll('[', '[[]')
    .replace(/[a-zA-Z]/g, (ch) => `[${ch.toLowerCase()}${ch.toUpperCase()}]`)
    .replaceAll('?', '[?]')
    .replaceAll('*', '[*]');
  return `*${escaped}*`;
}

export type {ClassSearchMatchMode};

export interface ClassSearchFilterOpts {
  readonly field?: string;
  readonly placeholder?: string;
  readonly allowExactMatch?: boolean;
}

/**
 * Reusable debounced class-name search box for SQL-backed Heap Dump Explorer
 * DataGrid views. Injects a substring or exact filter on `cls` into the
 * DataSource and RowCounter without adding a filter chip to the toolbar.
 */
export class ClassSearchFilter {
  private readonly field: string;
  private readonly placeholder: string;
  private readonly allowExactMatch: boolean;
  private input = '';
  private applied = '';
  private matchMode: ClassSearchMatchMode = 'contains';
  private debounceTimer: ReturnType<typeof setTimeout> | undefined;
  private onChange?: (value: string, matchMode: ClassSearchMatchMode) => void;

  constructor(opts: ClassSearchFilterOpts = {}) {
    this.field = opts.field ?? 'cls';
    this.placeholder = opts.placeholder ?? 'Search classes\u2026';
    this.allowExactMatch = opts.allowExactMatch ?? false;
  }

  /**
   * Synchronizes the filter with external (e.g. URL-driven) state. External
   * changes (initial load, link navigation, back/forward) apply immediately
   * and cancel any pending debounce; matching state preserves the active
   * typing debounce timer.
   */
  sync(
    value: string,
    matchMode: ClassSearchMatchMode,
    onChange: (value: string, matchMode: ClassSearchMatchMode) => void,
  ): void {
    this.onChange = onChange;
    if (value !== this.input || matchMode !== this.matchMode) {
      clearTimeout(this.debounceTimer);
      this.debounceTimer = undefined;
      this.input = value;
      this.applied = value;
      this.matchMode = matchMode;
    }
  }

  private activeFilter(): Filter | undefined {
    const trimmed = this.applied.trim();
    if (trimmed === '') return undefined;
    if (this.matchMode === 'exact') {
      return {field: this.field, op: '=', value: trimmed};
    }
    return {field: this.field, op: 'glob', value: classSearchGlob(trimmed)};
  }

  private withFilter(model: DataSourceModel): DataSourceModel {
    const f = this.activeFilter();
    if (f === undefined) return model;
    return {
      ...model,
      filters: [...(model.filters ?? []), f],
    };
  }

  wrapDataSource(raw: SQLDataSource): DataSource {
    return {
      useRows: (model) => raw.useRows(this.withFilter(model)),
      useAggregateSummaries: (model) =>
        raw.useAggregateSummaries(this.withFilter(model)),
      useDistinctValues: (col) => raw.useDistinctValues(col),
      useParameterKeys: (prefix) => raw.useParameterKeys(prefix),
      exportData: (model) => raw.exportData(this.withFilter(model)),
    };
  }

  combineFilters(filters: readonly Filter[]): readonly Filter[] {
    const f = this.activeFilter();
    return f !== undefined ? [...filters, f] : filters;
  }

  emptyStateMessage(noun: string): string | undefined {
    const trimmed = this.applied.trim();
    if (trimmed === '') return undefined;
    return this.matchMode === 'exact'
      ? `No ${noun} with class "${trimmed}"`
      : `No ${noun} match "${trimmed}"`;
  }

  private setImmediate(text: string): void {
    clearTimeout(this.debounceTimer);
    this.debounceTimer = undefined;
    this.input = text;
    this.applied = text;
    this.onChange?.(text, this.matchMode);
  }

  private toggleMatchMode(): void {
    this.matchMode = this.matchMode === 'exact' ? 'contains' : 'exact';
    if (this.debounceTimer !== undefined) {
      clearTimeout(this.debounceTimer);
      this.debounceTimer = undefined;
      this.applied = this.input;
    }
    this.onChange?.(this.input, this.matchMode);
  }

  private onInput(text: string): void {
    this.input = text;
    clearTimeout(this.debounceTimer);
    this.debounceTimer = setTimeout(() => {
      this.debounceTimer = undefined;
      this.applied = this.input;
      m.redraw();
    }, CLASS_SEARCH_DEBOUNCE_MS);
    this.onChange?.(text, this.matchMode);
  }

  renderToolbarInput(placeholder = this.placeholder): m.Children {
    return m('.pf-hde-class-search', [
      m(TextInput, {
        className: 'pf-hde-class-search__input',
        leftIcon: Icons.Search,
        rightContent:
          this.input !== '' &&
          m(Button, {
            icon: Icons.Close,
            variant: ButtonVariant.Minimal,
            compact: true,
            title: 'Clear search',
            onclick: () => this.setImmediate(''),
          }),
        placeholder,
        value: this.input,
        onInput: (text: string) => this.onInput(text),
        onkeydown: (e: KeyboardEvent) => {
          if (e.key === 'Escape' && this.input !== '') {
            this.setImmediate('');
          }
        },
      }),
      this.allowExactMatch &&
        m(Button, {
          'icon': 'match_word',
          'variant': ButtonVariant.Outlined,
          'active': this.matchMode === 'exact',
          'aria-label': 'Exact match',
          'aria-pressed': this.matchMode === 'exact',
          'tooltip':
            this.matchMode === 'exact'
              ? 'Exact match (on) — matching exact class name; click for contains'
              : 'Exact match (off) — matching classes containing text; click for exact match',
          'onclick': () => this.toggleMatchMode(),
        }),
    ]);
  }

  dispose(): void {
    clearTimeout(this.debounceTimer);
    this.debounceTimer = undefined;
  }
}
