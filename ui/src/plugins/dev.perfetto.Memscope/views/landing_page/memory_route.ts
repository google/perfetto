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

import {z} from 'zod';
import {assertUnreachable} from '../../../../base/assert';
import {Time} from '../../../../base/time';
import type {Trace} from '../../../../public/trace';
import {TREE_EXPLORER_STATE_SCHEMA} from '../../../../widgets/tree_explorer';
import type {MemSelection} from './selection';

export const MEMORY_PAGE_ROOT = '/memory';

export type FlamegraphNavMode = 'flamegraph' | 'tree' | 'flat';

export type JavaHeapView =
  | {readonly kind: 'java-flamegraph'; readonly mode?: FlamegraphNavMode}
  | {readonly kind: 'java-classes'; readonly rootClass?: string}
  | {readonly kind: 'java-objects'; readonly cls?: string}
  | {readonly kind: 'java-dominators'}
  | {
      readonly kind: 'java-bitmaps';
      readonly id?: number;
      readonly filterKey?: string;
      readonly dimensions?: string;
    }
  | {readonly kind: 'java-strings'; readonly q?: string}
  | {readonly kind: 'java-arrays'; readonly arrayHash?: string}
  | {readonly kind: 'java-callstack'}
  | {readonly kind: 'java-duplicates'}
  | {readonly kind: 'java-object'; readonly id: number}
  | {
      readonly kind: 'java-flamegraph-objects';
      readonly pathHashes?: string;
      readonly isDominator?: boolean;
    };

export type MemoryView =
  | {readonly kind: 'overview'}
  | {readonly kind: 'smaps'; readonly filter?: string}
  | {readonly kind: 'native-flamegraph'}
  | {readonly kind: 'native-tree'}
  | {readonly kind: 'native-allocators'}
  | JavaHeapView;

export type MainPaneKey = 'overview' | 'smaps' | 'java' | 'native';

export interface MemoryRoute {
  readonly upid?: number;
  readonly view: MemoryView;
}

export type MemoryHrefFn = (view: MemoryView) => string;

export function isJavaHeapView(view: MemoryView): view is JavaHeapView {
  return view.kind.startsWith('java-');
}

export function mainPaneForView(view: MemoryView): MainPaneKey {
  switch (view.kind) {
    case 'overview':
      return 'overview';
    case 'smaps':
      return 'smaps';
    case 'native-flamegraph':
    case 'native-tree':
    case 'native-allocators':
      return 'native';
    case 'java-flamegraph':
    case 'java-classes':
    case 'java-objects':
    case 'java-dominators':
    case 'java-bitmaps':
    case 'java-strings':
    case 'java-arrays':
    case 'java-callstack':
    case 'java-duplicates':
    case 'java-object':
    case 'java-flamegraph-objects':
      return 'java';
    default:
      assertUnreachable(view);
  }
}

// --- Persisted permalink storage schema --------------------------------------

const DUMP_SELECTION_SCHEMA = z.object({
  smaps: z.string().optional(),
  java: z.string().optional(),
  native: z.string().optional(),
});

const MEM_SELECTION_SCHEMA = z.discriminatedUnion('kind', [
  z.object({
    kind: z.literal('single'),
    sel: DUMP_SELECTION_SCHEMA,
  }),
  z.object({
    kind: z.literal('range'),
    base: z.string(),
    sel: z.string(),
  }),
]);

type StoredMemSelection = z.infer<typeof MEM_SELECTION_SCHEMA>;

const INSTANCE_TAB_SCHEMA = z.object({
  kind: z.literal('instance'),
  objId: z.number(),
});

const FLAMEGRAPH_TAB_SCHEMA = z.object({
  kind: z.literal('flamegraph'),
  pathHashes: z.string(),
  isDominator: z.boolean(),
});

export const MEMORY_TAB_SCHEMA = z.discriminatedUnion('kind', [
  INSTANCE_TAB_SCHEMA,
  FLAMEGRAPH_TAB_SCHEMA,
]);

export type MemoryTab = z.infer<typeof MEMORY_TAB_SCHEMA>;

// Plain persisted POJO state for Memory Explorer (serialized into permalinks
// via trace.registerStorage). Contains only user selections, open tab
// identifiers, and panel UI state — never cached query results.
export const MEMSCOPE_STATE_SCHEMA = z
  .object({
    selections: z.record(z.string(), MEM_SELECTION_SCHEMA).optional(),
    tabs: z.array(MEMORY_TAB_SCHEMA).optional(),
    flamegraphPanelState: TREE_EXPLORER_STATE_SCHEMA.optional(),
    callstackPanelState: TREE_EXPLORER_STATE_SCHEMA.optional(),
  })
  .readonly();

export type MemscopeState = z.infer<typeof MEMSCOPE_STATE_SCHEMA>;

export const DEFAULT_MEMSCOPE_STATE: MemscopeState = {};

export function memoryTabKey(tab: MemoryTab): string {
  switch (tab.kind) {
    case 'instance':
      return `inst-${tab.objId}`;
    case 'flamegraph':
      return `fg-${tab.isDominator ? 'd' : 'n'}:${tab.pathHashes}`;
    default:
      assertUnreachable(tab);
  }
}

export function memoryTabEquals(a: MemoryTab, b: MemoryTab): boolean {
  if (a.kind === 'instance' && b.kind === 'instance') {
    return a.objId === b.objId;
  }
  if (a.kind === 'flamegraph' && b.kind === 'flamegraph') {
    return a.pathHashes === b.pathHashes && a.isDominator === b.isDominator;
  }
  return false;
}

export function viewForMemoryTab(tab: MemoryTab): JavaHeapView {
  switch (tab.kind) {
    case 'instance':
      return {kind: 'java-object', id: tab.objId};
    case 'flamegraph':
      return {
        kind: 'java-flamegraph-objects',
        pathHashes: tab.pathHashes,
        isDominator: tab.isDominator,
      };
    default:
      assertUnreachable(tab);
  }
}

export function tabForMemoryView(view: MemoryView): MemoryTab | undefined {
  if (view.kind === 'java-object') {
    return {kind: 'instance', objId: view.id};
  }
  if (
    view.kind === 'java-flamegraph-objects' &&
    view.pathHashes !== undefined
  ) {
    return {
      kind: 'flamegraph',
      pathHashes: view.pathHashes,
      isDominator: view.isDominator ?? false,
    };
  }
  return undefined;
}

export function withAddedTab(
  state: MemscopeState,
  tab: MemoryTab,
): MemscopeState {
  const existing = state.tabs ?? [];
  if (existing.some((t) => memoryTabEquals(t, tab))) {
    return state;
  }
  return {
    ...state,
    tabs: [...existing, tab],
  };
}

export function withRemovedTab(
  state: MemscopeState,
  tab: MemoryTab,
): MemscopeState {
  const existing = state.tabs;
  if (existing === undefined) return state;
  const filtered = existing.filter((t) => !memoryTabEquals(t, tab));
  if (filtered.length === existing.length) return state;
  const next: {-readonly [K in keyof MemscopeState]: MemscopeState[K]} = {
    ...state,
  };
  if (filtered.length > 0) {
    next.tabs = filtered;
  } else {
    delete next.tabs;
  }
  return next;
}

export function withClearedDumpState(state: MemscopeState): MemscopeState {
  if (
    state.tabs === undefined &&
    state.flamegraphPanelState === undefined &&
    state.callstackPanelState === undefined
  ) {
    return state;
  }
  const next: {-readonly [K in keyof MemscopeState]: MemscopeState[K]} = {
    ...state,
  };
  delete next.tabs;
  delete next.flamegraphPanelState;
  delete next.callstackPanelState;
  return next;
}

export function getStoredSelection(
  state: MemscopeState,
  upid: number,
): MemSelection | undefined {
  const raw = state.selections?.[String(upid)];
  if (raw === undefined) return undefined;
  try {
    if (raw.kind === 'range') {
      return {
        kind: 'range',
        base: Time.fromRaw(BigInt(raw.base)),
        sel: Time.fromRaw(BigInt(raw.sel)),
      };
    }
    return {
      kind: 'single',
      sel: {
        ...(raw.sel.smaps !== undefined
          ? {smaps: Time.fromRaw(BigInt(raw.sel.smaps))}
          : {}),
        ...(raw.sel.java !== undefined
          ? {java: Time.fromRaw(BigInt(raw.sel.java))}
          : {}),
        ...(raw.sel.native !== undefined
          ? {native: Time.fromRaw(BigInt(raw.sel.native))}
          : {}),
      },
    };
  } catch {
    return undefined;
  }
}

export function withStoredSelection(
  state: MemscopeState,
  upid: number,
  next: MemSelection | undefined,
): MemscopeState {
  const key = String(upid);
  const existing = state.selections ?? {};
  if (next === undefined) {
    if (!(key in existing)) return state;
    const copy: Record<string, StoredMemSelection> = {...existing};
    delete copy[key];
    const nextState: {-readonly [K in keyof MemscopeState]: MemscopeState[K]} =
      {...state};
    if (Object.keys(copy).length > 0) {
      nextState.selections = copy;
    } else {
      delete nextState.selections;
    }
    return nextState;
  }
  const encoded: StoredMemSelection =
    next.kind === 'range'
      ? {
          kind: 'range',
          base: next.base.toString(),
          sel: next.sel.toString(),
        }
      : {
          kind: 'single',
          sel: {
            ...(next.sel.smaps !== undefined
              ? {smaps: next.sel.smaps.toString()}
              : {}),
            ...(next.sel.java !== undefined
              ? {java: next.sel.java.toString()}
              : {}),
            ...(next.sel.native !== undefined
              ? {native: next.sel.native.toString()}
              : {}),
          },
        };
  return {
    ...state,
    selections: {
      ...existing,
      [key]: encoded,
    },
  };
}

// --- Matrix-parameter encoding & decoding ------------------------------------

function safeDecodeURIComponent(value: string): string {
  try {
    return decodeURIComponent(value);
  } catch {
    return value;
  }
}

// Formats `;k=v` matrix parameters onto a path segment. Matrix parameters live
// inside URL.pathname, so Perfetto's Router (which strips unknown `?` query
// args) preserves them verbatim across navigation, reloads, and back/forward.
function formatMatrixParams(
  entries: ReadonlyArray<readonly [string, string | undefined]>,
): string {
  let out = '';
  for (const [key, value] of entries) {
    if (value !== undefined && value !== '') {
      out += `;${key}=${encodeURIComponent(value)}`;
    }
  }
  return out;
}

function pathSegment(base: string, value?: string): string {
  return value ? `${base}_${encodeURIComponent(value)}` : base;
}

function parseSegmentParams(rawSegment: string): {
  readonly basePath: string;
  readonly getParam: (key: string) => string | undefined;
} {
  const qIdx = rawSegment.indexOf('?');
  const pathWithMatrix = qIdx === -1 ? rawSegment : rawSegment.slice(0, qIdx);
  const queryStr = qIdx === -1 ? '' : rawSegment.slice(qIdx + 1);
  const sp = new URLSearchParams(queryStr);

  const matrixParts = pathWithMatrix.split(';');
  const basePath = matrixParts[0] ?? '';
  const matrix = new Map<string, string>();
  for (let i = 1; i < matrixParts.length; i++) {
    const part = matrixParts[i];
    if (part === undefined || part === '') continue;
    const eq = part.indexOf('=');
    if (eq === -1) continue;
    const key = safeDecodeURIComponent(part.slice(0, eq));
    const val = safeDecodeURIComponent(part.slice(eq + 1));
    if (val !== '') {
      matrix.set(key, val);
    }
  }

  return {
    basePath,
    getParam: (key: string): string | undefined => {
      const fromMatrix = matrix.get(key);
      if (fromMatrix !== undefined) return fromMatrix;
      const fromQuery = sp.get(key);
      return fromQuery !== null && fromQuery !== '' ? fromQuery : undefined;
    },
  };
}

// --- Formatting & parsing routes ---------------------------------------------

export function formatJavaHeapSubpage(view: JavaHeapView): string {
  switch (view.kind) {
    case 'java-flamegraph': {
      const mode =
        view.mode === 'tree' || view.mode === 'flat' ? view.mode : undefined;
      return pathSegment('flamegraph', mode);
    }
    case 'java-classes':
      return 'classes' + formatMatrixParams([['root', view.rootClass]]);
    case 'java-objects':
      return 'objects' + formatMatrixParams([['cls', view.cls]]);
    case 'java-dominators':
      return 'dominators';
    case 'java-bitmaps': {
      const base = pathSegment(
        'bitmaps',
        view.id !== undefined ? `0x${view.id.toString(16)}` : undefined,
      );
      return (
        base +
        formatMatrixParams([
          ['fk', view.filterKey],
          ['dim', view.dimensions],
        ])
      );
    }
    case 'java-strings':
      return 'strings' + formatMatrixParams([['q', view.q]]);
    case 'java-arrays':
      return 'arrays' + formatMatrixParams([['ah', view.arrayHash]]);
    case 'java-callstack':
      return 'callstack';
    case 'java-duplicates':
      return 'duplicates';
    case 'java-object':
      return pathSegment('object', `0x${view.id.toString(16)}`);
    case 'java-flamegraph-objects': {
      if (view.pathHashes === undefined) {
        return 'flamegraph_objects';
      }
      const flag = view.isDominator ? '1' : '0';
      return `flamegraph_objects_${flag}_${encodeURIComponent(view.pathHashes)}`;
    }
    default:
      assertUnreachable(view);
  }
}

export function parseJavaHeapSubpage(
  subpage: string | undefined,
): JavaHeapView {
  if (!subpage) return {kind: 'java-flamegraph'};
  const cleaned = subpage.startsWith('/') ? subpage.slice(1) : subpage;
  if (cleaned === '') return {kind: 'java-flamegraph'};

  const {basePath, getParam} = parseSegmentParams(cleaned);

  let viewName: string;
  let param: string;
  if (basePath.startsWith('flamegraph_objects')) {
    viewName = 'flamegraph-objects';
    param = basePath.slice('flamegraph_objects'.length + 1) || '';
  } else if (basePath.startsWith('object/')) {
    viewName = 'object';
    param = basePath.slice('object/'.length);
  } else {
    const idx = basePath.indexOf('_');
    viewName = idx === -1 ? basePath : basePath.slice(0, idx);
    param = idx === -1 ? '' : basePath.slice(idx + 1);
  }

  switch (viewName) {
    case '':
      return {kind: 'java-flamegraph'};
    case 'flamegraph': {
      const mode: FlamegraphNavMode | undefined =
        param === 'tree' || param === 'flat' ? param : undefined;
      return mode !== undefined
        ? {kind: 'java-flamegraph', mode}
        : {kind: 'java-flamegraph'};
    }
    case 'classes': {
      const rootClass = getParam('root');
      return rootClass !== undefined
        ? {kind: 'java-classes', rootClass}
        : {kind: 'java-classes'};
    }
    case 'objects': {
      const cls =
        getParam('cls') ?? (param ? safeDecodeURIComponent(param) : undefined);
      return cls !== undefined
        ? {kind: 'java-objects', cls}
        : {kind: 'java-objects'};
    }
    case 'dominators':
      return {kind: 'java-dominators'};
    case 'bitmaps': {
      const selectedId = param.startsWith('0x')
        ? parseInt(param.slice(2), 16)
        : param
          ? parseInt(param, 10)
          : 0;
      const filterKey = getParam('fk');
      const dimensions = getParam('dim');
      return {
        kind: 'java-bitmaps',
        ...(selectedId ? {id: selectedId} : {}),
        ...(filterKey !== undefined ? {filterKey} : {}),
        ...(dimensions !== undefined ? {dimensions} : {}),
      };
    }
    case 'strings': {
      const q = getParam('q');
      return q !== undefined
        ? {kind: 'java-strings', q}
        : {kind: 'java-strings'};
    }
    case 'arrays': {
      const arrayHash = getParam('ah');
      return arrayHash !== undefined
        ? {kind: 'java-arrays', arrayHash}
        : {kind: 'java-arrays'};
    }
    case 'callstack':
      return {kind: 'java-callstack'};
    case 'duplicates':
    case 'overview':
      return {kind: 'java-duplicates'};
    case 'object': {
      const raw = param || '0';
      const id = raw.startsWith('0x')
        ? parseInt(raw.slice(2), 16)
        : parseInt(raw, 10);
      return {kind: 'java-object', id: id || 0};
    }
    case 'flamegraph-objects': {
      if (param === '') return {kind: 'java-flamegraph-objects'};
      const us = param.indexOf('_');
      const isDominator = us > 0 && param.slice(0, us) === '1';
      const rest = us === -1 ? param : param.slice(us + 1);
      return {
        kind: 'java-flamegraph-objects',
        pathHashes: safeDecodeURIComponent(rest),
        isDominator,
      };
    }
    default:
      return {kind: 'java-flamegraph'};
  }
}

export function formatMemorySubpage(upid: number, view: MemoryView): string {
  switch (view.kind) {
    case 'overview':
      return `${upid}`;
    case 'smaps':
      return `${upid}/smaps${formatMatrixParams([['filter', view.filter]])}`;
    case 'native-flamegraph':
      return `${upid}/native/flamegraph`;
    case 'native-tree':
      return `${upid}/native/tree`;
    case 'native-allocators':
      return `${upid}/native/allocators`;
    case 'java-flamegraph':
    case 'java-classes':
    case 'java-objects':
    case 'java-dominators':
    case 'java-bitmaps':
    case 'java-strings':
    case 'java-arrays':
    case 'java-callstack':
    case 'java-duplicates':
    case 'java-object':
    case 'java-flamegraph-objects':
      return `${upid}/heap/${formatJavaHeapSubpage(view)}`;
    default:
      assertUnreachable(view);
  }
}

export function memoryHref(upid: number, view: MemoryView): string {
  return `#!${MEMORY_PAGE_ROOT}/${formatMemorySubpage(upid, view)}`;
}

// Replaces the URL hash in place without pushing a browser history entry or
// firing hashchange (so live typing/filtering never trips Router's livelock
// guard), while preserving any `?local_cache_key=...` query suffix.
function replaceHashPreservingArgs(targetHash: string): void {
  const currentHash = location.hash;
  const qIdx = currentHash.indexOf('?');
  const suffix = qIdx !== -1 ? currentHash.slice(qIdx) : '';
  const nextHash = `${targetHash}${suffix}`;
  if (nextHash !== currentHash) {
    history.replaceState(null, '', nextHash);
  }
}

export function navigateMemory(
  trace: Trace,
  upid: number,
  view: MemoryView,
  opts?: {readonly replace?: boolean},
): void {
  const href = memoryHref(upid, view);
  if (opts?.replace === true) {
    replaceHashPreservingArgs(href);
  } else {
    trace.navigate(href);
  }
}

export function clearMemoryFilters(
  trace: Trace,
  upid: number,
  currentView: MemoryView,
  keys: readonly string[],
): void {
  const nextView = clearViewFilters(currentView, keys);
  if (nextView === undefined) return;
  navigateMemory(trace, upid, nextView, {replace: true});
}

export function parseMemorySubpage(subpage: string | undefined): MemoryRoute {
  if (!subpage) {
    return {view: {kind: 'overview'}};
  }
  const parts = subpage.split('/').filter((x) => x !== '');
  const first = parts[0];
  if (first === undefined) {
    return {view: {kind: 'overview'}};
  }
  const upid = parseInt(first, 10);
  const safeUpid = Number.isNaN(upid) ? Number.NaN : upid;
  const rawSeg1 = parts[1];
  const rawSeg2 = parts[2];

  if (rawSeg1 === undefined) {
    return {upid: safeUpid, view: {kind: 'overview'}};
  }

  const seg1 = parseSegmentParams(rawSeg1);

  if (seg1.basePath === 'smaps' || seg1.basePath === 'files') {
    const filter = seg1.getParam('filter');
    return {
      upid: safeUpid,
      view: filter !== undefined ? {kind: 'smaps', filter} : {kind: 'smaps'},
    };
  }
  if (seg1.basePath === 'java') {
    if (rawSeg2 === 'bitmaps') {
      return {upid: safeUpid, view: {kind: 'java-bitmaps'}};
    }
    return {upid: safeUpid, view: {kind: 'overview'}};
  }
  if (seg1.basePath === 'native') {
    if (rawSeg2 === 'flamegraph') {
      return {upid: safeUpid, view: {kind: 'native-flamegraph'}};
    }
    if (rawSeg2 === 'tree') {
      return {upid: safeUpid, view: {kind: 'native-tree'}};
    }
    if (rawSeg2 === 'allocators') {
      return {upid: safeUpid, view: {kind: 'native-allocators'}};
    }
    return {upid: safeUpid, view: {kind: 'overview'}};
  }
  if (seg1.basePath === 'heap') {
    const rest = parts.slice(2).join('/');
    return {
      upid: safeUpid,
      view: parseJavaHeapSubpage(rest),
    };
  }
  return {upid: safeUpid, view: {kind: 'overview'}};
}

// Returns a copy of `view` with the given filter param(s) cleared, or undefined
// if none of the specified params were present.
export function clearViewFilters(
  view: MemoryView,
  keys: readonly string[],
): MemoryView | undefined {
  let cur = view;
  let changed = false;
  for (const key of keys) {
    const next = clearSingleViewFilter(cur, key);
    if (next !== undefined) {
      cur = next;
      changed = true;
    }
  }
  return changed ? cur : undefined;
}

function clearSingleViewFilter(
  view: MemoryView,
  key: string,
): MemoryView | undefined {
  switch (view.kind) {
    case 'smaps':
      return key === 'filter' && view.filter !== undefined
        ? {kind: 'smaps'}
        : undefined;
    case 'java-classes':
      return key === 'rootClass' && view.rootClass !== undefined
        ? {kind: 'java-classes'}
        : undefined;
    case 'java-objects':
      return key === 'cls' && view.cls !== undefined
        ? {kind: 'java-objects'}
        : undefined;
    case 'java-bitmaps': {
      if (key === 'filterKey' && view.filterKey !== undefined) {
        return {
          kind: 'java-bitmaps',
          ...(view.id !== undefined ? {id: view.id} : {}),
          ...(view.dimensions !== undefined
            ? {dimensions: view.dimensions}
            : {}),
        };
      }
      if (key === 'dimensions' && view.dimensions !== undefined) {
        return {
          kind: 'java-bitmaps',
          ...(view.id !== undefined ? {id: view.id} : {}),
          ...(view.filterKey !== undefined ? {filterKey: view.filterKey} : {}),
        };
      }
      return undefined;
    }
    case 'java-strings':
      return key === 'q' && view.q !== undefined
        ? {kind: 'java-strings'}
        : undefined;
    case 'java-arrays':
      return key === 'arrayHash' && view.arrayHash !== undefined
        ? {kind: 'java-arrays'}
        : undefined;
    default:
      return undefined;
  }
}
