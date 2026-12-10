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

import {AsyncMemo} from '../../../base/async_memo';
import type {Engine} from '../../../trace_processor/engine';
import type {Storage, Trace} from '../../../public/trace';
import type {Setting} from '../../../public/settings';
import {NUM} from '../../../trace_processor/query_result';

import {
  flamegraphObjectsPreamble,
  flamegraphQuery,
} from './views/flamegraph_objects_view';
import * as queries from './queries';
import type {HeapDump} from './types';
import {
  type DefaultNavView,
  type HeapDynamicTab,
  type NavState,
  type NavView,
  normalizePathHashes,
  replaceHashPath,
  stripMatrixParamFromHash,
} from './nav_state';
import type {TreeExplorerState} from '../../../widgets/tree_explorer';
import type {HdeState} from './persisted_state';
import {
  METRIC_DOMINATED_OBJECT_SIZE,
  METRIC_OBJECT_SIZE,
} from './views/flamegraph_view';
import type {time} from '../../../base/time';
import {fmtHex} from './format';
import {memoryOverviewHref} from '../views/landing_page/memory_overview_route';
import type {SnapshotSelection} from '../views/landing_page/snapshot_clusters';

const NO_CLASSES: ReadonlySet<string> = new Set();

interface FlamegraphSelection {
  readonly pathHashes: string;
  readonly isDominator: boolean;
  readonly upid: number;
  readonly ts: time;
  readonly snapSelection: SnapshotSelection;
}

// A flamegraph drill-down tab: identity plus the title's object count (null
// until fetched).
export interface FlamegraphTabView {
  readonly pathHashes: string;
  readonly isDominator: boolean;
  readonly count: number | null;
}

// Count-cache key for a flamegraph tab.
function countKey(
  upid: number,
  ts: time,
  pathHashes: string,
  isDominator: boolean,
): string {
  return `${upid}:${ts}:${isDominator ? 'd' : 'n'}:${pathHashes}`;
}

function dumpKey(upid: number, ts: time): string {
  return `${upid}:${ts}`;
}

const INSTANCE_LABEL_MAX = 30;

function truncateInstanceLabel(label: string): string {
  return label.length > INSTANCE_LABEL_MAX
    ? label.slice(0, INSTANCE_LABEL_MAX) + '…'
    : label;
}

// Persistent explorer panel state (flamegraph/callstack filters and pivots)
// lives in `storage`, which core serializes into permalinks. Navigation
// (process, snapshot cluster selection, active view, dynamic object /
// flamegraph-objects targets) lives in `/memory/upid/<upid>/snapshot/<snap>/java/...`.
// Ephemeral trace-derived and per-session UI state (dumps list, open dynamic
// sidebar tabs and their fetched object counts) lives in memory here.
export class HeapDumpExplorerSession {
  private _dumps: ReadonlyArray<HeapDump> = [];
  private _lastDumpKey: string | undefined;
  private readonly _flamegraphTabs = new Map<
    string,
    Array<{readonly pathHashes: string; readonly isDominator: boolean}>
  >();
  private readonly _instanceTabs = new Map<
    string,
    Array<{readonly objId: number; readonly label: string}>
  >();
  private readonly _counts = new Map<string, number>();
  private readonly mergedClassesMemo = new AsyncMemo<ReadonlySet<string>>();

  // Whether the trace has HPROF field values (heap_graph_primitive). Loaded
  // with the dumps.
  hasFieldValues = false;

  constructor(
    readonly trace: Trace,
    readonly engine: Engine,
    readonly defaultFlamegraph: Setting<boolean>,
    private readonly storage: Storage<HdeState>,
  ) {
    trace.trash.defer(() => this.mergedClassesMemo.dispose());
  }

  getPotentiallyMergedClasses(dump: HeapDump): ReadonlySet<string> {
    return (
      this.mergedClassesMemo.use({
        key: {upid: dump.upid, ts: dump.ts},
        compute: () => queries.getPotentiallyMergedClasses(this.engine, dump),
      }).data ?? NO_CLASSES
    );
  }

  private edit(
    fn: (draft: {-readonly [K in keyof HdeState]: HdeState[K]}) => void,
  ): void {
    const next: {-readonly [K in keyof HdeState]: HdeState[K]} = {
      ...this.storage.get(),
    };
    fn(next);
    this.storage.set(next);
  }

  get defaultView(): DefaultNavView {
    return this.defaultFlamegraph.get() ? 'flamegraph' : 'overview';
  }

  get dumps(): ReadonlyArray<HeapDump> {
    return this._dumps;
  }

  dumpFor(upid: number, ts: time): HeapDump | undefined {
    return this._dumps.find((d) => d.upid === upid && d.ts === ts);
  }

  async loadDumps(): Promise<void> {
    this._dumps = await queries.loadDumpsList(this.engine);
    this.hasFieldValues = await queries.hasFieldValues(this.engine);
  }

  navigate(
    upid: number,
    snap: SnapshotSelection,
    view: NavView,
    params: Record<string, unknown> = {},
  ): void {
    this.trace.navigate(
      memoryOverviewHref.java(upid, snap, {view, params} as NavState),
    );
  }

  // Updates the current URL in place for URL-backed view state (e.g. search
  // filters) without pushing browser history entries or firing hashchange,
  // while preserving `?` route args such as `local_cache_key`.
  replaceNavState(
    upid: number,
    snap: SnapshotSelection,
    state: NavState,
  ): void {
    const currentHash = location.hash;
    const nextHash = replaceHashPath(
      currentHash,
      memoryOverviewHref.java(upid, snap, state),
    );
    if (nextHash !== currentHash) {
      history.replaceState(null, '', nextHash);
    }
  }

  // Records an object tab (with its human-readable label) before the browser
  // follows an object link's href natively.
  recordInstanceTab(
    upid: number,
    ts: time,
    objId: number,
    label?: string,
  ): void {
    this.openInstanceTab(upid, ts, objId, label);
  }

  clearNavParam(key: string): void {
    // A consumed nav param becomes a one-shot grid filter, so drop it from the
    // URL without pushing a browser history entry or firing hashchange.
    // Otherwise it re-applies on the next redraw and clobbers the user's later
    // manual filter edits.
    const currentHash = location.hash;
    const nextHash = stripMatrixParamFromHash(currentHash, key);
    if (nextHash !== currentHash) {
      history.replaceState(null, '', nextHash);
    }
  }

  // Syncs session state for the active Java dump `(upid, ts)` and any dynamic
  // tab named by the URL. Resets persisted flamegraph/callstack panel state
  // when switching between dumps so dump-specific pivots do not leak. Returns
  // true if state changed.
  syncFromRoute(
    upid: number,
    ts: time | undefined,
    dynamicTab?: HeapDynamicTab,
  ): boolean {
    if (ts === undefined || this.dumpFor(upid, ts) === undefined) {
      return false;
    }
    let changed = false;
    const key = dumpKey(upid, ts);
    if (this._lastDumpKey !== undefined && this._lastDumpKey !== key) {
      const cur = this.storage.get();
      if (
        cur.flamegraphPanelState !== undefined ||
        cur.callstackPanelState !== undefined
      ) {
        this.edit((s) => {
          s.flamegraphPanelState = undefined;
          s.callstackPanelState = undefined;
        });
        changed = true;
      }
    }
    this._lastDumpKey = key;

    if (dynamicTab === undefined) return changed;
    if (dynamicTab.kind === 'object') {
      return this.openInstanceTab(upid, ts, dynamicTab.id) || changed;
    }
    return (
      this.openFlamegraphTab(
        upid,
        ts,
        dynamicTab.pathHashes,
        dynamicTab.isDominator,
      ) || changed
    );
  }

  flamegraphTabsForDump(
    upid: number,
    ts: time,
  ): ReadonlyArray<FlamegraphTabView> {
    const tabs = this._flamegraphTabs.get(dumpKey(upid, ts)) ?? [];
    return tabs.map((t) => ({
      pathHashes: t.pathHashes,
      isDominator: t.isDominator,
      count:
        this._counts.get(countKey(upid, ts, t.pathHashes, t.isDominator)) ??
        null,
    }));
  }

  openFlamegraph(sel: FlamegraphSelection): void {
    const normalized = normalizePathHashes(sel.pathHashes);
    if (normalized === undefined) return;
    this.openFlamegraphTab(sel.upid, sel.ts, normalized, sel.isDominator);
    this.navigate(sel.upid, sel.snapSelection, 'flamegraph-objects', {
      pathHashes: normalized,
      isDominator: sel.isDominator,
    });
  }

  private openFlamegraphTab(
    upid: number,
    ts: time,
    pathHashes: string,
    isDominator: boolean,
  ): boolean {
    if (this.dumpFor(upid, ts) === undefined) return false;
    const normalized = normalizePathHashes(pathHashes);
    if (normalized === undefined) return false;
    const key = dumpKey(upid, ts);
    const tabs = this._flamegraphTabs.get(key) ?? [];
    if (
      tabs.some(
        (t) => t.pathHashes === normalized && t.isDominator === isDominator,
      )
    ) {
      return false;
    }
    this._flamegraphTabs.set(key, [
      ...tabs,
      {pathHashes: normalized, isDominator},
    ]);
    this.loadCount(upid, ts, normalized, isDominator);
    return true;
  }

  closeFlamegraph(
    upid: number,
    ts: time,
    snap: SnapshotSelection,
    isActive: boolean,
    pathHashes: string,
    isDominator: boolean,
  ): void {
    const key = dumpKey(upid, ts);
    const tabs = this._flamegraphTabs.get(key);
    if (tabs !== undefined) {
      const remaining = tabs.filter(
        (t) => !(t.pathHashes === pathHashes && t.isDominator === isDominator),
      );
      if (remaining.length > 0) {
        this._flamegraphTabs.set(key, remaining);
      } else {
        this._flamegraphTabs.delete(key);
      }
    }
    if (isActive) {
      this.navigate(upid, snap, this.defaultView);
    }
  }

  // Fetches the title's object count for one flamegraph tab. No-op if cached.
  private loadCount(
    upid: number,
    ts: time,
    pathHashes: string,
    isDominator: boolean,
  ): void {
    const key = countKey(upid, ts, pathHashes, isDominator);
    if (this._counts.has(key)) return;
    const q = flamegraphQuery(pathHashes, isDominator);
    if (q === undefined) return;
    const preamble = flamegraphObjectsPreamble(isDominator);
    this.engine
      .query(`${preamble}; SELECT COUNT(*) AS c FROM (${q})`)
      .then((r) => {
        this._counts.set(key, r.firstRow({c: NUM}).c);
      })
      .catch(console.error);
  }

  instanceTabsForDump(
    upid: number,
    ts: time,
  ): ReadonlyArray<{readonly objId: number; readonly label: string}> {
    return this._instanceTabs.get(dumpKey(upid, ts)) ?? [];
  }

  private openInstanceTab(
    upid: number,
    ts: time,
    objId: number,
    label?: string,
  ): boolean {
    if (!Number.isSafeInteger(objId) || objId < 0) return false;
    if (this.dumpFor(upid, ts) === undefined) return false;
    const key = dumpKey(upid, ts);
    const tabs = this._instanceTabs.get(key) ?? [];
    const fallbackLabel = `Object ${fmtHex(objId)}`;
    const nextLabel =
      label !== undefined ? truncateInstanceLabel(label) : fallbackLabel;
    const existingIdx = tabs.findIndex((t) => t.objId === objId);
    if (existingIdx !== -1) {
      const existing = tabs[existingIdx]!;
      if (
        label !== undefined &&
        existing.label === fallbackLabel &&
        nextLabel !== existing.label
      ) {
        const updated = [...tabs];
        updated[existingIdx] = {objId, label: nextLabel};
        this._instanceTabs.set(key, updated);
        return true;
      }
      return false;
    }
    this._instanceTabs.set(key, [...tabs, {objId, label: nextLabel}]);
    return true;
  }

  closeInstanceTab(
    upid: number,
    ts: time,
    snap: SnapshotSelection,
    isActive: boolean,
    objId: number,
  ): void {
    const key = dumpKey(upid, ts);
    const tabs = this._instanceTabs.get(key);
    if (tabs !== undefined) {
      const remaining = tabs.filter((t) => t.objId !== objId);
      if (remaining.length > 0) {
        this._instanceTabs.set(key, remaining);
      } else {
        this._instanceTabs.delete(key);
      }
    }
    if (isActive) {
      this.navigate(upid, snap, this.defaultView);
    }
  }

  get flamegraphPanelState(): TreeExplorerState | undefined {
    return this.storage.get().flamegraphPanelState;
  }

  setFlamegraphPanelState(state: TreeExplorerState): void {
    this.edit((s) => {
      s.flamegraphPanelState = state;
    });
  }

  get callstackPanelState(): TreeExplorerState | undefined {
    return this.storage.get().callstackPanelState;
  }

  setCallstackPanelState(state: TreeExplorerState): void {
    this.edit((s) => {
      s.callstackPanelState = state;
    });
  }

  // Open the flamegraph pivoted at `pathHash`. The metric matches the tree the
  // hash came from. The chip shows `<label> (this instance)` since the raw hash
  // regex is unreadable.
  openFlamegraphPivotedAt(
    upid: number,
    snap: SnapshotSelection,
    pathHash: string,
    label: string,
    isDominator: boolean,
  ): void {
    this.setFlamegraphPanelState({
      selectedMetricId: isDominator
        ? METRIC_DOMINATED_OBJECT_SIZE
        : METRIC_OBJECT_SIZE,
      addedMetricIds: [],
      displayMode: 'flamegraph',
      filters: [],
      view: {
        kind: 'PIVOT',
        pivot: `/^${pathHash}$/`,
        displayLabel: `${label} (this instance)`,
      },
    });
    this.navigate(upid, snap, 'flamegraph');
  }
}
