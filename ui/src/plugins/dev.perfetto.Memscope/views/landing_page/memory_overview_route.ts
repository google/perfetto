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

import {matchRoute, type RouteMatch} from '../../../../widgets/router';
import {
  type DefaultNavView,
  type HeapDynamicTab,
  type NavState,
  normalizePathHashes,
  parseDominatorFlag,
  parseHexOrDecId,
  stateToSubpage,
} from '../../heap_dump_explorer/nav_state';
import type {SnapshotSelection} from './snapshot_clusters';

export const MEMORY_OVERVIEW_ROUTE = '/memory';
export const MEMORY_OVERVIEW_PARAMS_DELIMITER = ';';
export const DEFAULT_PAGE_CALLOUT_PARAM = 'default_callout';

// The entire Memory Overview URL tree in one place. Every pattern matches the
// `memory/upid/:upid/...` path. `:snap` is either a single 1-based cluster id
// (`3`) or a diff range (`1..3`, baseline..current).
export const MEMORY_ROUTES = {
  upidOnly: 'memory/upid/:upid',
  summary: 'memory/upid/:upid/snapshot/:snap',
  smaps: 'memory/upid/:upid/snapshot/:snap/smaps',
  smapsFiles: 'memory/upid/:upid/snapshot/:snap/smaps/files',
  smapsAnon: 'memory/upid/:upid/snapshot/:snap/smaps/anon',
  smapsGraphics: 'memory/upid/:upid/snapshot/:snap/smaps/graphics',
  javaDefault: 'memory/upid/:upid/snapshot/:snap/java',
  javaOverview: 'memory/upid/:upid/snapshot/:snap/java/overview',
  javaFlamegraph: 'memory/upid/:upid/snapshot/:snap/java/flamegraph',
  javaClasses: 'memory/upid/:upid/snapshot/:snap/java/classes',
  javaObjects: 'memory/upid/:upid/snapshot/:snap/java/objects',
  javaDominators: 'memory/upid/:upid/snapshot/:snap/java/dominators',
  javaBitmaps: 'memory/upid/:upid/snapshot/:snap/java/bitmaps',
  javaStrings: 'memory/upid/:upid/snapshot/:snap/java/strings',
  javaArrays: 'memory/upid/:upid/snapshot/:snap/java/arrays',
  javaCallstack: 'memory/upid/:upid/snapshot/:snap/java/callstack',
  javaObject: 'memory/upid/:upid/snapshot/:snap/java/object/:id',
  javaFlamegraphObjects:
    'memory/upid/:upid/snapshot/:snap/java/flamegraph_objects/:dom/:hashes',
  nativeDefault: 'memory/upid/:upid/snapshot/:snap/native',
  nativeFlamegraph: 'memory/upid/:upid/snapshot/:snap/native/flamegraph',
  nativeTree: 'memory/upid/:upid/snapshot/:snap/native/tree',
  nativeAllocators: 'memory/upid/:upid/snapshot/:snap/native/allocators',
} as const;

export type SmapsViewPath = 'files' | 'anon' | 'graphics';

export type NativeViewPath = 'flamegraph' | 'tree' | 'allocators';

// View-level patterns (after stripping `memory/upid/:upid/snapshot/:snap`) used
// by MemoryOverviewPage's Router so Summary and SmapsDetail stay mounted across
// `:snap` changes without re-running per-process queries.
export const MEMORY_VIEW_ROUTES = {
  summary: '',
  smaps: 'smaps',
  smapsFiles: 'smaps/files',
  smapsAnon: 'smaps/anon',
  smapsGraphics: 'smaps/graphics',
  javaOverview: 'java/overview',
  javaFlamegraph: 'java/flamegraph',
  javaClasses: 'java/classes',
  javaObjects: 'java/objects',
  javaDominators: 'java/dominators',
  javaBitmaps: 'java/bitmaps',
  javaStrings: 'java/strings',
  javaArrays: 'java/arrays',
  javaCallstack: 'java/callstack',
  javaObject: 'java/object/:id',
  javaFlamegraphObjects: 'java/flamegraph_objects/:dom/:hashes',
  nativeFlamegraph: 'native/flamegraph',
  nativeTree: 'native/tree',
  nativeAllocators: 'native/allocators',
} as const;

export const MEMORY_OVERVIEW_PATTERNS: ReadonlyArray<string> =
  Object.values(MEMORY_ROUTES);

const SMAPS_ROUTE_PREFIX = 'memory/upid/:upid/snapshot/:snap/smaps/';
const JAVA_ROUTE_PREFIX = 'memory/upid/:upid/snapshot/:snap/java/';
const NATIVE_ROUTE_PREFIX = 'memory/upid/:upid/snapshot/:snap/native/';

export function isSmapsRoute(pattern: string): boolean {
  return (
    pattern === MEMORY_ROUTES.smaps || pattern.startsWith(SMAPS_ROUTE_PREFIX)
  );
}

export function isJavaRoute(pattern: string): boolean {
  return (
    pattern === MEMORY_ROUTES.javaDefault ||
    pattern.startsWith(JAVA_ROUTE_PREFIX)
  );
}

export function isNativeRoute(pattern: string): boolean {
  return (
    pattern === MEMORY_ROUTES.nativeDefault ||
    pattern.startsWith(NATIVE_ROUTE_PREFIX)
  );
}

const MAX_SAFE_INT_BIGINT = BigInt(Number.MAX_SAFE_INTEGER);

export function parseUpid(raw: string | undefined): number | undefined {
  if (raw === undefined || !/^\d+$/.test(raw)) return undefined;
  const v = BigInt(raw);
  if (v > MAX_SAFE_INT_BIGINT) return undefined;
  return Number(v);
}

export function parseClusterId(raw: string | undefined): number | undefined {
  if (raw === undefined || !/^[1-9]\d*$/.test(raw)) return undefined;
  const v = BigInt(raw);
  if (v > MAX_SAFE_INT_BIGINT) return undefined;
  return Number(v);
}

// Parses a `:snap` segment: either `<id>` (e.g. `3`) or `<baseId>..<id>` (e.g.
// `1..3` or `3..3`). Rejects zero/negative IDs and non-numeric tokens.
export function parseSnapshotSelection(
  raw: string | undefined,
): SnapshotSelection | undefined {
  if (raw === undefined || raw === '') return undefined;
  const dotIdx = raw.indexOf('..');
  if (dotIdx === -1) {
    const id = parseClusterId(raw);
    return id !== undefined ? {id} : undefined;
  }
  const baseRaw = raw.slice(0, dotIdx);
  const idRaw = raw.slice(dotIdx + 2);
  const baseId = parseClusterId(baseRaw);
  const id = parseClusterId(idRaw);
  if (baseId === undefined || id === undefined) {
    return undefined;
  }
  return {baseId, id};
}

export function formatSnapshotSelection(sel: SnapshotSelection): string {
  if (sel.baseId !== undefined) {
    return `${sel.baseId}..${sel.id}`;
  }
  return `${sel.id}`;
}

// Concrete view-relative route path (matching Router's view-level routes) for
// a single open object inspector tab.
export function javaObjectViewPath(objId: number): string {
  return `java/object/0x${objId.toString(16)}`;
}

// Concrete view-relative route path (matching Router's view-level routes) for
// a single open flamegraph-objects drill-down tab.
export function javaFlamegraphObjectsViewPath(
  pathHashes: string,
  isDominator: boolean,
): string {
  return `java/flamegraph_objects/${isDominator ? '1' : '0'}/${encodeURIComponent(pathHashes)}`;
}

export function upidSubpage(upid: number): string {
  return `upid/${upid}`;
}

export function snapshotSubpage(upid: number, snap: SnapshotSelection): string {
  return `upid/${upid}/snapshot/${formatSnapshotSelection(snap)}`;
}

// Central href builders for all Memory Overview + Java Heap links,
// encapsulating the `#!/memory` root, `:snap` cluster encoding, and `;` matrix
// params.
export const memoryOverviewHref = {
  root: (): string => `#!${MEMORY_OVERVIEW_ROUTE}`,

  subpage: (subpage: string): string => {
    const clean = subpage.replace(/^\/+|\/+$/g, '');
    return clean === ''
      ? `#!${MEMORY_OVERVIEW_ROUTE}`
      : `#!${MEMORY_OVERVIEW_ROUTE}/${clean}`;
  },

  upid: (upid: number): string =>
    `#!${MEMORY_OVERVIEW_ROUTE}/${upidSubpage(upid)}`,

  summary: (upid: number, snap: SnapshotSelection): string =>
    `#!${MEMORY_OVERVIEW_ROUTE}/${snapshotSubpage(upid, snap)}`,

  smaps: (
    upid: number,
    snap: SnapshotSelection,
    viewPath?: SmapsViewPath,
  ): string =>
    viewPath !== undefined
      ? `#!${MEMORY_OVERVIEW_ROUTE}/${snapshotSubpage(upid, snap)}/smaps/${viewPath}`
      : `#!${MEMORY_OVERVIEW_ROUTE}/${snapshotSubpage(upid, snap)}/smaps`,

  java: (upid: number, snap: SnapshotSelection, state: NavState): string =>
    `#!${MEMORY_OVERVIEW_ROUTE}/${snapshotSubpage(upid, snap)}/java/${stateToSubpage(state)}`,

  javaView: (upid: number, snap: SnapshotSelection, viewPath: string): string =>
    `#!${MEMORY_OVERVIEW_ROUTE}/${snapshotSubpage(upid, snap)}/java/${viewPath}`,

  javaObject: (upid: number, snap: SnapshotSelection, id: number): string =>
    `#!${MEMORY_OVERVIEW_ROUTE}/${snapshotSubpage(upid, snap)}/${javaObjectViewPath(id)}`,

  javaFlamegraphObjects: (
    upid: number,
    snap: SnapshotSelection,
    pathHashes: string,
    isDominator: boolean,
  ): string =>
    `#!${MEMORY_OVERVIEW_ROUTE}/${snapshotSubpage(upid, snap)}/${javaFlamegraphObjectsViewPath(pathHashes, isDominator)}`,

  javaClassObjects: (
    upid: number,
    snap: SnapshotSelection,
    cls: string,
  ): string =>
    memoryOverviewHref.java(upid, snap, {
      view: 'objects',
      params: {cls},
    }),

  javaBitmaps: (
    upid: number,
    snap: SnapshotSelection,
    params: {readonly filterKey?: string} = {},
  ): string =>
    memoryOverviewHref.java(upid, snap, {
      view: 'bitmaps',
      params,
    }),

  nativeView: (
    upid: number,
    snap: SnapshotSelection,
    viewPath: NativeViewPath,
  ): string =>
    `#!${MEMORY_OVERVIEW_ROUTE}/${snapshotSubpage(upid, snap)}/native/${viewPath}`,

  javaStrings: (
    upid: number,
    snap: SnapshotSelection,
    params: {readonly q?: string} = {},
  ): string =>
    memoryOverviewHref.java(upid, snap, {
      view: 'strings',
      params,
    }),

  javaArrays: (
    upid: number,
    snap: SnapshotSelection,
    params: {readonly arrayHash?: string} = {},
  ): string =>
    memoryOverviewHref.java(upid, snap, {
      view: 'arrays',
      params,
    }),
};

// Peels the leading `upid/<upid>` segment off a `/memory/<subpage>` path once
// so downstream components work with a typed `number`.
export function parseLeadingUpid(
  subpage: string | undefined,
): number | undefined {
  if (subpage === undefined) return undefined;
  const segments = subpage.split('/').filter((s) => s !== '');
  if (segments[0] !== 'upid' || segments[1] === undefined) return undefined;
  const second = segments[1];
  const delim = second.indexOf(MEMORY_OVERVIEW_PARAMS_DELIMITER);
  const rawUpid = delim === -1 ? second : second.slice(0, delim);
  return parseUpid(rawUpid);
}

// Peels the `snapshot/<snap>` segment off
// `upid/<upid>/snapshot/<snap>[/<view...>]`.
export function parseLeadingSnap(
  subpage: string | undefined,
): SnapshotSelection | undefined {
  if (subpage === undefined) return undefined;
  const segments = subpage.split('/').filter((s) => s !== '');
  if (
    segments[0] !== 'upid' ||
    segments[2] !== 'snapshot' ||
    segments[3] === undefined
  ) {
    return undefined;
  }
  const fourth = segments[3];
  const delim = fourth.indexOf(MEMORY_OVERVIEW_PARAMS_DELIMITER);
  const rawSnap = delim === -1 ? fourth : fourth.slice(0, delim);
  return parseSnapshotSelection(rawSnap);
}

// Returns the view subpage after `upid/<upid>/snapshot/<snap>` (e.g. `''` for
// Summary, `';default_callout=1'` for Summary with inline params on `:snap`,
// `'smaps'`, `'java/objects;class=Foo'`).
export function extractViewSubpage(subpage: string): string {
  const segments = subpage.split('/').filter((s) => s !== '');
  if (
    segments.length < 4 ||
    segments[0] !== 'upid' ||
    segments[2] !== 'snapshot'
  ) {
    return '';
  }
  if (segments.length === 4) {
    const fourth = segments[3]!;
    const delim = fourth.indexOf(MEMORY_OVERVIEW_PARAMS_DELIMITER);
    return delim === -1 ? '' : fourth.slice(delim);
  }
  return segments.slice(4).join('/');
}

export interface MemoryOverviewRouteMatch extends RouteMatch {
  readonly upid: number;
  readonly snap?: SnapshotSelection;
}

export function matchMemoryOverviewSubpage(
  subpage: string | undefined,
): MemoryOverviewRouteMatch | undefined {
  if (subpage === undefined) return undefined;
  const trimmed = subpage.replace(/^\/+|\/+$/g, '');
  if (trimmed === '') return undefined;
  const match = matchRoute(
    `memory/${trimmed}`,
    MEMORY_OVERVIEW_PATTERNS,
    MEMORY_OVERVIEW_PARAMS_DELIMITER,
  );
  if (match === undefined) return undefined;
  const upid = parseUpid(match.params.upid);
  if (upid === undefined) return undefined;

  let snap: SnapshotSelection | undefined;
  if (match.params.snap !== undefined) {
    snap = parseSnapshotSelection(match.params.snap);
    if (snap === undefined) return undefined;
  }

  if (
    match.pattern === MEMORY_ROUTES.javaObject &&
    parseHexOrDecId(match.params.id) === undefined
  ) {
    return undefined;
  }

  if (
    match.pattern === MEMORY_ROUTES.javaFlamegraphObjects &&
    (parseDominatorFlag(match.params.dom) === undefined ||
      normalizePathHashes(match.params.hashes) === undefined)
  ) {
    return undefined;
  }

  return {...match, upid, snap};
}

export function extractHeapDynamicTab(
  match: RouteMatch,
): HeapDynamicTab | undefined {
  if (match.pattern === MEMORY_ROUTES.javaObject) {
    const id = parseHexOrDecId(match.params.id);
    return id !== undefined ? {kind: 'object', id} : undefined;
  }
  if (match.pattern === MEMORY_ROUTES.javaFlamegraphObjects) {
    const isDominator = parseDominatorFlag(match.params.dom);
    const pathHashes = normalizePathHashes(match.params.hashes);
    if (isDominator === undefined || pathHashes === undefined) {
      return undefined;
    }
    return {
      kind: 'flamegraph-objects',
      pathHashes,
      isDominator,
    };
  }
  return undefined;
}

export interface RetargetSnapshotOpts {
  readonly match: RouteMatch | undefined;
  readonly upid: number;
  readonly nextSnap: SnapshotSelection;
  readonly preserveDynamicTab: boolean;
  readonly defaultHeapView: DefaultNavView;
}

// Computes the subpage (without leading slash) when changing the active
// snapshot/baseline on the same process. Preserves the active view (and
// dynamic Java tab when `preserveDynamicTab` is true, i.e. the resolved Java
// dump did not change).
export function retargetSubpageForSnapshot(opts: RetargetSnapshotOpts): string {
  const {match, upid, nextSnap, preserveDynamicTab, defaultHeapView} = opts;
  const prefix = snapshotSubpage(upid, nextSnap);
  if (
    match === undefined ||
    match.pattern === MEMORY_ROUTES.upidOnly ||
    match.pattern === MEMORY_ROUTES.summary
  ) {
    return prefix;
  }
  if (match.pattern === MEMORY_ROUTES.smaps) {
    return `${prefix}/smaps`;
  }
  if (match.pattern.startsWith(SMAPS_ROUTE_PREFIX)) {
    return `${prefix}/smaps/${match.pattern.slice(SMAPS_ROUTE_PREFIX.length)}`;
  }
  if (match.pattern === MEMORY_ROUTES.javaDefault) {
    return `${prefix}/java/${defaultHeapView}`;
  }
  if (match.pattern === MEMORY_ROUTES.javaObject) {
    if (preserveDynamicTab) {
      const id = parseHexOrDecId(match.params.id);
      if (id !== undefined) {
        return `${prefix}/${javaObjectViewPath(id)}`;
      }
    }
    return `${prefix}/java/${defaultHeapView}`;
  }
  if (match.pattern === MEMORY_ROUTES.javaFlamegraphObjects) {
    if (preserveDynamicTab) {
      const isDom = parseDominatorFlag(match.params.dom);
      const hashes = normalizePathHashes(match.params.hashes);
      if (isDom !== undefined && hashes !== undefined) {
        return `${prefix}/${javaFlamegraphObjectsViewPath(hashes, isDom)}`;
      }
    }
    return `${prefix}/java/${defaultHeapView}`;
  }
  if (match.pattern.startsWith(JAVA_ROUTE_PREFIX)) {
    return `${prefix}/java/${match.pattern.slice(JAVA_ROUTE_PREFIX.length)}`;
  }
  if (match.pattern === MEMORY_ROUTES.nativeDefault) {
    return `${prefix}/native/flamegraph`;
  }
  if (match.pattern.startsWith(NATIVE_ROUTE_PREFIX)) {
    return `${prefix}/native/${match.pattern.slice(NATIVE_ROUTE_PREFIX.length)}`;
  }
  return prefix;
}

export interface RetargetSubpageOpts {
  readonly match: RouteMatch | undefined;
  readonly newUpid: number;
  readonly targetSnap: SnapshotSelection | undefined;
  readonly targetHasSmaps: boolean;
  readonly targetHasJava: boolean;
  readonly targetHasNative: boolean;
  readonly defaultHeapView: DefaultNavView;
}

// Computes the subpage (without leading slash) to navigate to when switching
// processes from the process picker. Preserves static tabs when supported by
// the new process, strips one-shot filter params, and resets dynamic tabs.
export function retargetSubpageForProcess(opts: RetargetSubpageOpts): string {
  const {
    match,
    newUpid,
    targetSnap,
    targetHasSmaps,
    targetHasJava,
    targetHasNative,
    defaultHeapView,
  } = opts;
  if (targetSnap === undefined) {
    return upidSubpage(newUpid);
  }
  const prefix = snapshotSubpage(newUpid, targetSnap);
  if (
    match === undefined ||
    match.pattern === MEMORY_ROUTES.upidOnly ||
    match.pattern === MEMORY_ROUTES.summary
  ) {
    return prefix;
  }
  if (isSmapsRoute(match.pattern)) {
    if (!targetHasSmaps) {
      return prefix;
    }
    if (match.pattern === MEMORY_ROUTES.smaps) {
      return `${prefix}/smaps`;
    }
    return `${prefix}/smaps/${match.pattern.slice(SMAPS_ROUTE_PREFIX.length)}`;
  }
  if (isNativeRoute(match.pattern)) {
    if (!targetHasNative) {
      return prefix;
    }
    if (match.pattern === MEMORY_ROUTES.nativeDefault) {
      return `${prefix}/native/flamegraph`;
    }
    return `${prefix}/native/${match.pattern.slice(NATIVE_ROUTE_PREFIX.length)}`;
  }
  if (!targetHasJava) {
    return prefix;
  }
  if (
    match.pattern === MEMORY_ROUTES.javaDefault ||
    match.pattern === MEMORY_ROUTES.javaObject ||
    match.pattern === MEMORY_ROUTES.javaFlamegraphObjects
  ) {
    return `${prefix}/java/${defaultHeapView}`;
  }
  if (match.pattern.startsWith(JAVA_ROUTE_PREFIX)) {
    return `${prefix}/java/${match.pattern.slice(JAVA_ROUTE_PREFIX.length)}`;
  }
  return prefix;
}
