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

// Aligned Capture-Column Memory Timeline ("Capture Rail"): full-width,
// explicitly labeled multi-lane dump selector with beat detection grouping
// temporally aligned Smaps, Java Heap, and Native samples into clickable
// capture columns (#1, #2, ...) plus a permanent right-hand Selection &
// Stepper Dock. Click a capture column to snap all tracks together, click
// elsewhere to pin nearest per track, or drag to brush a [base → sel] Δ range.

import m from 'mithril';
import {assertUnreachable} from '../../../../base/assert';
import {AsyncMemo} from '../../../../base/async_memo';
import {classNames} from '../../../../base/classnames';
import {Time, type time} from '../../../../base/time';
import type {Trace} from '../../../../public/trace';
import {LONG, NUM, STR} from '../../../../trace_processor/query_result';
import {Button, ButtonVariant} from '../../../../widgets/button';
import {Spinner} from '../../../../widgets/spinner';
import type {HeapDump} from './java_heap/types';
import {formatBytes, formatDelta} from './mem_format';
import type {MainPaneKey} from './memory_route';
import {
  type MemSelection,
  nearestByTs,
  selectedBaseTs,
  selectedJavaTs,
  selectedNativeTs,
  selectedSmapsTs,
} from './selection';
import {SMAPS_CATEGORY_CASE_SQL} from './smaps_categories';
import './memory_timeline_hero.scss';

export interface SmapsSnap {
  readonly ts: time;
  readonly total: number;
  readonly byCategory: ReadonlyMap<string, number>;
}

export interface NativeSnap {
  readonly ts: time;
  readonly deltaBytes: number;
}

export interface RssPoint {
  readonly ts: time;
  readonly totalRssSwap: number;
  readonly anonSwap?: number;
  readonly fileBytes?: number;
  readonly swapBytes?: number;
}

export interface HeroTimelineData {
  readonly smaps: ReadonlyArray<SmapsSnap>;
  readonly nativeSnaps: ReadonlyArray<NativeSnap>;
  readonly javaHeapBytesByTs: ReadonlyMap<bigint, number>;
  readonly rssPoints: ReadonlyArray<RssPoint>;
  readonly rssPlotPoints: ReadonlyArray<RssPoint>;
  readonly rssMaxBytes: number;
}

export interface CaptureColumn {
  // 1-based capture column index (#1, #2, ...).
  readonly index: number;
  // Representative midpoint timestamp for the aligned capture moment.
  readonly ts: time;
  // Earliest and latest event timestamps grouped into this column.
  readonly minTs: time;
  readonly maxTs: time;
  readonly smaps?: SmapsSnap;
  readonly java?: HeapDump;
  readonly native?: NativeSnap;
  // Distinct tracks present in this column (1, 2, or 3).
  readonly trackCount: number;
}

type SampleLaneKind = 'smaps' | 'java' | 'native';

type CaptureEvent =
  | {readonly track: 'smaps'; readonly ts: time; readonly item: SmapsSnap}
  | {readonly track: 'java'; readonly ts: time; readonly item: HeapDump}
  | {readonly track: 'native'; readonly ts: time; readonly item: NativeSnap};

const TRACK_ORDER: Record<SampleLaneKind, number> = {
  smaps: 0,
  java: 1,
  native: 2,
};

// Groups temporally aligned events across Smaps, Java, and Native into capture
// columns ("beats"). Anchors each cluster to its earliest timestamp and allows
// at most one event per track per column so dense periodic streams (e.g. 1Hz
// heapprofd) never chain into a single mega-column.
export function buildCaptureColumns(
  smaps: ReadonlyArray<SmapsSnap>,
  procDumps: ReadonlyArray<HeapDump>,
  nativeSnaps: ReadonlyArray<NativeSnap>,
  spanNs: number,
): ReadonlyArray<CaptureColumn> {
  const events: CaptureEvent[] = [];
  for (const s of smaps) events.push({track: 'smaps', ts: s.ts, item: s});
  for (const d of procDumps) events.push({track: 'java', ts: d.ts, item: d});
  for (const n of nativeSnaps) {
    events.push({track: 'native', ts: n.ts, item: n});
  }
  if (events.length === 0) return [];

  events.sort((a, b) => {
    if (a.ts < b.ts) return -1;
    if (a.ts > b.ts) return 1;
    return TRACK_ORDER[a.track] - TRACK_ORDER[b.track];
  });

  const toleranceNs = BigInt(Math.round(Math.max(1.5e9, spanNs * 0.025)));

  interface MutableCluster {
    minTs: time;
    maxTs: time;
    smaps?: SmapsSnap;
    java?: HeapDump;
    native?: NativeSnap;
  }

  const clusters: MutableCluster[] = [];
  let cur: MutableCluster | undefined;

  const canMerge = (cluster: MutableCluster, ev: CaptureEvent): boolean => {
    if (ev.ts - cluster.minTs > toleranceNs) return false;
    switch (ev.track) {
      case 'smaps':
        return cluster.smaps === undefined;
      case 'java':
        return cluster.java === undefined;
      case 'native':
        return cluster.native === undefined;
      default:
        assertUnreachable(ev);
    }
  };

  const assignEvent = (cluster: MutableCluster, ev: CaptureEvent): void => {
    switch (ev.track) {
      case 'smaps':
        cluster.smaps = ev.item;
        break;
      case 'java':
        cluster.java = ev.item;
        break;
      case 'native':
        cluster.native = ev.item;
        break;
      default:
        assertUnreachable(ev);
    }
    if (ev.ts > cluster.maxTs) {
      cluster.maxTs = ev.ts;
    }
  };

  for (const ev of events) {
    if (cur !== undefined && canMerge(cur, ev)) {
      assignEvent(cur, ev);
    } else {
      cur = {minTs: ev.ts, maxTs: ev.ts};
      assignEvent(cur, ev);
      clusters.push(cur);
    }
  }

  return clusters.map((c, idx) => {
    const midTs = Time.fromRaw(c.minTs + (c.maxTs - c.minTs) / 2n);
    const trackCount =
      (c.smaps !== undefined ? 1 : 0) +
      (c.java !== undefined ? 1 : 0) +
      (c.native !== undefined ? 1 : 0);
    return {
      index: idx + 1,
      ts: midTs,
      minTs: c.minTs,
      maxTs: c.maxTs,
      ...(c.smaps !== undefined ? {smaps: c.smaps} : {}),
      ...(c.java !== undefined ? {java: c.java} : {}),
      ...(c.native !== undefined ? {native: c.native} : {}),
      trackCount,
    };
  });
}

function absDiffBigint(a: bigint, b: bigint): bigint {
  return a >= b ? a - b : b - a;
}

// Resolves which capture column index (0-based) corresponds to the current
// selection, or -1 if `columns` is empty.
export function findActiveCaptureColumnIndex(
  columns: ReadonlyArray<CaptureColumn>,
  selection: MemSelection | undefined,
  activeDump?: HeapDump,
): number {
  if (columns.length === 0) return -1;
  if (selection === undefined) return columns.length - 1;

  if (selection.kind === 'single') {
    const sel = selection.sel;
    let bestIdx = -1;
    let bestScore = 0;
    let bestTracks = 0;
    for (const [i, col] of columns.entries()) {
      let score = 0;
      if (sel.smaps !== undefined && col.smaps?.ts === sel.smaps) score++;
      if (sel.java !== undefined && col.java?.ts === sel.java) score++;
      if (sel.native !== undefined && col.native?.ts === sel.native) score++;
      if (
        score > bestScore ||
        (score > 0 && score === bestScore && col.trackCount > bestTracks)
      ) {
        bestScore = score;
        bestTracks = col.trackCount;
        bestIdx = i;
      }
    }
    if (bestIdx >= 0) return bestIdx;
    const fallbackTs = sel.smaps ?? sel.java ?? sel.native ?? activeDump?.ts;
    if (fallbackTs === undefined) return columns.length - 1;
    const nearest = nearestByTs(columns, fallbackTs);
    return nearest !== undefined ? nearest.index - 1 : columns.length - 1;
  }

  const nearest = nearestByTs(columns, selection.sel);
  return nearest !== undefined ? nearest.index - 1 : columns.length - 1;
}

const MAX_RSS_BUCKETS = 360;

// Preserves every spike and trough while capping SVG path vertices on dense
// ftrace rss_stat counter streams.
function downsampleRssPoints(
  points: ReadonlyArray<RssPoint>,
): ReadonlyArray<RssPoint> {
  if (points.length <= MAX_RSS_BUCKETS * 2) return points;
  const first = points[0];
  const last = points[points.length - 1];
  if (first === undefined || last === undefined) return points;

  const span = Number(last.ts - first.ts);
  if (span <= 0) return [first, last];

  const out: RssPoint[] = [first];
  let bucketIdx = -1;
  let minPt: RssPoint | undefined;
  let maxPt: RssPoint | undefined;

  const flush = () => {
    if (minPt === undefined || maxPt === undefined) return;
    if (minPt === maxPt) {
      out.push(minPt);
    } else if (minPt.ts <= maxPt.ts) {
      out.push(minPt, maxPt);
    } else {
      out.push(maxPt, minPt);
    }
    minPt = undefined;
    maxPt = undefined;
  };

  for (let i = 1; i < points.length - 1; i++) {
    const pt = points[i];
    if (pt === undefined) continue;
    const b = Math.min(
      MAX_RSS_BUCKETS - 1,
      Math.floor((Number(pt.ts - first.ts) / span) * MAX_RSS_BUCKETS),
    );
    if (b !== bucketIdx) {
      flush();
      bucketIdx = b;
      minPt = pt;
      maxPt = pt;
    } else {
      if (minPt === undefined || pt.totalRssSwap < minPt.totalRssSwap) {
        minPt = pt;
      }
      if (maxPt === undefined || pt.totalRssSwap > maxPt.totalRssSwap) {
        maxPt = pt;
      }
    }
  }
  flush();
  out.push(last);
  return out;
}

// Binary search for the latest step-counter point at or before `ts`.
export function rssPointAtTs(
  points: ReadonlyArray<RssPoint>,
  ts: time,
): RssPoint | undefined {
  if (points.length === 0) return undefined;
  const first = points[0];
  if (first === undefined || ts < first.ts) return undefined;
  let lo = 0;
  let hi = points.length - 1;
  while (lo < hi) {
    const mid = (lo + hi + 1) >> 1;
    const pt = points[mid];
    if (pt !== undefined && pt.ts <= ts) {
      lo = mid;
    } else {
      hi = mid - 1;
    }
  }
  return points[lo];
}

async function loadRssCounterSeries(
  trace: Trace,
  upid: number,
): Promise<{
  readonly rssPoints: ReadonlyArray<RssPoint>;
  readonly rssPlotPoints: ReadonlyArray<RssPoint>;
  readonly rssMaxBytes: number;
}> {
  const rssPoints: RssPoint[] = [];
  let rssMaxBytes = 0;

  try {
    const res = await trace.engine.query(`
      SELECT
        c.ts AS ts,
        t.name AS name,
        CAST(c.value AS INT) AS val
      FROM counter c
      JOIN process_counter_track t ON c.track_id = t.id
      WHERE t.upid = ${upid}
        AND t.name IN (
          'mem.rss.anon',
          'mem.rss.file',
          'mem.rss.shmem',
          'mem.swap',
          'mem.rss'
        )
      ORDER BY c.ts ASC
    `);

    let anon: number | undefined;
    let file: number | undefined;
    let shmem: number | undefined;
    let swap: number | undefined;
    let totalRss: number | undefined;
    let curTs: bigint | undefined;

    const emit = (tsRaw: bigint) => {
      const hasSplit =
        anon !== undefined || file !== undefined || shmem !== undefined;
      const rss = hasSplit
        ? (anon ?? 0) + (file ?? 0) + (shmem ?? 0)
        : (totalRss ?? 0);
      const swapBytes = swap !== undefined ? Math.max(0, swap) : undefined;
      const totalRssSwap = Math.max(0, rss + (swapBytes ?? 0));
      const anonSwap =
        anon !== undefined ? Math.max(0, anon + (swapBytes ?? 0)) : undefined;
      const fileBytes = file !== undefined ? Math.max(0, file) : undefined;
      if (totalRssSwap > rssMaxBytes) rssMaxBytes = totalRssSwap;
      const prev = rssPoints[rssPoints.length - 1];
      if (
        prev !== undefined &&
        prev.totalRssSwap === totalRssSwap &&
        prev.anonSwap === anonSwap &&
        prev.fileBytes === fileBytes &&
        prev.swapBytes === swapBytes
      ) {
        return;
      }
      rssPoints.push({
        ts: Time.fromRaw(tsRaw),
        totalRssSwap,
        anonSwap,
        fileBytes,
        swapBytes,
      });
    };

    for (
      const it = res.iter({ts: LONG, name: STR, val: NUM});
      it.valid();
      it.next()
    ) {
      if (curTs !== undefined && it.ts !== curTs) {
        emit(curTs);
      }
      curTs = it.ts;
      const v = Math.max(0, it.val);
      switch (it.name) {
        case 'mem.rss.anon':
          anon = v;
          break;
        case 'mem.rss.file':
          file = v;
          break;
        case 'mem.rss.shmem':
          shmem = v;
          break;
        case 'mem.swap':
          swap = v;
          break;
        case 'mem.rss':
          totalRss = v;
          break;
      }
    }
    if (curTs !== undefined) {
      emit(curTs);
    }
  } catch {
    // Counter tracks absent or unavailable.
  }

  if (rssMaxBytes <= 0) {
    return {
      rssPoints: [],
      rssPlotPoints: [],
      rssMaxBytes: 0,
    };
  }

  return {
    rssPoints,
    rssPlotPoints: downsampleRssPoints(rssPoints),
    rssMaxBytes,
  };
}

export async function loadHeroTimelineData(
  trace: Trace,
  upid: number,
): Promise<HeroTimelineData> {
  // 1. Smaps per-snapshot category breakdown
  const byTs = new Map<
    bigint,
    {ts: time; total: number; byCategory: Map<string, number>}
  >();
  const smapsRes = await trace.engine.query(`
    SELECT
      s.ts AS ts,
      ${SMAPS_CATEGORY_CASE_SQL} AS category,
      CAST(ifnull(SUM(s.rss_kb + s.swap_kb), 0) * 1024 AS INT) AS bytes
    FROM profiler_smaps s
    WHERE s.upid = ${upid}
    GROUP BY s.ts, category
    ORDER BY s.ts ASC
  `);
  for (
    const it = smapsRes.iter({ts: LONG, category: STR, bytes: NUM});
    it.valid();
    it.next()
  ) {
    let snap = byTs.get(it.ts);
    if (snap === undefined) {
      snap = {ts: Time.fromRaw(it.ts), total: 0, byCategory: new Map()};
      byTs.set(it.ts, snap);
    }
    snap.total += it.bytes;
    snap.byCategory.set(
      it.category,
      (snap.byCategory.get(it.category) ?? 0) + it.bytes,
    );
  }
  const smaps: SmapsSnap[] = Array.from(byTs.values());

  // 2. Native heapprofd sample timestamps + per-sample net delta bytes
  const nativeSnaps: NativeSnap[] = [];
  const nativeRes = await trace.engine.query(`
    SELECT
      a.ts AS ts,
      CAST(ifnull(SUM(a.size), 0) AS INT) AS delta_bytes
    FROM heap_profile_allocation a
    WHERE a.upid = ${upid}
    GROUP BY a.ts
    ORDER BY a.ts ASC
  `);
  for (
    const it = nativeRes.iter({ts: LONG, delta_bytes: NUM});
    it.valid();
    it.next()
  ) {
    nativeSnaps.push({ts: Time.fromRaw(it.ts), deltaBytes: it.delta_bytes});
  }

  // 3. Optional Java heap size per dump (for rich tooltips / hover HUD / dock)
  const javaHeapBytesByTs = new Map<bigint, number>();
  try {
    await trace.engine.query(
      'INCLUDE PERFETTO MODULE android.memory.heap_graph.heap_graph_stats;',
    );
    const jRes = await trace.engine.query(`
      SELECT
        s.graph_sample_ts AS ts,
        CAST(
          s.reachable_heap_size + s.reachable_native_alloc_registry_size
          AS INT
        ) AS bytes
      FROM android_heap_graph_stats s
      WHERE s.upid = ${upid}
    `);
    for (const it = jRes.iter({ts: LONG, bytes: NUM}); it.valid(); it.next()) {
      javaHeapBytesByTs.set(it.ts, Math.max(0, it.bytes));
    }
  } catch {
    // Module unavailable or empty — pins still render on the Java lane.
  }

  // 4. Optional process RSS + Swap counter series (drawn above sample lanes)
  const rss = await loadRssCounterSeries(trace, upid);

  return {
    smaps,
    nativeSnaps,
    javaHeapBytesByTs,
    ...rss,
  };
}

export interface MemoryTimelineHeroAttrs {
  readonly trace: Trace;
  readonly upid: number;
  readonly procDumps: ReadonlyArray<HeapDump>;
  readonly activeDump?: HeapDump;
  readonly selection?: MemSelection;
  readonly onSelect: (selection: MemSelection | undefined) => void;
  readonly onSelectDump?: (dump: HeapDump) => void;
  // Active top-level pane: when 'java', the < / > stepper steps directly
  // through Java heap dumps; otherwise it steps through capture columns.
  readonly activePane?: MainPaneKey;
  // Optional pre-loaded timeline data (bypasses SQL queries; used by host page
  // and component fixtures).
  readonly data?: HeroTimelineData;
}

// Geometry constants — kept in exact 1:1 lockstep with memory_timeline_hero.scss
// gutter row heights so every lane label aligns cleanly with its SVG rail.
const PAD_X = 12;
const PILL_BAND_H = 18;
const RSS_BAND_H = 26;
const RSS_INNER_PAD_Y = 3;
const LANE_H = 16;
const SINGLE_LANE_H = 22;
const EMPTY_WELL_H = 44;
const AXIS_H = 14;
const DRAG_THRESHOLD_PX = 6;
const MIN_PILL_SPACING_PX = 28;

type DragMode = 'range' | 'resize-base' | 'resize-sel';

function deltaClass(n: number): string | undefined {
  return classNames(
    n > 0 && 'pf-memtl__delta--pos',
    n < 0 && 'pf-memtl__delta--neg',
  );
}

function buildStepPaths(
  points: ReadonlyArray<{readonly x: number; readonly y: number}>,
  baseY: number,
  fallbackEndX: number,
): {readonly line: string; readonly area: string} {
  if (points.length === 0) return {line: '', area: ''};
  const first = points[0];
  if (first === undefined) return {line: '', area: ''};

  const lineParts: string[] = [`M ${first.x.toFixed(1)} ${first.y.toFixed(1)}`];
  let prevX = first.x;
  for (let i = 1; i < points.length; i++) {
    const pt = points[i];
    if (pt === undefined) continue;
    lineParts.push(`H ${pt.x.toFixed(1)} V ${pt.y.toFixed(1)}`);
    prevX = pt.x;
  }
  const endX =
    points.length === 1 || prevX - first.x < 2
      ? Math.max(prevX, fallbackEndX)
      : prevX;
  if (endX > prevX) {
    lineParts.push(`H ${endX.toFixed(1)}`);
  }
  const line = lineParts.join(' ');
  const area =
    `M ${first.x.toFixed(1)} ${baseY.toFixed(1)} ` +
    `L ${first.x.toFixed(1)} ${first.y.toFixed(1)} ` +
    lineParts.slice(1).join(' ') +
    ` L ${endX.toFixed(1)} ${baseY.toFixed(1)} Z`;
  return {line, area};
}

// Greedily picks which capture columns receive a top index pill (#1, #2, ...)
// without any horizontal collisions, prioritizing active/endpoint columns and
// multi-track aligned beats over dense single-track ticks.
function layoutVisiblePills(
  columns: ReadonlyArray<CaptureColumn>,
  xOfTs: (ts: time) => number,
  minX: number,
  maxX: number,
  priorityIndices: ReadonlySet<number>,
): ReadonlyMap<number, number> {
  if (columns.length === 0) return new Map();

  const rawX = new Map<number, number>();
  for (const col of columns) {
    const clamped = Math.min(maxX, Math.max(minX, xOfTs(col.ts)));
    rawX.set(col.index, clamped);
  }

  const ordered = columns.slice().sort((a, b) => {
    const aPrio = priorityIndices.has(a.index) ? 1 : 0;
    const bPrio = priorityIndices.has(b.index) ? 1 : 0;
    if (aPrio !== bPrio) return bPrio - aPrio;
    if (a.trackCount !== b.trackCount) return b.trackCount - a.trackCount;
    const aMajor = a.java !== undefined || a.smaps !== undefined ? 1 : 0;
    const bMajor = b.java !== undefined || b.smaps !== undefined ? 1 : 0;
    if (aMajor !== bMajor) return bMajor - aMajor;
    return a.index - b.index;
  });

  const accepted = new Map<number, number>();
  const acceptedXs: number[] = [];
  for (const col of ordered) {
    const x = rawX.get(col.index);
    if (x === undefined) continue;
    const collides = acceptedXs.some(
      (ox) => Math.abs(ox - x) < MIN_PILL_SPACING_PX,
    );
    if (!collides) {
      accepted.set(col.index, x);
      acceptedXs.push(x);
    }
  }
  return accepted;
}

export class MemoryTimelineHero implements m.ClassComponent<MemoryTimelineHeroAttrs> {
  private readonly slot = new AsyncMemo<HeroTimelineData>();
  private resizeObserver?: ResizeObserver;
  private observedWrap?: HTMLElement;
  private containerWidth = 560;

  private dragMode?: DragMode;
  private dragAnchorX = 0;
  private dragAnchorTs?: time;
  private dragCurrentX = 0;
  private hoverX?: number;
  private hoverPillColIndex?: number;

  private observeWrap(dom: Element) {
    const wrap = dom.querySelector('.pf-memtl__canvas-wrap');
    if (!(wrap instanceof HTMLElement)) {
      this.resizeObserver?.disconnect();
      this.resizeObserver = undefined;
      this.observedWrap = undefined;
      return;
    }
    if (this.observedWrap === wrap) return;
    this.resizeObserver?.disconnect();
    this.observedWrap = wrap;
    const update = () => {
      const w = Math.max(220, Math.floor(wrap.clientWidth));
      if (w !== this.containerWidth) {
        this.containerWidth = w;
        m.redraw();
      }
    };
    update();
    this.resizeObserver = new ResizeObserver(update);
    this.resizeObserver.observe(wrap);
  }

  oncreate({dom}: m.VnodeDOM<MemoryTimelineHeroAttrs>) {
    this.observeWrap(dom);
  }

  onupdate({dom}: m.VnodeDOM<MemoryTimelineHeroAttrs>) {
    this.observeWrap(dom);
  }

  onremove() {
    this.resizeObserver?.disconnect();
    this.resizeObserver = undefined;
    this.observedWrap = undefined;
    this.slot.dispose();
  }

  view({attrs}: m.Vnode<MemoryTimelineHeroAttrs>): m.Children {
    const {
      trace,
      upid,
      procDumps,
      activeDump,
      selection,
      onSelect,
      onSelectDump,
      activePane,
    } = attrs;

    const data =
      'data' in attrs
        ? attrs.data
        : this.slot.use({
            key: {traceId: trace.traceInfo.uuid, upid},
            compute: () => loadHeroTimelineData(trace, upid),
          }).data;

    if (data === undefined) {
      return m('.pf-memtl.pf-memtl--loading', [
        m(Spinner, {easing: true}),
        m('span', 'Loading memory timeline…'),
      ]);
    }

    const smaps = data.smaps;
    const nativeSnaps = data.nativeSnaps;
    const javaHeapBytesByTs = data.javaHeapBytesByTs;
    const rssPoints = data.rssPoints;
    const rssPlotPoints = data.rssPlotPoints;
    const rssMaxBytes = data.rssMaxBytes;

    const hasRss = rssPlotPoints.length > 0 && rssMaxBytes > 0;
    const hasSmaps = smaps.length > 0;
    const hasJava = procDumps.length > 0;
    const hasNative = nativeSnaps.length > 0;
    const totalSamples = smaps.length + procDumps.length + nativeSnaps.length;

    const activeLanes: SampleLaneKind[] = [];
    if (hasSmaps) activeLanes.push('smaps');
    if (hasJava) activeLanes.push('java');
    if (hasNative) activeLanes.push('native');

    const traceStart = trace.traceInfo.start;
    const traceEnd = trace.traceInfo.end;
    const spanNs = Math.max(1, Number(traceEnd - traceStart));
    const durationS = spanNs / 1e9;

    const columns = buildCaptureColumns(smaps, procDumps, nativeSnaps, spanNs);
    const hasPills = columns.length > 0;

    // Vertical layout coordinates matching SCSS gutter row heights.
    const pillBandH = hasPills ? PILL_BAND_H : 0;
    const wellTop = pillBandH;
    const rssBandH = hasRss ? RSS_BAND_H : 0;
    const rssTop = wellTop;
    const rssBottom = wellTop + rssBandH;
    const stripTop = rssBottom;
    const singleLane = activeLanes.length === 1;
    const laneH = singleLane ? SINGLE_LANE_H : LANE_H;
    const stripH =
      activeLanes.length > 0
        ? activeLanes.length * laneH
        : hasRss
          ? 0
          : EMPTY_WELL_H;
    const wellH = rssBandH + stripH;
    const wellBottom = wellTop + wellH;
    const axisY = wellBottom + 11;
    const svgHeight = wellBottom + AXIS_H;

    const laneY = new Map<SampleLaneKind, number>();
    for (const [idx, lane] of activeLanes.entries()) {
      laneY.set(lane, stripTop + idx * laneH + laneH / 2);
    }
    const smapsY = laneY.get('smaps');
    const javaY = laneY.get('java');
    const nativeY = laneY.get('native');

    const svgW = this.containerWidth;
    const plotW = Math.max(140, svgW - PAD_X * 2);

    const xOfTs = (ts: time): number => {
      const frac = Math.min(1, Math.max(0, Number(ts - traceStart) / spanNs));
      return PAD_X + frac * plotW;
    };

    const tsOfX = (x: number): time => {
      const clamped = Math.min(PAD_X + plotW, Math.max(PAD_X, x));
      const frac = (clamped - PAD_X) / plotW;
      return Time.fromRaw(traceStart + BigInt(Math.round(frac * spanNs)));
    };

    const rssPlotTop = rssTop + RSS_INNER_PAD_Y;
    const rssPlotBottom = rssBottom - RSS_INNER_PAD_Y;
    const rssPlotH = Math.max(1, rssPlotBottom - rssPlotTop);
    const yOfRss = (bytes: number): number => {
      const frac = Math.min(1, Math.max(0, bytes / Math.max(1, rssMaxBytes)));
      return rssPlotBottom - frac * rssPlotH;
    };

    const secOf = (ts: time): string =>
      `${(Number(ts - traceStart) / 1e9).toFixed(1)}s`;

    // Active range or live drag preview coordinates.
    const isDragging = this.dragMode !== undefined;
    const isHandleResize =
      this.dragMode === 'resize-base' || this.dragMode === 'resize-sel';
    const isDragRange =
      isHandleResize ||
      (this.dragMode === 'range' &&
        Math.abs(this.dragCurrentX - this.dragAnchorX) >= DRAG_THRESHOLD_PX);

    let dragBaseTs: time | undefined;
    let dragSelTs: time | undefined;
    if (isDragRange) {
      const tA = this.dragAnchorTs ?? tsOfX(this.dragAnchorX);
      const tB = tsOfX(this.dragCurrentX);
      dragBaseTs = tA <= tB ? tA : tB;
      dragSelTs = tA <= tB ? tB : tA;
    }

    const liveRange =
      isDragRange && dragBaseTs !== undefined && dragSelTs !== undefined
        ? {
            x1: xOfTs(dragBaseTs),
            x2: xOfTs(dragSelTs),
          }
        : selection?.kind === 'range'
          ? {
              x1: Math.min(xOfTs(selection.base), xOfTs(selection.sel)),
              x2: Math.max(xOfTs(selection.base), xOfTs(selection.sel)),
            }
          : undefined;

    const liveBaseTs = isDragRange ? dragBaseTs : selectedBaseTs(selection);
    const liveSelTs = isDragRange
      ? dragSelTs
      : selection?.kind === 'range'
        ? selection.sel
        : undefined;
    const liveSmapsSelTs = isDragRange ? dragSelTs : selectedSmapsTs(selection);
    const liveJavaSelTs = isDragRange ? dragSelTs : selectedJavaTs(selection);
    const liveNativeSelTs = isDragRange
      ? dragSelTs
      : selectedNativeTs(selection);

    const liveBaseSnap =
      liveBaseTs !== undefined && hasSmaps
        ? nearestByTs(smaps, liveBaseTs)
        : undefined;
    const liveSelSnap =
      liveSmapsSelTs !== undefined && hasSmaps
        ? nearestByTs(smaps, liveSmapsSelTs)
        : smaps[smaps.length - 1];

    const hasSmapsRangeDelta =
      liveBaseSnap !== undefined &&
      liveSelSnap !== undefined &&
      liveBaseSnap.ts !== liveSelSnap.ts;
    const liveSmapsDelta = hasSmapsRangeDelta
      ? liveSelSnap.total - liveBaseSnap.total
      : undefined;

    const liveBaseDump =
      liveBaseTs !== undefined && hasJava
        ? nearestByTs(procDumps, liveBaseTs)
        : undefined;
    const liveSelDump =
      liveJavaSelTs !== undefined && hasJava
        ? nearestByTs(procDumps, liveJavaSelTs)
        : (activeDump ?? procDumps[procDumps.length - 1]);
    const hasJavaRangeDelta =
      liveBaseDump !== undefined &&
      liveSelDump !== undefined &&
      liveBaseDump.ts !== liveSelDump.ts;
    const liveJavaBaseBytes =
      liveBaseDump !== undefined
        ? javaHeapBytesByTs.get(liveBaseDump.ts)
        : undefined;
    const liveJavaSelBytes =
      liveSelDump !== undefined
        ? javaHeapBytesByTs.get(liveSelDump.ts)
        : undefined;
    const liveJavaDelta =
      hasJavaRangeDelta &&
      liveJavaBaseBytes !== undefined &&
      liveJavaSelBytes !== undefined
        ? liveJavaSelBytes - liveJavaBaseBytes
        : undefined;

    const liveBaseNative =
      liveBaseTs !== undefined && hasNative
        ? nearestByTs(nativeSnaps, liveBaseTs)
        : undefined;
    const liveSelNative =
      liveNativeSelTs !== undefined && hasNative
        ? nearestByTs(nativeSnaps, liveNativeSelTs)
        : nativeSnaps[nativeSnaps.length - 1];
    const hasNativeRangeDelta =
      liveBaseNative !== undefined &&
      liveSelNative !== undefined &&
      liveBaseNative.ts !== liveSelNative.ts;

    const liveBaseRss =
      liveBaseTs !== undefined
        ? rssPointAtTs(rssPoints, liveBaseTs)
        : undefined;
    const liveSelRss =
      liveSelTs !== undefined
        ? rssPointAtTs(rssPoints, liveSelTs)
        : rssPoints[rssPoints.length - 1];
    const liveRssDelta =
      liveBaseRss !== undefined && liveSelRss !== undefined
        ? liveSelRss.totalRssSwap - liveBaseRss.totalRssSwap
        : undefined;

    // Headline delta (shown in drag HUD and right Selection Dock in Δ mode).
    const primaryDelta:
      {readonly bytes: number; readonly source: string} | undefined =
      activePane === 'java' && liveJavaDelta !== undefined
        ? {bytes: liveJavaDelta, source: 'Java heap'}
        : liveSmapsDelta !== undefined
          ? {bytes: liveSmapsDelta, source: 'Smaps'}
          : liveRssDelta !== undefined
            ? {bytes: liveRssDelta, source: 'RSS+Swap'}
            : liveJavaDelta !== undefined
              ? {bytes: liveJavaDelta, source: 'Java heap'}
              : undefined;

    const activeColIdx = findActiveCaptureColumnIndex(
      columns,
      selection,
      activeDump,
    );
    const activeCol = activeColIdx >= 0 ? columns[activeColIdx] : undefined;

    // Range endpoint columns (for pill emphasis during Δ compare mode).
    const rangeBaseCol =
      liveBaseTs !== undefined && columns.length > 0
        ? nearestByTs(columns, liveBaseTs)
        : undefined;
    const rangeSelCol =
      liveSelTs !== undefined && columns.length > 0
        ? nearestByTs(columns, liveSelTs)
        : undefined;

    const priorityPills = new Set<number>();
    if (activeCol !== undefined && liveRange === undefined) {
      priorityPills.add(activeCol.index);
    }
    if (rangeBaseCol !== undefined) priorityPills.add(rangeBaseCol.index);
    if (rangeSelCol !== undefined) priorityPills.add(rangeSelCol.index);

    const visiblePills = layoutVisiblePills(
      columns,
      xOfTs,
      PAD_X + 12,
      PAD_X + plotW - 12,
      priorityPills,
    );

    const rssPaths = hasRss
      ? buildStepPaths(
          rssPlotPoints.map((p) => ({
            x: xOfTs(p.ts),
            y: yOfRss(p.totalRssSwap),
          })),
          rssPlotBottom,
          PAD_X + plotW,
        )
      : undefined;

    const xTickCount = Math.max(2, Math.min(6, Math.floor(plotW / 110)));
    const xTicks: {
      x: number;
      label: string;
      anchor: 'start' | 'middle' | 'end';
    }[] = [];
    for (let i = 0; i <= xTickCount; i++) {
      const frac = i / xTickCount;
      xTicks.push({
        x: PAD_X + frac * plotW,
        label: `${(frac * durationS).toFixed(durationS < 10 ? 1 : 0)}s`,
        anchor: i === 0 ? 'start' : i === xTickCount ? 'end' : 'middle',
      });
    }

    // Selection helpers.
    const emitSingleSelection = (targetTs: time) => {
      const smapsSel = nearestByTs(smaps, targetTs)?.ts;
      const javaSel = nearestByTs(procDumps, targetTs);
      const nativeSel = nearestByTs(nativeSnaps, targetTs)?.ts;
      onSelect({
        kind: 'single',
        sel: {
          ...(smapsSel !== undefined ? {smaps: smapsSel} : {}),
          ...(javaSel !== undefined ? {java: javaSel.ts} : {}),
          ...(nativeSel !== undefined ? {native: nativeSel} : {}),
        },
      });
      if (javaSel !== undefined) {
        onSelectDump?.(javaSel);
      }
    };

    const selectColumn = (col: CaptureColumn) => {
      const smapsSel = col.smaps?.ts ?? nearestByTs(smaps, col.ts)?.ts;
      const javaSel = col.java ?? nearestByTs(procDumps, col.ts);
      const nativeSel = col.native?.ts ?? nearestByTs(nativeSnaps, col.ts)?.ts;
      onSelect({
        kind: 'single',
        sel: {
          ...(smapsSel !== undefined ? {smaps: smapsSel} : {}),
          ...(javaSel !== undefined ? {java: javaSel.ts} : {}),
          ...(nativeSel !== undefined ? {native: nativeSel} : {}),
        },
      });
      if (javaSel !== undefined) {
        onSelectDump?.(javaSel);
      }
    };

    const selectDumpTarget = (dump: HeapDump) => {
      // Snap to the aligned capture column containing this Java dump if one
      // exists, keeping Smaps/Native aligned with the stepped Java dump.
      const col = columns.find((c) => c.java?.ts === dump.ts);
      if (col !== undefined) {
        selectColumn(col);
        return;
      }
      const smapsSel = nearestByTs(smaps, dump.ts)?.ts;
      const nativeSel = nearestByTs(nativeSnaps, dump.ts)?.ts;
      onSelect({
        kind: 'single',
        sel: {
          ...(smapsSel !== undefined ? {smaps: smapsSel} : {}),
          java: dump.ts,
          ...(nativeSel !== undefined ? {native: nativeSel} : {}),
        },
      });
      onSelectDump?.(dump);
    };

    const columnBandBounds = (
      col: CaptureColumn,
    ): {readonly x1: number; readonly x2: number} => {
      const rawX1 = xOfTs(col.minTs);
      const rawX2 = xOfTs(col.maxTs);
      const center = (rawX1 + rawX2) / 2;
      const minW = col.trackCount >= 2 ? 14 : 10;
      const w = Math.max(minW, rawX2 - rawX1 + 10);
      const x1 = Math.max(PAD_X + 1, center - w / 2);
      const x2 = Math.min(PAD_X + plotW - 1, center + w / 2);
      return {x1, x2};
    };

    const hitTestColumn = (x: number): CaptureColumn | undefined => {
      let best: CaptureColumn | undefined;
      let bestDist = Infinity;
      for (const col of columns) {
        const {x1, x2} = columnBandBounds(col);
        const pad = col.trackCount >= 2 ? 5 : 3;
        if (x >= x1 - pad && x <= x2 + pad) {
          const dist = Math.abs(x - xOfTs(col.ts));
          if (
            best === undefined ||
            col.trackCount > best.trackCount ||
            (col.trackCount === best.trackCount && dist < bestDist)
          ) {
            best = col;
            bestDist = dist;
          }
        }
      }
      return best;
    };

    const localX = (e: PointerEvent): number => {
      const svg = e.currentTarget as SVGSVGElement;
      const rect = svg.getBoundingClientRect();
      return Math.min(PAD_X + plotW, Math.max(PAD_X, e.clientX - rect.left));
    };

    const startDrag = (
      mode: DragMode,
      anchorX: number,
      e: PointerEvent,
      anchorTs?: time,
    ) => {
      if (e.button !== 0) return;
      e.stopPropagation();
      const svg =
        e.currentTarget instanceof SVGSVGElement
          ? e.currentTarget
          : (e.currentTarget as Element).closest('svg');
      if (svg instanceof SVGSVGElement) {
        svg.setPointerCapture(e.pointerId);
        const rect = svg.getBoundingClientRect();
        const curX = Math.min(
          PAD_X + plotW,
          Math.max(PAD_X, e.clientX - rect.left),
        );
        this.dragMode = mode;
        this.dragAnchorX = anchorX;
        this.dragAnchorTs = anchorTs;
        this.dragCurrentX = curX;
        this.hoverX = undefined;
        this.hoverPillColIndex = undefined;
      }
    };

    const onPointerDown = (e: PointerEvent) => {
      startDrag('range', localX(e), e);
    };

    const onPointerMove = (e: PointerEvent) => {
      const x = localX(e);
      if (this.dragMode !== undefined) {
        this.dragCurrentX = x;
      } else {
        this.hoverX = x;
      }
    };

    const onPointerUp = (e: PointerEvent) => {
      if (this.dragMode === undefined) return;
      const svg = e.currentTarget as SVGSVGElement;
      if (svg.hasPointerCapture(e.pointerId)) {
        svg.releasePointerCapture(e.pointerId);
      }
      const mode = this.dragMode;
      const anchorX = this.dragAnchorX;
      const anchorTs = this.dragAnchorTs;
      const currentX = this.dragCurrentX;
      this.dragMode = undefined;
      this.dragAnchorTs = undefined;

      if (
        mode !== 'range' ||
        Math.abs(currentX - anchorX) >= DRAG_THRESHOLD_PX
      ) {
        const tA = anchorTs ?? tsOfX(anchorX);
        const tB = tsOfX(currentX);
        const tBase = tA <= tB ? tA : tB;
        const tSel = tA <= tB ? tB : tA;
        if (tBase === tSel) {
          emitSingleSelection(tSel);
        } else {
          onSelect({kind: 'range', base: tBase, sel: tSel});
          if (hasJava && onSelectDump !== undefined) {
            const nearestDump = nearestByTs(procDumps, tSel);
            if (nearestDump !== undefined) onSelectDump(nearestDump);
          }
        }
        return;
      }

      // Click: snap to aligned capture column if clicking directly on one;
      // otherwise resolve each track's nearest sample independently.
      const hitCol = hitTestColumn(currentX);
      if (hitCol !== undefined) {
        selectColumn(hitCol);
      } else {
        emitSingleSelection(tsOfX(currentX));
      }
    };

    const onPointerLeave = () => {
      if (this.dragMode === undefined) {
        this.hoverX = undefined;
        this.hoverPillColIndex = undefined;
      }
    };

    const hoverCol =
      !isDragging && this.hoverPillColIndex !== undefined
        ? columns.find((c) => c.index === this.hoverPillColIndex)
        : !isDragging && this.hoverX !== undefined
          ? hitTestColumn(this.hoverX)
          : undefined;
    const hoverX =
      hoverCol !== undefined && this.hoverPillColIndex !== undefined
        ? xOfTs(hoverCol.ts)
        : this.hoverX;
    const hoverTs =
      hoverCol !== undefined && this.hoverPillColIndex !== undefined
        ? hoverCol.ts
        : hoverX !== undefined
          ? tsOfX(hoverX)
          : undefined;
    const hoverRss =
      hoverTs !== undefined ? rssPointAtTs(rssPoints, hoverTs) : undefined;
    const hoverActiveTs = !isDragging ? hoverTs : undefined;
    const hoverSnap =
      hoverCol?.smaps ??
      (hoverActiveTs !== undefined && hasSmaps
        ? nearestByTs(smaps, hoverActiveTs)
        : undefined);
    const hoverDump =
      hoverCol?.java ??
      (hoverActiveTs !== undefined && hasJava
        ? nearestByTs(procDumps, hoverActiveTs)
        : undefined);
    const hoverNative =
      hoverCol?.native ??
      (hoverActiveTs !== undefined && hasNative
        ? nearestByTs(nativeSnaps, hoverActiveTs)
        : undefined);
    const hoverDumpBytes =
      hoverDump !== undefined ? javaHeapBytesByTs.get(hoverDump.ts) : undefined;

    const isInRange = (ts: time): boolean => {
      if (liveBaseTs === undefined || liveSelTs === undefined) return false;
      const lo = liveBaseTs < liveSelTs ? liveBaseTs : liveSelTs;
      const hi = liveBaseTs < liveSelTs ? liveSelTs : liveBaseTs;
      return ts >= lo && ts <= hi;
    };

    // Stepper configuration for the right Selection & Stepper Dock.
    const stepByJava = activePane === 'java' && procDumps.length > 0;
    const stepCount = stepByJava ? procDumps.length : columns.length;
    const stepIdx = stepByJava
      ? liveSelDump !== undefined
        ? procDumps.indexOf(liveSelDump)
        : procDumps.length - 1
      : activeColIdx;
    const canStepPrev = stepCount > 1 && stepIdx > 0;
    const canStepNext =
      stepCount > 1 && stepIdx >= 0 && stepIdx < stepCount - 1;
    const handleStep = (delta: -1 | 1) => {
      const nextIdx = stepIdx + delta;
      if (nextIdx < 0 || nextIdx >= stepCount) return;
      if (stepByJava) {
        const dump = procDumps[nextIdx];
        if (dump !== undefined) selectDumpTarget(dump);
      } else {
        const col = columns[nextIdx];
        if (col !== undefined) selectColumn(col);
      }
    };

    const gradId = `pf-memtl-rss-grad-${upid}`;
    const wellMidY = wellTop + wellH / 2;

    return m('.pf-memtl', [
      // Left Track Gutter: explicitly labeled color-coded lanes with counts
      this.renderGutter({
        hasPills,
        hasRss,
        activeLanes,
        singleLane,
        smapsCount: smaps.length,
        javaCount: procDumps.length,
        nativeCount: nativeSnaps.length,
      }),

      // Center Interactive SVG Capture-Column Timeline + Floating Hover HUD
      m('.pf-memtl__canvas-wrap', [
        m(
          'svg.pf-memtl__svg',
          {
            width: svgW,
            height: svgHeight,
            viewBox: `0 0 ${svgW} ${svgHeight}`,
            style: {height: `${svgHeight}px`},
            onpointerdown: onPointerDown,
            onpointermove: onPointerMove,
            onpointerup: onPointerUp,
            onpointerleave: onPointerLeave,
            ondblclick: () => onSelect(undefined),
          },
          [
            hasRss &&
              m('defs', [
                m(
                  'linearGradient',
                  {id: gradId, x1: '0', y1: '0', x2: '0', y2: '1'},
                  [
                    m('stop', {
                      'offset': '0%',
                      'stop-color': '#6366f1',
                      'stop-opacity': '0.26',
                    }),
                    m('stop', {
                      'offset': '100%',
                      'stop-color': '#6366f1',
                      'stop-opacity': '0.02',
                    }),
                  ],
                ),
              ]),

            // Top clickable Capture Column Index Pills (#1, #2, #3...)
            hasPills &&
              m(
                'g.pf-memtl__pills',
                (() => {
                  const pillNodes: m.Child[] = [];
                  for (const col of columns) {
                    const pillX = visiblePills.get(col.index);
                    if (pillX === undefined) continue;
                    const label = `#${col.index}`;
                    const pillW = col.index >= 10 ? 26 : 22;
                    const isRangeBase =
                      liveRange !== undefined &&
                      rangeBaseCol?.index === col.index;
                    const isRangeSel =
                      liveRange !== undefined &&
                      rangeSelCol?.index === col.index;
                    const isActiveCol =
                      liveRange === undefined && activeCol?.index === col.index;
                    const isHoveredCol = hoverCol?.index === col.index;
                    pillNodes.push(
                      m(
                        'g.pf-memtl__col-pill',
                        {
                          key: `pill-${col.index}`,
                          class: classNames(
                            col.trackCount >= 2 &&
                              'pf-memtl__col-pill--aligned',
                            isActiveCol && 'pf-memtl__col-pill--active',
                            isRangeBase && 'pf-memtl__col-pill--base',
                            isRangeSel && 'pf-memtl__col-pill--sel',
                            isHoveredCol && 'pf-memtl__col-pill--hovered',
                          ),
                          onpointerdown: (e: PointerEvent) => {
                            if (e.button !== 0) return;
                            e.stopPropagation();
                          },
                          onclick: (e: MouseEvent) => {
                            e.stopPropagation();
                            selectColumn(col);
                          },
                          onpointerenter: () => {
                            this.hoverPillColIndex = col.index;
                            this.hoverX = xOfTs(col.ts);
                          },
                          onpointerleave: () => {
                            if (this.hoverPillColIndex === col.index) {
                              this.hoverPillColIndex = undefined;
                            }
                          },
                        },
                        [
                          m('rect.pf-memtl__col-pill-bg', {
                            x: pillX - pillW / 2,
                            y: 1,
                            width: pillW,
                            height: 14,
                            rx: 4,
                          }),
                          m(
                            'text.pf-memtl__col-pill-text',
                            {
                              x: pillX,
                              y: 11,
                            },
                            label,
                          ),
                          m(
                            'title',
                            `Capture #${col.index} · t=${secOf(col.ts)}` +
                              (col.trackCount >= 2
                                ? ` (${col.trackCount} aligned tracks)`
                                : ''),
                          ),
                        ],
                      ),
                    );
                  }
                  return pillNodes;
                })(),
              ),

            // Unified recessed timeline capsule
            m('rect.pf-memtl__track-bg', {
              x: PAD_X,
              y: wellTop,
              width: plotW,
              height: wellH,
              rx: 6,
            }),

            // Subtle internal vertical time gridlines
            xTicks.slice(1, -1).map((t, i) =>
              m('line.pf-memtl__vgrid', {
                key: `vg-${i}`,
                x1: t.x,
                y1: wellTop + 1,
                x2: t.x,
                y2: wellBottom - 1,
              }),
            ),

            // Aligned Capture Column vertical bands + connector stems
            m(
              'g.pf-memtl__col-bands',
              (() => {
                const bandNodes: m.Child[] = [];
                for (const col of columns) {
                  const isActiveCol =
                    liveRange === undefined && activeCol?.index === col.index;
                  const isHoveredCol = hoverCol?.index === col.index;
                  const isAligned = col.trackCount >= 2;
                  if (!isAligned && !isActiveCol && !isHoveredCol) {
                    continue;
                  }
                  const {x1, x2} = columnBandBounds(col);
                  const bandY =
                    isActiveCol || isHoveredCol ? wellTop + 1 : stripTop + 1;
                  const bandH = Math.max(2, wellBottom - 1 - bandY);

                  // Vertical stem connecting topmost and bottommost markers in
                  // this aligned capture column.
                  const ys: number[] = [];
                  if (col.smaps !== undefined && smapsY !== undefined) {
                    ys.push(smapsY);
                  }
                  if (col.java !== undefined && javaY !== undefined) {
                    ys.push(javaY);
                  }
                  if (col.native !== undefined && nativeY !== undefined) {
                    ys.push(nativeY);
                  }
                  const stemTop = ys.length >= 2 ? Math.min(...ys) : undefined;
                  const stemBot = ys.length >= 2 ? Math.max(...ys) : undefined;
                  const cx = xOfTs(col.ts);

                  bandNodes.push(
                    m(
                      'g.pf-memtl__col-band',
                      {
                        key: `col-${col.index}`,
                        class: classNames(
                          isAligned && 'pf-memtl__col-band--aligned',
                          isActiveCol && 'pf-memtl__col-band--active',
                          isHoveredCol && 'pf-memtl__col-band--hovered',
                          isInRange(col.ts) && 'pf-memtl__col-band--in-range',
                        ),
                      },
                      [
                        m('rect.pf-memtl__col-band-rect', {
                          x: x1,
                          y: bandY,
                          width: Math.max(4, x2 - x1),
                          height: bandH,
                          rx: 3,
                        }),
                        stemTop !== undefined &&
                          stemBot !== undefined &&
                          m('line.pf-memtl__col-stem', {
                            x1: cx,
                            y1: stemTop,
                            x2: cx,
                            y2: stemBot,
                          }),
                      ],
                    ),
                  );
                }
                return bandNodes;
              })(),
            ),

            // Optional top RSS + Swap sparkline band
            hasRss &&
              rssPaths !== undefined &&
              m('g.pf-memtl__rss-band', [
                m('path.pf-memtl__rss-area', {
                  d: rssPaths.area,
                  fill: `url(#${gradId})`,
                }),
                m('path.pf-memtl__rss-line', {
                  d: rssPaths.line,
                }),
                m(
                  'text.pf-memtl__rss-ytick',
                  {x: PAD_X + 6, y: rssTop + 10},
                  formatBytes(rssMaxBytes),
                ),
                activeLanes.length > 0 &&
                  m('line.pf-memtl__band-sep', {
                    x1: PAD_X + 1,
                    y1: rssBottom,
                    x2: PAD_X + plotW - 1,
                    y2: rssBottom,
                  }),
              ]),

            // Horizontal lane dividers & dashed center rails (only active lanes)
            m(
              'g.pf-memtl__strip',
              {
                class: classNames(
                  totalSamples === 0 && !hasRss && 'pf-memtl__track--empty',
                ),
              },
              [
                (() => {
                  const railNodes: m.Child[] = [];
                  for (let idx = 0; idx < activeLanes.length; idx++) {
                    const lane = activeLanes[idx];
                    if (lane === undefined) continue;
                    const y = laneY.get(lane);
                    if (y === undefined) continue;
                    const divY = stripTop + idx * laneH;
                    railNodes.push(
                      m('g', {key: `rail-${lane}`}, [
                        idx > 0 &&
                          m('line.pf-memtl__lane-sep', {
                            x1: PAD_X + 1,
                            y1: divY,
                            x2: PAD_X + plotW - 1,
                            y2: divY,
                          }),
                        m('line.pf-memtl__track-rail', {
                          x1: PAD_X + 6,
                          y1: y,
                          x2: PAD_X + plotW - 6,
                          y2: y,
                        }),
                      ]),
                    );
                  }
                  return railNodes;
                })(),
                totalSamples === 0 &&
                  !hasRss &&
                  m(
                    'text.pf-memtl__track-empty-msg',
                    {x: PAD_X + plotW / 2, y: wellMidY + 3},
                    'No memory captures',
                  ),
              ],
            ),

            // Shaded Range Selection Curtain
            liveRange !== undefined &&
              m('rect.pf-memtl__curtain', {
                x: liveRange.x1,
                y: wellTop,
                width: Math.max(2, liveRange.x2 - liveRange.x1),
                height: wellH,
                rx: 3,
              }),

            // Per-lane resolved diff / cumulative spans showing exact endpoints
            m('g.pf-memtl__diff-spans', [
              hasSmapsRangeDelta &&
                smapsY !== undefined &&
                liveBaseSnap !== undefined &&
                liveSelSnap !== undefined &&
                (() => {
                  const x1 = xOfTs(liveBaseSnap.ts);
                  const x2 = xOfTs(liveSelSnap.ts);
                  return m('g.pf-memtl__diff-span.pf-memtl__diff-span--smaps', [
                    m('line.pf-memtl__diff-glow', {
                      x1,
                      y1: smapsY,
                      x2,
                      y2: smapsY,
                    }),
                    m('line.pf-memtl__diff-line', {
                      x1,
                      y1: smapsY,
                      x2,
                      y2: smapsY,
                    }),
                  ]);
                })(),
              hasJavaRangeDelta &&
                javaY !== undefined &&
                liveBaseDump !== undefined &&
                liveSelDump !== undefined &&
                (() => {
                  const x1 = xOfTs(liveBaseDump.ts);
                  const x2 = xOfTs(liveSelDump.ts);
                  return m('g.pf-memtl__diff-span.pf-memtl__diff-span--java', [
                    m('line.pf-memtl__diff-glow', {
                      x1,
                      y1: javaY,
                      x2,
                      y2: javaY,
                    }),
                    m('line.pf-memtl__diff-line', {
                      x1,
                      y1: javaY,
                      x2,
                      y2: javaY,
                    }),
                  ]);
                })(),
              hasNativeRangeDelta &&
                nativeY !== undefined &&
                liveBaseNative !== undefined &&
                liveSelNative !== undefined &&
                (() => {
                  const x1 = xOfTs(liveBaseNative.ts);
                  const x2 = xOfTs(liveSelNative.ts);
                  return m(
                    'g.pf-memtl__diff-span.pf-memtl__diff-span--native',
                    [
                      m('line.pf-memtl__diff-glow', {
                        x1,
                        y1: nativeY,
                        x2,
                        y2: nativeY,
                      }),
                      m('line.pf-memtl__diff-line', {
                        x1,
                        y1: nativeY,
                        x2,
                        y2: nativeY,
                      }),
                    ],
                  );
                })(),
            ]),

            // Native heapprofd capsules (only when Native lane is active)
            nativeY !== undefined &&
              nativeSnaps
                .map((n, i) => {
                  const isEnd = liveSelNative?.ts === n.ts;
                  const isBase =
                    hasNativeRangeDelta &&
                    liveBaseNative?.ts === n.ts &&
                    !isEnd;
                  const isHovered = !isDragging && hoverNative?.ts === n.ts;
                  const inWin = isInRange(n.ts);
                  const z = isEnd
                    ? 4
                    : isBase
                      ? 3
                      : isHovered
                        ? 2
                        : inWin
                          ? 1
                          : 0;
                  return {n, i, isEnd, isBase, isHovered, inWin, z};
                })
                .sort((a, b) => a.z - b.z)
                .map(({n, i, isEnd, isBase, isHovered, inWin}) => {
                  const x = xOfTs(n.ts);
                  const isSelected = isEnd || isBase;
                  const w = isSelected ? 5 : isHovered ? 4 : 3.2;
                  const h = isSelected ? 10 : isHovered ? 8 : 6.5;
                  return m(
                    'g.pf-memtl__marker.pf-memtl__marker--native',
                    {
                      key: `nat-${n.ts.toString()}`,
                      class: classNames(
                        isEnd && 'pf-memtl__marker--sel',
                        isBase && 'pf-memtl__marker--base',
                        isHovered && 'pf-memtl__marker--hovered',
                        inWin && 'pf-memtl__marker--in-range',
                      ),
                    },
                    [
                      (isSelected || isHovered) &&
                        m('rect.pf-memtl__marker-halo', {
                          x: x - w / 2 - 2.5,
                          y: nativeY - h / 2 - 2.5,
                          width: w + 5,
                          height: h + 5,
                          rx: 3.5,
                        }),
                      (isSelected || isHovered) &&
                        m('rect.pf-memtl__marker-ring', {
                          class: classNames(
                            !isSelected && 'pf-memtl__marker-ring--hover',
                          ),
                          x: x - w / 2 - 2,
                          y: nativeY - h / 2 - 2,
                          width: w + 4,
                          height: h + 4,
                          rx: 3,
                        }),
                      m('rect.pf-memtl__native-pill', {
                        x: x - w / 2,
                        y: nativeY - h / 2,
                        width: w,
                        height: h,
                        rx: w / 2,
                      }),
                      m(
                        'title',
                        `Native sample #${i + 1} · t=${secOf(n.ts)} · ${formatDelta(n.deltaBytes)}`,
                      ),
                    ],
                  );
                }),

            // Smaps circular pins (only when Smaps lane is active)
            smapsY !== undefined &&
              smaps
                .map((s, i) => {
                  const isEnd = liveSelSnap?.ts === s.ts;
                  const isBase =
                    hasSmapsRangeDelta && liveBaseSnap?.ts === s.ts && !isEnd;
                  const isHovered = !isDragging && hoverSnap?.ts === s.ts;
                  const inWin = isInRange(s.ts);
                  const z = isEnd
                    ? 4
                    : isBase
                      ? 3
                      : isHovered
                        ? 2
                        : inWin
                          ? 1
                          : 0;
                  return {s, i, isEnd, isBase, isHovered, inWin, z};
                })
                .sort((a, b) => a.z - b.z)
                .map(({s, i, isEnd, isBase, isHovered, inWin}) => {
                  const x = xOfTs(s.ts);
                  const isSelected = isEnd || isBase;
                  const r = isSelected ? 4.8 : isHovered ? 3.8 : 3.0;
                  return m(
                    'g.pf-memtl__marker.pf-memtl__marker--smaps',
                    {
                      key: `smap-${s.ts.toString()}`,
                      class: classNames(
                        isEnd && 'pf-memtl__marker--sel',
                        isBase && 'pf-memtl__marker--base',
                        isHovered && 'pf-memtl__marker--hovered',
                        inWin && 'pf-memtl__marker--in-range',
                      ),
                    },
                    [
                      (isSelected || isHovered) &&
                        m('circle.pf-memtl__marker-halo', {
                          cx: x,
                          cy: smapsY,
                          r: r + 3.2,
                        }),
                      (isSelected || isHovered) &&
                        m('circle.pf-memtl__marker-ring', {
                          class: classNames(
                            !isSelected && 'pf-memtl__marker-ring--hover',
                          ),
                          cx: x,
                          cy: smapsY,
                          r: r + 2.2,
                        }),
                      m('circle.pf-memtl__smaps-dot', {
                        cx: x,
                        cy: smapsY,
                        r,
                      }),
                      m('circle.pf-memtl__smaps-core', {
                        cx: x,
                        cy: smapsY,
                        r: isSelected ? 1.7 : isHovered ? 1.25 : 0.9,
                      }),
                      m(
                        'title',
                        `Smaps #${i + 1} · t=${secOf(s.ts)} · ${formatBytes(s.total)}`,
                      ),
                    ],
                  );
                }),

            // Java Heap Dump faceted diamonds (only when Java lane is active)
            javaY !== undefined &&
              procDumps
                .map((d, i) => {
                  const isEnd = liveSelDump?.ts === d.ts;
                  const isBase =
                    hasJavaRangeDelta && liveBaseDump?.ts === d.ts && !isEnd;
                  const isHovered = !isDragging && hoverDump?.ts === d.ts;
                  const inWin = isInRange(d.ts);
                  const z = isEnd
                    ? 4
                    : isBase
                      ? 3
                      : isHovered
                        ? 2
                        : inWin
                          ? 1
                          : 0;
                  return {d, i, isEnd, isBase, isHovered, inWin, z};
                })
                .sort((a, b) => a.z - b.z)
                .map(({d, i, isEnd, isBase, isHovered, inWin}) => {
                  const x = xOfTs(d.ts);
                  const isSelected = isEnd || isBase;
                  const heapBytes = javaHeapBytesByTs.get(d.ts);
                  const r = isSelected ? 5.8 : isHovered ? 4.8 : 3.8;
                  const pts = `${x},${javaY - r} ${x + r},${javaY} ${x},${javaY + r} ${x - r},${javaY}`;
                  const ringR = r + 2.5;
                  const ringPts = `${x},${javaY - ringR} ${x + ringR},${javaY} ${x},${javaY + ringR} ${x - ringR},${javaY}`;
                  const innerR = r * 0.35;
                  const innerPts = `${x},${javaY - innerR} ${x + innerR},${javaY} ${x},${javaY + innerR} ${x - innerR},${javaY}`;
                  return m(
                    'g.pf-memtl__marker.pf-memtl__marker--java',
                    {
                      key: `dump-${i}-${d.ts.toString()}`,
                      class: classNames(
                        isEnd && 'pf-memtl__marker--active',
                        isBase && 'pf-memtl__marker--base',
                        isHovered && 'pf-memtl__marker--hovered',
                        inWin && 'pf-memtl__marker--in-range',
                      ),
                    },
                    [
                      (isSelected || isHovered) &&
                        m('circle.pf-memtl__marker-halo', {
                          cx: x,
                          cy: javaY,
                          r: r + 3.2,
                        }),
                      (isSelected || isHovered) &&
                        m('polygon.pf-memtl__marker-ring', {
                          class: classNames(
                            !isSelected && 'pf-memtl__marker-ring--hover',
                          ),
                          points: ringPts,
                        }),
                      m('polygon.pf-memtl__dump-diamond', {points: pts}),
                      m('polygon.pf-memtl__dump-core', {points: innerPts}),
                      m(
                        'title',
                        `Java Heap Dump #${i + 1} · t=${secOf(d.ts)}` +
                          (heapBytes !== undefined
                            ? ` · ${formatBytes(heapBytes)} reachable`
                            : ''),
                      ),
                    ],
                  );
                }),

            // Range Selection Edges + Compact Tactile Handles
            liveRange !== undefined &&
              m('g.pf-memtl__selection', [
                m('line.pf-memtl__edge.pf-memtl__edge--base', {
                  x1: liveRange.x1,
                  y1: wellTop - 1,
                  x2: liveRange.x1,
                  y2: wellBottom + 1,
                }),
                (!isDragging || isHandleResize) &&
                  liveRange.x2 > liveRange.x1 &&
                  m(
                    'g.pf-memtl__handle-group',
                    {
                      onpointerdown: !isDragging
                        ? (e: PointerEvent) =>
                            startDrag('resize-base', liveRange.x2, e, liveSelTs)
                        : undefined,
                    },
                    [
                      m('rect.pf-memtl__handle.pf-memtl__handle--base', {
                        x: liveRange.x1 - 4,
                        y: wellMidY - 9,
                        width: 8,
                        height: 18,
                        rx: 3,
                      }),
                      m('line.pf-memtl__handle-grip', {
                        x1: liveRange.x1,
                        y1: wellMidY - 4,
                        x2: liveRange.x1,
                        y2: wellMidY + 4,
                      }),
                    ],
                  ),
                m('line.pf-memtl__edge.pf-memtl__edge--sel', {
                  x1: liveRange.x2,
                  y1: wellTop - 1,
                  x2: liveRange.x2,
                  y2: wellBottom + 1,
                }),
                (!isDragging || isHandleResize) &&
                  m(
                    'g.pf-memtl__handle-group',
                    {
                      onpointerdown: !isDragging
                        ? (e: PointerEvent) =>
                            startDrag('resize-sel', liveRange.x1, e, liveBaseTs)
                        : undefined,
                    },
                    [
                      m('rect.pf-memtl__handle.pf-memtl__handle--sel', {
                        x: liveRange.x2 - 4,
                        y: wellMidY - 9,
                        width: 8,
                        height: 18,
                        rx: 3,
                      }),
                      m('line.pf-memtl__handle-grip', {
                        x1: liveRange.x2,
                        y1: wellMidY - 4,
                        x2: liveRange.x2,
                        y2: wellMidY + 4,
                      }),
                    ],
                  ),
              ]),

            // Hover crosshair + RSS dot
            hoverX !== undefined &&
              !isDragging &&
              m('g', [
                m('line.pf-memtl__crosshair', {
                  x1: hoverX,
                  y1: wellTop,
                  x2: hoverX,
                  y2: wellBottom,
                }),
                hasRss &&
                  hoverRss !== undefined &&
                  m('circle.pf-memtl__rss-dot', {
                    cx: hoverX,
                    cy: yOfRss(hoverRss.totalRssSwap),
                    r: 3.2,
                  }),
              ]),

            // Minimal flush-aligned time tick labels
            xTicks.map((t, i) =>
              m(
                'text.pf-memtl__xlabel',
                {
                  'key': `x-${i}`,
                  'x': t.x,
                  'y': axisY,
                  'text-anchor': t.anchor,
                },
                t.label,
              ),
            ),
          ],
        ),

        // Floating glass hover / live-drag HUD anchored below the timeline
        isDragRange && liveBaseTs !== undefined && liveSelTs !== undefined
          ? m('.pf-memtl__hud', [
              m(
                'span.pf-memtl__hud-ts',
                liveBaseTs === liveSelTs
                  ? `Pin t=${secOf(liveSelTs)}`
                  : `Δ ${secOf(liveBaseTs)} → ${secOf(liveSelTs)}`,
              ),
              primaryDelta !== undefined &&
                m(
                  'span.pf-memtl__delta-badge-val',
                  {className: deltaClass(primaryDelta.bytes)},
                  formatDelta(primaryDelta.bytes),
                ),
              hasSmapsRangeDelta &&
                liveBaseSnap !== undefined &&
                liveSelSnap !== undefined &&
                m(
                  'span.pf-memtl__hud-smaps',
                  `● Smaps #${smaps.indexOf(liveBaseSnap) + 1}→#${smaps.indexOf(liveSelSnap) + 1}`,
                ),
              hasJavaRangeDelta &&
                liveBaseDump !== undefined &&
                liveSelDump !== undefined &&
                m(
                  'span.pf-memtl__hud-dump',
                  `◆ Java #${procDumps.indexOf(liveBaseDump) + 1}→#${procDumps.indexOf(liveSelDump) + 1}`,
                ),
              hasNativeRangeDelta &&
                liveBaseNative !== undefined &&
                liveSelNative !== undefined &&
                m(
                  'span.pf-memtl__hud-native',
                  `▮ Native #${nativeSnaps.indexOf(liveBaseNative) + 1}→#${nativeSnaps.indexOf(liveSelNative) + 1}`,
                ),
            ])
          : hoverTs !== undefined &&
            !isDragging &&
            m('.pf-memtl__hud', [
              hoverCol !== undefined &&
                m('span.pf-memtl__hud-col', `#${hoverCol.index}`),
              m('span.pf-memtl__hud-ts', `t=${secOf(hoverTs)}`),
              hoverRss !== undefined &&
                (() => {
                  const details: string[] = [];
                  if (hoverRss.anonSwap !== undefined) {
                    details.push(`Anon ${formatBytes(hoverRss.anonSwap)}`);
                  }
                  if (hoverRss.fileBytes !== undefined) {
                    details.push(`File ${formatBytes(hoverRss.fileBytes)}`);
                  }
                  if (
                    hoverRss.swapBytes !== undefined &&
                    hoverRss.swapBytes > 0
                  ) {
                    details.push(`Swap ${formatBytes(hoverRss.swapBytes)}`);
                  }
                  return m(
                    'span.pf-memtl__hud-rss',
                    `RSS+Swap ${formatBytes(hoverRss.totalRssSwap)}` +
                      (details.length > 0 ? ` (${details.join(' · ')})` : ''),
                  );
                })(),
              hoverSnap !== undefined &&
                m(
                  'span.pf-memtl__hud-smaps',
                  `● Smaps ${formatBytes(hoverSnap.total)}`,
                ),
              hoverDump !== undefined &&
                m(
                  'span.pf-memtl__hud-dump',
                  `◆ Java #${procDumps.indexOf(hoverDump) + 1}` +
                    (hoverDumpBytes !== undefined
                      ? ` (${formatBytes(hoverDumpBytes)})`
                      : ''),
                ),
              hoverNative !== undefined &&
                m(
                  'span.pf-memtl__hud-native',
                  `▮ Native ${formatDelta(hoverNative.deltaBytes)}`,
                ),
            ]),
      ]),

      // Right Selection & Stepper Dock (always visible, no hover required)
      this.renderDock({
        selection,
        isDragRange,
        liveBaseTs,
        liveSelTs,
        activeCol,
        liveSelSnap,
        liveSelDump,
        liveJavaSelBytes,
        liveSelRss,
        liveSelNative,
        primaryDelta,
        activePane,
        stepByJava,
        stepIdx,
        stepCount,
        canStepPrev,
        canStepNext,
        totalSamples,
        hasRss,
        secOf,
        onStep: handleStep,
        onReset: () => onSelect(undefined),
      }),
    ]);
  }

  private renderGutter(opts: {
    readonly hasPills: boolean;
    readonly hasRss: boolean;
    readonly activeLanes: ReadonlyArray<SampleLaneKind>;
    readonly singleLane: boolean;
    readonly smapsCount: number;
    readonly javaCount: number;
    readonly nativeCount: number;
  }): m.Children {
    const {
      hasPills,
      hasRss,
      activeLanes,
      singleLane,
      smapsCount,
      javaCount,
      nativeCount,
    } = opts;
    const isEmpty = activeLanes.length === 0 && !hasRss;

    const laneRow = (
      kind: SampleLaneKind,
      label: string,
      count: number,
    ): m.Children =>
      m(
        '.pf-memtl__gutter-row',
        {
          key: `g-${kind}`,
          className: classNames(
            singleLane
              ? 'pf-memtl__gutter-row--single-lane'
              : 'pf-memtl__gutter-row--lane',
            `pf-memtl__gutter-row--${kind}`,
          ),
        },
        [
          m('span.pf-memtl__gutter-swatch', {
            className: `pf-memtl__gutter-swatch--${kind}`,
          }),
          m('span.pf-memtl__gutter-name', label),
          m('span.pf-memtl__gutter-count', `(${count})`),
        ],
      );

    return m('.pf-memtl__gutter', [
      hasPills && m('.pf-memtl__gutter-pills', 'Captures'),
      hasRss &&
        m('.pf-memtl__gutter-row.pf-memtl__gutter-row--rss', [
          m('span.pf-memtl__gutter-swatch.pf-memtl__gutter-swatch--rss'),
          m('span.pf-memtl__gutter-name', 'RSS+Swap'),
        ]),
      activeLanes.map((lane) => {
        switch (lane) {
          case 'smaps':
            return laneRow('smaps', 'Smaps', smapsCount);
          case 'java':
            return laneRow('java', 'Java', javaCount);
          case 'native':
            return laneRow('native', 'Native', nativeCount);
          default:
            assertUnreachable(lane);
        }
      }),
      isEmpty &&
        m('.pf-memtl__gutter-row.pf-memtl__gutter-row--empty', [
          m('span.pf-memtl__gutter-name', 'Timeline'),
        ]),
      m('.pf-memtl__gutter-axis'),
    ]);
  }

  private renderDock(opts: {
    readonly selection?: MemSelection;
    readonly isDragRange: boolean;
    readonly liveBaseTs?: time;
    readonly liveSelTs?: time;
    readonly activeCol?: CaptureColumn;
    readonly liveSelSnap?: SmapsSnap;
    readonly liveSelDump?: HeapDump;
    readonly liveJavaSelBytes?: number;
    readonly liveSelRss?: RssPoint;
    readonly liveSelNative?: NativeSnap;
    readonly primaryDelta?: {readonly bytes: number; readonly source: string};
    readonly activePane?: MainPaneKey;
    readonly stepByJava: boolean;
    readonly stepIdx: number;
    readonly stepCount: number;
    readonly canStepPrev: boolean;
    readonly canStepNext: boolean;
    readonly totalSamples: number;
    readonly hasRss: boolean;
    readonly secOf: (ts: time) => string;
    readonly onStep: (delta: -1 | 1) => void;
    readonly onReset: () => void;
  }): m.Children {
    const {
      selection,
      isDragRange,
      liveBaseTs,
      liveSelTs,
      activeCol,
      liveSelSnap,
      liveSelDump,
      liveJavaSelBytes,
      liveSelRss,
      liveSelNative,
      primaryDelta,
      activePane,
      stepByJava,
      stepIdx,
      stepCount,
      canStepPrev,
      canStepNext,
      totalSamples,
      hasRss,
      secOf,
      onStep,
      onReset,
    } = opts;

    const isRange =
      (isDragRange || selection?.kind === 'range') &&
      liveBaseTs !== undefined &&
      liveSelTs !== undefined;
    const isPinned = !isRange && selection?.kind === 'single';
    const isEmpty = totalSamples === 0 && !hasRss;

    // Status pill & timestamp headline.
    let statusBadge: string;
    let statusModifier: string;
    let statusDetail: string;
    if (isEmpty) {
      statusBadge = 'Empty';
      statusModifier = 'pf-memtl__dock-pill--empty';
      statusDetail = 'No captures';
    } else if (isRange) {
      statusBadge = 'Compare Δ';
      statusModifier = 'pf-memtl__dock-pill--range';
      statusDetail = `${secOf(liveBaseTs)} → ${secOf(liveSelTs)}`;
    } else if (isPinned) {
      statusBadge = 'Pinned';
      statusModifier = 'pf-memtl__dock-pill--pinned';
      const refTs =
        activePane === 'java'
          ? (liveSelDump?.ts ?? activeCol?.ts)
          : (activeCol?.ts ??
            liveSelSnap?.ts ??
            liveSelDump?.ts ??
            liveSelNative?.ts);
      const colPrefix = stepByJava
        ? stepIdx >= 0
          ? `Dump #${stepIdx + 1}`
          : undefined
        : activeCol !== undefined
          ? `#${activeCol.index}`
          : undefined;
      if (colPrefix !== undefined && refTs !== undefined) {
        statusDetail = `${colPrefix} (${secOf(refTs)})`;
      } else if (refTs !== undefined) {
        statusDetail = `t=${secOf(refTs)}`;
      } else {
        statusDetail = 'Snapshot';
      }
    } else {
      statusBadge = 'Latest';
      statusModifier = 'pf-memtl__dock-pill--latest';
      const latestTs =
        activePane === 'java'
          ? (liveSelDump?.ts ?? activeCol?.ts)
          : (activeCol?.ts ??
            liveSelSnap?.ts ??
            liveSelDump?.ts ??
            liveSelNative?.ts ??
            liveSelRss?.ts);
      statusDetail = latestTs !== undefined ? `t=${secOf(latestTs)}` : '—';
    }

    // Primary metric readout.
    let readoutValue: m.Children;
    let readoutSource: string | undefined;
    if (isEmpty) {
      readoutValue = m('span.pf-memtl__dock-muted', 'No samples in trace');
    } else if (isRange) {
      if (primaryDelta !== undefined) {
        readoutValue = m(
          'span.pf-memtl__dock-value',
          {className: deltaClass(primaryDelta.bytes)},
          formatDelta(primaryDelta.bytes),
        );
        readoutSource = primaryDelta.source;
      } else {
        const dtS = Number(absDiffBigint(liveSelTs, liveBaseTs)) / 1e9;
        readoutValue = m(
          'span.pf-memtl__dock-value',
          `${dtS.toFixed(1)}s span`,
        );
      }
    } else if (activePane === 'java' && liveJavaSelBytes !== undefined) {
      readoutValue = m(
        'span.pf-memtl__dock-value',
        formatBytes(liveJavaSelBytes),
      );
      readoutSource = 'Java heap';
    } else if (liveSelSnap !== undefined) {
      readoutValue = m(
        'span.pf-memtl__dock-value',
        formatBytes(liveSelSnap.total),
      );
      readoutSource = 'Smaps';
    } else if (liveSelRss !== undefined) {
      readoutValue = m(
        'span.pf-memtl__dock-value',
        formatBytes(liveSelRss.totalRssSwap),
      );
      readoutSource = 'RSS+Swap';
    } else if (liveJavaSelBytes !== undefined) {
      readoutValue = m(
        'span.pf-memtl__dock-value',
        formatBytes(liveJavaSelBytes),
      );
      readoutSource = 'Java heap';
    } else if (liveSelNative !== undefined) {
      readoutValue = m(
        'span.pf-memtl__dock-value',
        formatDelta(liveSelNative.deltaBytes),
      );
      readoutSource = 'Native';
    } else if (liveSelDump !== undefined) {
      readoutValue = m('span.pf-memtl__dock-value', `Dump #${stepIdx + 1}`);
      readoutSource = 'Java';
    }

    const stepNoun = stepByJava ? 'Java dump' : 'capture';

    return m('.pf-memtl__dock', [
      m('.pf-memtl__dock-status', [
        m('span.pf-memtl__dock-pill', {className: statusModifier}, statusBadge),
        m('span.pf-memtl__dock-ts', {title: statusDetail}, statusDetail),
      ]),
      m('.pf-memtl__dock-readout', [
        readoutValue,
        readoutSource !== undefined &&
          m('span.pf-memtl__dock-source', readoutSource),
      ]),
      m('.pf-memtl__dock-controls', [
        m('.pf-memtl__dock-stepper', [
          m(Button, {
            icon: 'chevron_left',
            compact: true,
            variant: ButtonVariant.Outlined,
            disabled: !canStepPrev,
            tooltip: `Previous ${stepNoun}`,
            onclick: () => onStep(-1),
          }),
          stepCount > 0 &&
            m(
              'span.pf-memtl__dock-pos',
              stepByJava
                ? `Java ${Math.max(1, stepIdx + 1)}/${stepCount}`
                : `${Math.max(1, stepIdx + 1)}/${stepCount}`,
            ),
          m(Button, {
            icon: 'chevron_right',
            compact: true,
            variant: ButtonVariant.Outlined,
            disabled: !canStepNext,
            tooltip: `Next ${stepNoun}`,
            onclick: () => onStep(1),
          }),
        ]),
        selection !== undefined
          ? m(Button, {
              label: 'Reset',
              icon: 'close',
              compact: true,
              variant: ButtonVariant.Minimal,
              tooltip: 'Reset to latest capture (or double-click timeline)',
              onclick: onReset,
            })
          : !isEmpty && m('span.pf-memtl__dock-hint', 'Drag for Δ'),
      ]),
    ]);
  }
}
