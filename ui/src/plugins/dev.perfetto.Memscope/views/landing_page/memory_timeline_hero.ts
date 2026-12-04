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

// Two-Tier Aligned Capture Filmstrip ("Snapshot Filmstrip & Focus Stage"):
// - Header Strip: process identity slot, snapshot filter chips, active Δ
//   readout + Clear, Compare mode toggle (click Base → Target or Shift+Click),
//   and Collapse/Expand filmstrip toggle.
// - Tier A: Slim (~34px) continuous RSS + Swap sparkline with vertical Smaps,
//   Java, and Native alignment ticks and interactive click-drag range brushing.
// - Tier B: Horizontally scrollable Aligned Snapshot Card filmstrip clustering
//   temporally aligned captures into discrete, clickable snapshot cards.

import m from 'mithril';
import {AsyncMemo} from '../../../../base/async_memo';
import {classNames} from '../../../../base/classnames';
import {Time, type time} from '../../../../base/time';
import type {Trace} from '../../../../public/trace';
import {LONG, NUM, STR} from '../../../../trace_processor/query_result';
import {Button, ButtonGroup, ButtonVariant} from '../../../../widgets/button';
import {Intent} from '../../../../widgets/common';
import {Icon} from '../../../../widgets/icon';
import type {HeapDump} from './java_heap/types';
import {formatBytes, formatDelta} from './mem_format';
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

export interface AlignedSnapshot {
  readonly id: string;
  readonly index: number;
  readonly ts: time;
  readonly smaps?: SmapsSnap;
  readonly smapsIndex?: number;
  readonly java?: HeapDump;
  readonly javaIndex?: number;
  readonly javaBytes?: number;
  readonly native?: NativeSnap;
  readonly nativeIndex?: number;
  readonly rssBytes?: number;
  readonly primaryBytes?: number;
  readonly primarySource: 'smaps' | 'rss' | 'java' | 'native';
  readonly deltaFromPrev?: number;
}

const MIB = 1024 * 1024;
const MAX_RSS_BUCKETS = 360;
const MIN_CLUSTER_WINDOW_NS = 1_500_000_000; // 1.5s
const MAX_CLUSTER_WINDOW_NS = 8_000_000_000; // 8.0s
const CLUSTER_SPAN_FRACTION = 0.025; // 2.5% of trace span

export function formatCompactBytes(bytes: number): string {
  return formatBytes(bytes, {
    fractionDigits: Math.abs(bytes) >= 10 * MIB ? 0 : 1,
  });
}

export function formatCompactDelta(bytes: number): string {
  return formatDelta(bytes, {
    fractionDigits: Math.abs(bytes) >= 10 * MIB ? 0 : 1,
  });
}

function deltaClassName(n: number): string {
  if (n > 0) return 'pf-memtl__delta--up';
  if (n < 0) return 'pf-memtl__delta--down';
  return 'pf-memtl__delta--zero';
}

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
function rssPointAtTs(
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

type RawCaptureEvent =
  | {
      readonly kind: 'smaps';
      readonly ts: time;
      readonly snap: SmapsSnap;
      readonly index: number;
    }
  | {
      readonly kind: 'java';
      readonly ts: time;
      readonly dump: HeapDump;
      readonly index: number;
      readonly bytes?: number;
    }
  | {
      readonly kind: 'native';
      readonly ts: time;
      readonly snap: NativeSnap;
      readonly index: number;
    };

function eventKindOrder(kind: RawCaptureEvent['kind']): number {
  switch (kind) {
    case 'smaps':
      return 0;
    case 'java':
      return 1;
    case 'native':
      return 2;
  }
}

interface MutableCluster {
  anchorTs: time;
  smaps?: SmapsSnap;
  smapsIndex?: number;
  java?: HeapDump;
  javaIndex?: number;
  javaBytes?: number;
  native?: NativeSnap;
  nativeIndex?: number;
}

// Clusters temporally aligned Smaps, Java heap dump, and Native heapprofd
// samples into discrete capture moments so an aligned capture burst forms one
// cohesive snapshot card without ever merging two distinct smaps or Java dumps.
export function clusterSnapshots(
  data: HeroTimelineData,
  procDumps: ReadonlyArray<HeapDump>,
  traceStart: time,
  traceEnd: time,
): ReadonlyArray<AlignedSnapshot> {
  const events: RawCaptureEvent[] = [];
  for (let i = 0; i < data.smaps.length; i++) {
    const snap = data.smaps[i];
    if (snap !== undefined) {
      events.push({kind: 'smaps', ts: snap.ts, snap, index: i + 1});
    }
  }
  for (let i = 0; i < procDumps.length; i++) {
    const dump = procDumps[i];
    if (dump !== undefined) {
      events.push({
        kind: 'java',
        ts: dump.ts,
        dump,
        index: i + 1,
        bytes: data.javaHeapBytesByTs.get(dump.ts),
      });
    }
  }
  for (let i = 0; i < data.nativeSnaps.length; i++) {
    const snap = data.nativeSnaps[i];
    if (snap !== undefined) {
      events.push({kind: 'native', ts: snap.ts, snap, index: i + 1});
    }
  }

  if (events.length === 0) return [];

  events.sort((a, b) => {
    if (a.ts < b.ts) return -1;
    if (a.ts > b.ts) return 1;
    return eventKindOrder(a.kind) - eventKindOrder(b.kind);
  });

  const spanNs = Math.max(1, Number(traceEnd - traceStart));
  const windowNs = BigInt(
    Math.round(
      Math.min(
        MAX_CLUSTER_WINDOW_NS,
        Math.max(MIN_CLUSTER_WINDOW_NS, spanNs * CLUSTER_SPAN_FRACTION),
      ),
    ),
  );

  const clusters: MutableCluster[] = [];
  let cur: MutableCluster | undefined;

  for (const ev of events) {
    const collides =
      cur !== undefined &&
      ((ev.kind === 'smaps' && cur.smaps !== undefined) ||
        (ev.kind === 'java' && cur.java !== undefined) ||
        (ev.kind === 'native' &&
          cur.native !== undefined &&
          cur.smaps === undefined &&
          cur.java === undefined));

    if (cur === undefined || collides || ev.ts - cur.anchorTs > windowNs) {
      cur = {anchorTs: ev.ts};
      clusters.push(cur);
    }

    if (ev.kind === 'smaps') {
      cur.smaps = ev.snap;
      cur.smapsIndex = ev.index;
    } else if (ev.kind === 'java') {
      cur.java = ev.dump;
      cur.javaIndex = ev.index;
      cur.javaBytes = ev.bytes;
    } else {
      cur.native = ev.snap;
      cur.nativeIndex = ev.index;
    }
  }

  const out: AlignedSnapshot[] = [];
  let prevSmapsTotal: number | undefined;
  let prevRssTotal: number | undefined;
  let prevJavaTotal: number | undefined;

  for (let i = 0; i < clusters.length; i++) {
    const c = clusters[i];
    if (c === undefined) continue;
    const ts = c.java?.ts ?? c.smaps?.ts ?? c.native?.ts ?? c.anchorTs;
    const rssBytes = rssPointAtTs(data.rssPoints, ts)?.totalRssSwap;

    let primarySource: AlignedSnapshot['primarySource'];
    let primaryBytes: number | undefined;
    let deltaFromPrev: number | undefined;

    if (c.smaps !== undefined) {
      primarySource = 'smaps';
      primaryBytes = c.smaps.total;
      if (prevSmapsTotal !== undefined) {
        deltaFromPrev = c.smaps.total - prevSmapsTotal;
      }
    } else if (rssBytes !== undefined) {
      primarySource = 'rss';
      primaryBytes = rssBytes;
      if (prevRssTotal !== undefined) {
        deltaFromPrev = rssBytes - prevRssTotal;
      }
    } else if (c.java !== undefined) {
      primarySource = 'java';
      primaryBytes = c.javaBytes;
      if (c.javaBytes !== undefined && prevJavaTotal !== undefined) {
        deltaFromPrev = c.javaBytes - prevJavaTotal;
      }
    } else {
      primarySource = 'native';
      primaryBytes = c.native?.deltaBytes;
    }

    if (c.smaps !== undefined) prevSmapsTotal = c.smaps.total;
    if (rssBytes !== undefined) prevRssTotal = rssBytes;
    if (c.javaBytes !== undefined) prevJavaTotal = c.javaBytes;

    const index = i + 1;
    out.push({
      id: `snap-${index}-${ts.toString()}`,
      index,
      ts,
      smaps: c.smaps,
      smapsIndex: c.smapsIndex,
      java: c.java,
      javaIndex: c.javaIndex,
      javaBytes: c.javaBytes,
      native: c.native,
      nativeIndex: c.nativeIndex,
      rssBytes,
      primaryBytes,
      primarySource,
      deltaFromPrev,
    });
  }

  return out;
}

function absBigIntDiff(a: time, b: time): bigint {
  return a > b ? a - b : b - a;
}

export interface MatchedSnapshots {
  readonly base?: AlignedSnapshot;
  readonly active?: AlignedSnapshot;
}

// Resolves which aligned snapshot card(s) represent the current selection.
export function findMatchingSnapshot(
  snapshots: ReadonlyArray<AlignedSnapshot>,
  selection: MemSelection | undefined,
  preferredId?: string,
): MatchedSnapshots {
  if (snapshots.length === 0) return {};
  if (selection === undefined) {
    return {active: snapshots[snapshots.length - 1]};
  }

  if (selection.kind === 'range') {
    const base = nearestByTs(snapshots, selection.base);
    const active = nearestByTs(snapshots, selection.sel);
    if (base !== undefined && active !== undefined && base.id === active.id) {
      return {active};
    }
    return {base, active};
  }

  const sel = selection.sel;
  if (preferredId !== undefined) {
    const pref = snapshots.find((s) => s.id === preferredId);
    if (pref !== undefined) {
      const smapsOk =
        pref.smaps === undefined ||
        sel.smaps === undefined ||
        pref.smaps.ts === sel.smaps;
      const javaOk =
        pref.java === undefined ||
        sel.java === undefined ||
        pref.java.ts === sel.java;
      const nativeOk =
        pref.native === undefined ||
        sel.native === undefined ||
        pref.native.ts === sel.native;
      const hasMatch =
        (pref.smaps !== undefined && pref.smaps.ts === sel.smaps) ||
        (pref.java !== undefined && pref.java.ts === sel.java) ||
        (pref.native !== undefined && pref.native.ts === sel.native);
      if (smapsOk && javaOk && nativeOk && hasMatch) {
        return {active: pref};
      }
    }
  }

  const refTs = sel.java ?? sel.smaps ?? sel.native;
  let best: AlignedSnapshot | undefined;
  let bestScore = -Infinity;
  let bestDist: bigint | undefined;

  for (const s of snapshots) {
    let matches = 0;
    let mismatches = 0;
    if (s.smaps !== undefined && sel.smaps !== undefined) {
      if (s.smaps.ts === sel.smaps) matches++;
      else mismatches++;
    }
    if (s.java !== undefined && sel.java !== undefined) {
      if (s.java.ts === sel.java) matches++;
      else mismatches++;
    }
    if (s.native !== undefined && sel.native !== undefined) {
      if (s.native.ts === sel.native) matches++;
      else mismatches++;
    }
    const score = matches * 3 - mismatches * 2;
    const dist = refTs !== undefined ? absBigIntDiff(s.ts, refTs) : 0n;
    if (
      best === undefined ||
      score > bestScore ||
      (score === bestScore && (bestDist === undefined || dist < bestDist))
    ) {
      best = s;
      bestScore = score;
      bestDist = dist;
    }
  }

  return {active: best ?? snapshots[snapshots.length - 1]};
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

  // 3. Optional Java heap size per dump (for cards, tooltips, and hover HUD)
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
    // Module unavailable or empty — Java cards & pins still render.
  }

  // 4. Optional process RSS + Swap counter series (drawn in Tier A sparkline)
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
  // Optional pre-loaded timeline data (bypasses SQL queries; used by parent
  // page and component fixtures).
  readonly data?: HeroTimelineData;
  // Optional pre-clustered snapshots matching `data`.
  readonly snapshots?: ReadonlyArray<AlignedSnapshot>;
  // Optional left-side header content (process picker, PID, uptime, OOM).
  readonly headerLeft?: m.Children;
  // Optional initial collapsed state for Tier B filmstrip cards.
  readonly defaultCollapsed?: boolean;
}

const PAD_X = 6;
const CONTENT_TOP = 2;
const WELL_H = 34;
const RSS_INNER_PAD_Y = 3;
const DRAG_THRESHOLD_PX = 6;

type DragMode = 'range' | 'resize-base' | 'resize-sel';
type FilmstripFilter = 'all' | 'java';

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

export class MemoryTimelineHero implements m.ClassComponent<MemoryTimelineHeroAttrs> {
  private readonly slot = new AsyncMemo<HeroTimelineData>();
  private resizeObserver?: ResizeObserver;
  private observedWrap?: HTMLElement;
  private observedTrack?: HTMLElement;
  private containerWidth = 640;

  private dragMode?: DragMode;
  private dragAnchorX = 0;
  private dragAnchorTs?: time;
  private dragCurrentX = 0;
  private hoverX?: number;
  private hoveredCardTs?: time;

  private compareArmed = false;
  private pendingBaseSnap?: AlignedSnapshot;
  private preferredCardId?: string;
  private filterMode: FilmstripFilter = 'all';
  private filmstripCollapsed = false;
  private initializedCollapsed = false;
  private lastUpid?: number;

  private canScrollLeft = false;
  private canScrollRight = false;

  private syncScrollFlags(track: HTMLElement): boolean {
    const left = track.scrollLeft > 2;
    const right = track.scrollLeft + track.clientWidth < track.scrollWidth - 2;
    if (left !== this.canScrollLeft || right !== this.canScrollRight) {
      this.canScrollLeft = left;
      this.canScrollRight = right;
      return true;
    }
    return false;
  }

  private observeDom(dom: Element) {
    const wrap = dom.querySelector('.pf-memtl__canvas-wrap');
    const track = dom.querySelector('.pf-filmstrip__track');
    const nextWrap = wrap instanceof HTMLElement ? wrap : undefined;
    const nextTrack = track instanceof HTMLElement ? track : undefined;

    if (this.observedWrap === nextWrap && this.observedTrack === nextTrack) {
      if (nextTrack !== undefined && this.syncScrollFlags(nextTrack)) {
        m.redraw();
      }
      return;
    }

    this.resizeObserver?.disconnect();
    this.observedWrap = nextWrap;
    this.observedTrack = nextTrack;

    const measure = () => {
      let changed = false;
      if (this.observedWrap !== undefined) {
        const w = Math.max(200, Math.floor(this.observedWrap.clientWidth));
        if (w !== this.containerWidth) {
          this.containerWidth = w;
          changed = true;
        }
      }
      if (this.observedTrack !== undefined) {
        if (this.syncScrollFlags(this.observedTrack)) {
          changed = true;
        }
      } else if (this.canScrollLeft || this.canScrollRight) {
        this.canScrollLeft = false;
        this.canScrollRight = false;
        changed = true;
      }
      if (changed) m.redraw();
    };

    measure();
    this.resizeObserver = new ResizeObserver(measure);
    if (nextWrap !== undefined) this.resizeObserver.observe(nextWrap);
    if (nextTrack !== undefined) this.resizeObserver.observe(nextTrack);
  }

  oncreate({dom}: m.VnodeDOM<MemoryTimelineHeroAttrs>) {
    this.observeDom(dom);
  }

  onupdate({dom}: m.VnodeDOM<MemoryTimelineHeroAttrs>) {
    this.observeDom(dom);
  }

  onremove() {
    this.resizeObserver?.disconnect();
    this.resizeObserver = undefined;
    this.observedWrap = undefined;
    this.observedTrack = undefined;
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
      headerLeft,
      defaultCollapsed,
    } = attrs;

    if (!this.initializedCollapsed) {
      this.initializedCollapsed = true;
      this.filmstripCollapsed = defaultCollapsed === true;
    }

    if (this.lastUpid !== upid) {
      this.lastUpid = upid;
      this.compareArmed = false;
      this.pendingBaseSnap = undefined;
      this.preferredCardId = undefined;
      this.filterMode = 'all';
      this.hoveredCardTs = undefined;
    }

    const data =
      'data' in attrs
        ? attrs.data
        : this.slot.use({
            key: {traceId: trace.traceInfo.uuid, upid},
            compute: () => loadHeroTimelineData(trace, upid),
          }).data;

    const smaps = data?.smaps ?? [];
    const nativeSnaps = data?.nativeSnaps ?? [];
    const javaHeapBytesByTs =
      data?.javaHeapBytesByTs ?? new Map<bigint, number>();
    const rssPoints = data?.rssPoints ?? [];
    const rssPlotPoints = data?.rssPlotPoints ?? [];
    const rssMaxBytes = data?.rssMaxBytes ?? 0;
    const hasRss = rssPlotPoints.length > 0 && rssMaxBytes > 0;
    const totalSamples = smaps.length + procDumps.length + nativeSnaps.length;

    const traceStart = trace.traceInfo.start;
    const traceEnd = trace.traceInfo.end;
    const spanNs = Math.max(1, Number(traceEnd - traceStart));
    const durationS = spanNs / 1e9;

    const snapshots: ReadonlyArray<AlignedSnapshot> =
      data === undefined
        ? []
        : (attrs.snapshots ??
          clusterSnapshots(data, procDumps, traceStart, traceEnd));

    const javaSnapCount = snapshots.filter((s) => s.java !== undefined).length;
    const canFilterJava = javaSnapCount > 0 && javaSnapCount < snapshots.length;
    const effectiveFilter: FilmstripFilter = canFilterJava
      ? this.filterMode
      : 'all';
    const visibleSnapshots =
      effectiveFilter === 'java'
        ? snapshots.filter((s) => s.java !== undefined)
        : snapshots;

    const secOf = (ts: time): string =>
      `${(Number(ts - traceStart) / 1e9).toFixed(1)}s`;

    // Sparkline geometry (Tier A)
    const svgW = this.containerWidth;
    const plotW = Math.max(120, svgW - PAD_X * 2);
    const stripBottom = CONTENT_TOP + WELL_H;
    const rssTop = CONTENT_TOP + 1;
    const rssBottom = CONTENT_TOP + WELL_H - 9;
    const smapsY = hasRss ? CONTENT_TOP + WELL_H - 9.5 : CONTENT_TOP + 8;
    const javaY = hasRss ? CONTENT_TOP + WELL_H - 6 : CONTENT_TOP + 17;
    const nativeY = hasRss ? CONTENT_TOP + WELL_H - 2.5 : CONTENT_TOP + 26;
    const wellMidY = CONTENT_TOP + WELL_H / 2;
    const axisY = stripBottom + 11;
    const svgHeight = axisY + 2;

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
    const rssPlotBottom = rssBottom - 1;
    const rssPlotH = Math.max(1, rssPlotBottom - rssPlotTop);
    const yOfRss = (bytes: number): number => {
      const frac = Math.min(1, Math.max(0, bytes / Math.max(1, rssMaxBytes)));
      return rssPlotBottom - frac * rssPlotH;
    };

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

    const effectiveSelection: MemSelection | undefined =
      isDragRange && dragBaseTs !== undefined && dragSelTs !== undefined
        ? {kind: 'range', base: dragBaseTs, sel: dragSelTs}
        : selection;

    const matched = findMatchingSnapshot(
      snapshots,
      effectiveSelection,
      this.preferredCardId,
    );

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
      liveBaseTs !== undefined && smaps.length > 0
        ? nearestByTs(smaps, liveBaseTs)
        : undefined;
    const liveSelSnap =
      liveSmapsSelTs !== undefined && smaps.length > 0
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
      liveBaseTs !== undefined && procDumps.length > 0
        ? nearestByTs(procDumps, liveBaseTs)
        : undefined;
    const liveSelDump =
      liveJavaSelTs !== undefined && procDumps.length > 0
        ? nearestByTs(procDumps, liveJavaSelTs)
        : (activeDump ?? procDumps[procDumps.length - 1]);
    const hasJavaRangeDelta =
      liveBaseDump !== undefined &&
      liveSelDump !== undefined &&
      liveBaseDump.ts !== liveSelDump.ts;
    const liveBaseJavaBytes =
      liveBaseDump !== undefined
        ? javaHeapBytesByTs.get(liveBaseDump.ts)
        : undefined;
    const liveSelJavaBytes =
      liveSelDump !== undefined
        ? javaHeapBytesByTs.get(liveSelDump.ts)
        : undefined;
    const liveJavaDelta =
      hasJavaRangeDelta &&
      liveBaseJavaBytes !== undefined &&
      liveSelJavaBytes !== undefined
        ? liveSelJavaBytes - liveBaseJavaBytes
        : undefined;

    const liveBaseNative =
      liveBaseTs !== undefined && nativeSnaps.length > 0
        ? nearestByTs(nativeSnaps, liveBaseTs)
        : undefined;
    const liveSelNative =
      liveNativeSelTs !== undefined && nativeSnaps.length > 0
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
    const liveHeaderDelta = liveSmapsDelta ?? liveRssDelta ?? liveJavaDelta;

    const emitSingleForTs = (targetTs: time) => {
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

    const emitSingleForSnap = (snap: AlignedSnapshot) => {
      this.preferredCardId = snap.id;
      const smapsSel = snap.smaps?.ts ?? nearestByTs(smaps, snap.ts)?.ts;
      const javaSel = snap.java ?? nearestByTs(procDumps, snap.ts);
      const nativeSel =
        snap.native?.ts ?? nearestByTs(nativeSnaps, snap.ts)?.ts;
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

    const emitRange = (tA: time, tB: time) => {
      this.preferredCardId = undefined;
      const tBase = tA <= tB ? tA : tB;
      const tSel = tA <= tB ? tB : tA;
      if (tBase === tSel) {
        emitSingleForTs(tSel);
        return;
      }
      onSelect({kind: 'range', base: tBase, sel: tSel});
      if (procDumps.length > 0 && onSelectDump !== undefined) {
        const nearestDump = nearestByTs(procDumps, tSel);
        if (nearestDump !== undefined) onSelectDump(nearestDump);
      }
    };

    const handleCardClick = (snap: AlignedSnapshot, e: MouseEvent) => {
      if (this.compareArmed) {
        if (this.pendingBaseSnap === undefined) {
          this.pendingBaseSnap = snap;
        } else {
          const baseSnap = this.pendingBaseSnap;
          this.compareArmed = false;
          this.pendingBaseSnap = undefined;
          if (baseSnap.id === snap.id) {
            emitSingleForSnap(snap);
          } else {
            emitRange(baseSnap.ts, snap.ts);
          }
        }
        return;
      }

      if (e.shiftKey) {
        const anchor = matched.base ?? matched.active;
        if (anchor !== undefined && anchor.id !== snap.id) {
          emitRange(anchor.ts, snap.ts);
          return;
        }
      }

      emitSingleForSnap(snap);
    };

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

    const xTickCount = Math.max(2, Math.min(6, Math.floor(plotW / 120)));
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
      this.compareArmed = false;
      this.pendingBaseSnap = undefined;

      if (
        mode !== 'range' ||
        Math.abs(currentX - anchorX) >= DRAG_THRESHOLD_PX
      ) {
        const tA = anchorTs ?? tsOfX(anchorX);
        const tB = tsOfX(currentX);
        emitRange(tA, tB);
        return;
      }

      this.preferredCardId = undefined;
      emitSingleForTs(tsOfX(currentX));
    };

    const onPointerLeave = () => {
      if (this.dragMode === undefined) {
        this.hoverX = undefined;
      }
    };

    const hoverX = this.hoverX;
    const hoverTs = hoverX !== undefined ? tsOfX(hoverX) : undefined;
    const hoverRss =
      hoverTs !== undefined ? rssPointAtTs(rssPoints, hoverTs) : undefined;
    const hoverActiveTs = !isDragging ? hoverTs : undefined;
    const hoverSnap =
      hoverActiveTs !== undefined && smaps.length > 0
        ? nearestByTs(smaps, hoverActiveTs)
        : undefined;
    const hoverDump =
      hoverActiveTs !== undefined && procDumps.length > 0
        ? nearestByTs(procDumps, hoverActiveTs)
        : undefined;
    const hoverNative =
      hoverActiveTs !== undefined && nativeSnaps.length > 0
        ? nearestByTs(nativeSnaps, hoverActiveTs)
        : undefined;
    const hoverDumpBytes =
      hoverDump !== undefined ? javaHeapBytesByTs.get(hoverDump.ts) : undefined;

    const hoveredCardX =
      !isDragging && hoverX === undefined && this.hoveredCardTs !== undefined
        ? xOfTs(this.hoveredCardTs)
        : undefined;
    const hoveredCardRss =
      this.hoveredCardTs !== undefined
        ? rssPointAtTs(rssPoints, this.hoveredCardTs)
        : undefined;

    const isInRange = (ts: time): boolean => {
      if (liveBaseTs === undefined || liveSelTs === undefined) return false;
      const lo = liveBaseTs < liveSelTs ? liveBaseTs : liveSelTs;
      const hi = liveBaseTs < liveSelTs ? liveSelTs : liveBaseTs;
      return ts >= lo && ts <= hi;
    };

    const gradId = `pf-memtl-rss-grad-${upid}`;

    const isComparingRange = selection?.kind === 'range';
    const rangeLabel =
      isComparingRange &&
      matched.base !== undefined &&
      matched.active !== undefined &&
      matched.base.id !== matched.active.id
        ? `Δ #${matched.base.index} → #${matched.active.index}`
        : isComparingRange
          ? `Δ ${secOf(selection.base)} → ${secOf(selection.sel)}`
          : undefined;

    const hasSmapsInTrace = smaps.length > 0;
    const hasJavaInTrace = procDumps.length > 0;
    const hasNativeInTrace = nativeSnaps.length > 0;

    const baseCardIdx =
      matched.base !== undefined ? matched.base.index : undefined;
    const activeCardIdx =
      matched.active !== undefined ? matched.active.index : undefined;
    const rangeLoIdx =
      baseCardIdx !== undefined && activeCardIdx !== undefined
        ? Math.min(baseCardIdx, activeCardIdx)
        : undefined;
    const rangeHiIdx =
      baseCardIdx !== undefined && activeCardIdx !== undefined
        ? Math.max(baseCardIdx, activeCardIdx)
        : undefined;

    return m(
      '.pf-filmstrip-stage',
      {
        onkeydown: (e: KeyboardEvent) => {
          if (e.key === 'Escape' && this.compareArmed) {
            this.compareArmed = false;
            this.pendingBaseSnap = undefined;
          }
        },
      },
      [
        // Header strip: Process identity (left) + filter, Δ readout, Compare,
        // Collapse/Expand controls (right).
        m('.pf-filmstrip-stage__header', [
          m(
            '.pf-filmstrip-stage__header-left',
            headerLeft !== undefined
              ? headerLeft
              : m('.pf-filmstrip-stage__title', [
                  m(Icon, {icon: 'burst_mode'}),
                  m('span', 'Snapshots'),
                  snapshots.length > 0 &&
                    m('span.pf-filmstrip-stage__count', `${snapshots.length}`),
                ]),
          ),
          m('.pf-filmstrip-stage__controls', [
            canFilterJava &&
              m(ButtonGroup, {className: 'pf-filmstrip-filter'}, [
                m(Button, {
                  label: `All (${snapshots.length})`,
                  compact: true,
                  variant: ButtonVariant.Outlined,
                  active: effectiveFilter === 'all',
                  onclick: () => {
                    this.filterMode = 'all';
                  },
                }),
                m(Button, {
                  label: `With Java (${javaSnapCount})`,
                  compact: true,
                  variant: ButtonVariant.Outlined,
                  active: effectiveFilter === 'java',
                  onclick: () => {
                    this.filterMode = 'java';
                  },
                }),
              ]),

            this.compareArmed
              ? m('.pf-filmstrip-compare-hint', [
                  m(Icon, {icon: 'touch_app'}),
                  m(
                    'span',
                    this.pendingBaseSnap === undefined
                      ? 'Click base snapshot'
                      : `Base #${this.pendingBaseSnap.index} · click target`,
                  ),
                ])
              : rangeLabel !== undefined &&
                m('.pf-filmstrip-delta-pill', [
                  m('span.pf-filmstrip-delta-pill__range', rangeLabel),
                  liveHeaderDelta !== undefined && [
                    m('span.pf-filmstrip-delta-pill__sep', '·'),
                    m(
                      'span.pf-memtl__delta-badge-val',
                      {className: deltaClassName(liveHeaderDelta)},
                      formatCompactDelta(liveHeaderDelta),
                    ),
                  ],
                  m(Button, {
                    icon: 'close',
                    label: 'Clear',
                    compact: true,
                    variant: ButtonVariant.Minimal,
                    className: 'pf-filmstrip-delta-pill__clear',
                    tooltip: 'Clear snapshot comparison',
                    onclick: () => {
                      this.preferredCardId = undefined;
                      onSelect(undefined);
                    },
                  }),
                ]),

            snapshots.length >= 2 &&
              m(Button, {
                label: this.compareArmed ? 'Cancel' : 'Compare',
                icon: this.compareArmed ? 'close' : 'compare_arrows',
                compact: true,
                variant: this.compareArmed
                  ? ButtonVariant.Filled
                  : ButtonVariant.Outlined,
                intent: this.compareArmed ? Intent.Primary : Intent.None,
                active: this.compareArmed || isComparingRange,
                tooltip: this.compareArmed
                  ? 'Cancel snapshot comparison'
                  : 'Compare two snapshots (or Shift+Click any card)',
                onclick: () => {
                  if (this.compareArmed) {
                    this.compareArmed = false;
                    this.pendingBaseSnap = undefined;
                  } else {
                    this.compareArmed = true;
                    this.pendingBaseSnap = undefined;
                    this.filmstripCollapsed = false;
                  }
                },
              }),

            snapshots.length > 0 &&
              m(Button, {
                icon: this.filmstripCollapsed ? 'expand_more' : 'expand_less',
                ...(this.filmstripCollapsed
                  ? {label: `Snapshots (${snapshots.length})`}
                  : {}),
                compact: true,
                variant: ButtonVariant.Minimal,
                tooltip: this.filmstripCollapsed
                  ? 'Expand snapshot filmstrip'
                  : 'Collapse snapshot filmstrip',
                onclick: () => {
                  this.filmstripCollapsed = !this.filmstripCollapsed;
                },
              }),
          ]),
        ]),

        // Tier A: Slim Continuous RSS & Alignment Sparkline
        data === undefined
          ? m('.pf-memtl-inline__loading', 'Loading capture timeline…')
          : m('.pf-memtl__canvas-wrap', [
              m(
                'svg.pf-memtl__svg',
                {
                  width: svgW,
                  height: svgHeight,
                  viewBox: `0 0 ${svgW} ${svgHeight}`,
                  onpointerdown: onPointerDown,
                  onpointermove: onPointerMove,
                  onpointerup: onPointerUp,
                  onpointerleave: onPointerLeave,
                  ondblclick: () => {
                    this.preferredCardId = undefined;
                    onSelect(undefined);
                  },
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

                  // Recessed sparkline capsule
                  m('rect.pf-memtl__track-bg', {
                    x: PAD_X,
                    y: CONTENT_TOP,
                    width: plotW,
                    height: WELL_H,
                    rx: 6,
                  }),

                  // Continuous RSS + Swap curve (when process counters exist)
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
                        {x: PAD_X + 5, y: rssTop + 9},
                        formatCompactBytes(rssMaxBytes),
                      ),
                    ]),

                  // Subtle rails when RSS is absent, or empty-state label
                  !hasRss &&
                    m(
                      'g.pf-memtl__strip',
                      {
                        class: classNames(
                          totalSamples === 0 && 'pf-memtl__track--empty',
                        ),
                      },
                      [
                        m('line.pf-memtl__track-rail', {
                          x1: PAD_X + 6,
                          y1: smapsY,
                          x2: PAD_X + plotW - 6,
                          y2: smapsY,
                        }),
                        m('line.pf-memtl__track-rail', {
                          x1: PAD_X + 6,
                          y1: javaY,
                          x2: PAD_X + plotW - 6,
                          y2: javaY,
                        }),
                        m('line.pf-memtl__track-rail', {
                          x1: PAD_X + 6,
                          y1: nativeY,
                          x2: PAD_X + plotW - 6,
                          y2: nativeY,
                        }),
                        totalSamples === 0 &&
                          m(
                            'text.pf-memtl__track-empty-msg',
                            {x: PAD_X + plotW / 2, y: wellMidY + 3},
                            'No snapshots',
                          ),
                      ],
                    ),

                  // Subtle vertical time gridlines
                  xTicks.slice(1, -1).map((t, i) =>
                    m('line.pf-memtl__vgrid', {
                      key: `vg-${i}`,
                      x1: t.x,
                      y1: CONTENT_TOP + 1,
                      x2: t.x,
                      y2: stripBottom - 1,
                    }),
                  ),

                  // Shaded Range Selection Curtain
                  liveRange !== undefined &&
                    m('rect.pf-memtl__curtain', {
                      x: liveRange.x1,
                      y: CONTENT_TOP,
                      width: Math.max(2, liveRange.x2 - liveRange.x1),
                      height: WELL_H,
                      rx: 3,
                    }),

                  // Per-source resolved diff spans
                  m('g.pf-memtl__diff-spans', [
                    hasSmapsRangeDelta &&
                      liveBaseSnap !== undefined &&
                      liveSelSnap !== undefined &&
                      (() => {
                        const x1 = xOfTs(liveBaseSnap.ts);
                        const x2 = xOfTs(liveSelSnap.ts);
                        return m(
                          'g.pf-memtl__diff-span.pf-memtl__diff-span--smaps',
                          [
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
                          ],
                        );
                      })(),
                    hasJavaRangeDelta &&
                      liveBaseDump !== undefined &&
                      liveSelDump !== undefined &&
                      (() => {
                        const x1 = xOfTs(liveBaseDump.ts);
                        const x2 = xOfTs(liveSelDump.ts);
                        return m(
                          'g.pf-memtl__diff-span.pf-memtl__diff-span--java',
                          [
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
                          ],
                        );
                      })(),
                    hasNativeRangeDelta &&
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

                  // Native vertical alignment ticks + pills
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
                      const w = isSelected ? 4 : isHovered ? 3.5 : 2.5;
                      const h = isSelected ? 7.5 : isHovered ? 6 : 4.5;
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
                          m('line.pf-memtl__align-tick', {
                            x1: x,
                            y1: CONTENT_TOP + 2,
                            x2: x,
                            y2: stripBottom - 2,
                          }),
                          (isSelected || isHovered) &&
                            m('rect.pf-memtl__marker-ring', {
                              class: classNames(
                                !isSelected && 'pf-memtl__marker-ring--hover',
                              ),
                              x: x - w / 2 - 1.5,
                              y: nativeY - h / 2 - 1.5,
                              width: w + 3,
                              height: h + 3,
                              rx: 2.5,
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

                  // Smaps vertical alignment ticks + pins
                  smaps
                    .map((s, i) => {
                      const isEnd = liveSelSnap?.ts === s.ts;
                      const isBase =
                        hasSmapsRangeDelta &&
                        liveBaseSnap?.ts === s.ts &&
                        !isEnd;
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
                      const r = isSelected ? 3.8 : isHovered ? 3.2 : 2.3;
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
                          m('line.pf-memtl__align-tick', {
                            x1: x,
                            y1: CONTENT_TOP + 2,
                            x2: x,
                            y2: stripBottom - 2,
                          }),
                          (isSelected || isHovered) &&
                            m('circle.pf-memtl__marker-ring', {
                              class: classNames(
                                !isSelected && 'pf-memtl__marker-ring--hover',
                              ),
                              cx: x,
                              cy: smapsY,
                              r: r + 2,
                            }),
                          m('circle.pf-memtl__smaps-dot', {
                            cx: x,
                            cy: smapsY,
                            r,
                          }),
                          m('circle.pf-memtl__smaps-core', {
                            cx: x,
                            cy: smapsY,
                            r: isSelected ? 1.3 : 0.8,
                          }),
                          m(
                            'title',
                            `Smaps #${i + 1} · t=${secOf(s.ts)} · ${formatBytes(s.total)}`,
                          ),
                        ],
                      );
                    }),

                  // Java Heap Dump vertical alignment ticks + faceted diamonds
                  procDumps
                    .map((d, i) => {
                      const isEnd = liveSelDump?.ts === d.ts;
                      const isBase =
                        hasJavaRangeDelta &&
                        liveBaseDump?.ts === d.ts &&
                        !isEnd;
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
                      const r = isSelected ? 4.8 : isHovered ? 3.8 : 2.9;
                      const pts = `${x},${javaY - r} ${x + r},${javaY} ${x},${javaY + r} ${x - r},${javaY}`;
                      const ringR = r + 2.2;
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
                          m('line.pf-memtl__align-tick', {
                            x1: x,
                            y1: CONTENT_TOP + 2,
                            x2: x,
                            y2: stripBottom - 2,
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

                  // Range Selection Edges + Tactile Resize Handles
                  liveRange !== undefined &&
                    m('g.pf-memtl__selection', [
                      m('line.pf-memtl__edge.pf-memtl__edge--base', {
                        x1: liveRange.x1,
                        y1: CONTENT_TOP - 1,
                        x2: liveRange.x1,
                        y2: stripBottom + 1,
                      }),
                      (!isDragging || isHandleResize) &&
                        liveRange.x2 > liveRange.x1 &&
                        m(
                          'g.pf-memtl__handle-group',
                          {
                            onpointerdown: !isDragging
                              ? (e: PointerEvent) =>
                                  startDrag(
                                    'resize-base',
                                    liveRange.x2,
                                    e,
                                    liveSelTs,
                                  )
                              : undefined,
                          },
                          [
                            m('rect.pf-memtl__handle.pf-memtl__handle--base', {
                              x: liveRange.x1 - 4,
                              y: wellMidY - 8,
                              width: 8,
                              height: 16,
                              rx: 3,
                            }),
                            m('line.pf-memtl__handle-grip', {
                              x1: liveRange.x1,
                              y1: wellMidY - 3.5,
                              x2: liveRange.x1,
                              y2: wellMidY + 3.5,
                            }),
                          ],
                        ),
                      m('line.pf-memtl__edge.pf-memtl__edge--sel', {
                        x1: liveRange.x2,
                        y1: CONTENT_TOP - 1,
                        x2: liveRange.x2,
                        y2: stripBottom + 1,
                      }),
                      (!isDragging || isHandleResize) &&
                        m(
                          'g.pf-memtl__handle-group',
                          {
                            onpointerdown: !isDragging
                              ? (e: PointerEvent) =>
                                  startDrag(
                                    'resize-sel',
                                    liveRange.x1,
                                    e,
                                    liveBaseTs,
                                  )
                              : undefined,
                          },
                          [
                            m('rect.pf-memtl__handle.pf-memtl__handle--sel', {
                              x: liveRange.x2 - 4,
                              y: wellMidY - 8,
                              width: 8,
                              height: 16,
                              rx: 3,
                            }),
                            m('line.pf-memtl__handle-grip', {
                              x1: liveRange.x2,
                              y1: wellMidY - 3.5,
                              x2: liveRange.x2,
                              y2: wellMidY + 3.5,
                            }),
                          ],
                        ),
                    ]),

                  // Sync highlight when hovering a snapshot card in Tier B
                  hoveredCardX !== undefined &&
                    m('g.pf-memtl__card-sync', [
                      m('line.pf-memtl__card-sync-line', {
                        x1: hoveredCardX,
                        y1: CONTENT_TOP,
                        x2: hoveredCardX,
                        y2: stripBottom,
                      }),
                      hasRss &&
                        hoveredCardRss !== undefined &&
                        m('circle.pf-memtl__rss-dot', {
                          cx: hoveredCardX,
                          cy: yOfRss(hoveredCardRss.totalRssSwap),
                          r: 3,
                        }),
                    ]),

                  // Pointer hover crosshair + RSS dot
                  hoverX !== undefined &&
                    !isDragging &&
                    m('g', [
                      m('line.pf-memtl__crosshair', {
                        x1: hoverX,
                        y1: CONTENT_TOP,
                        x2: hoverX,
                        y2: stripBottom,
                      }),
                      hasRss &&
                        hoverRss !== undefined &&
                        m('circle.pf-memtl__rss-dot', {
                          cx: hoverX,
                          cy: yOfRss(hoverRss.totalRssSwap),
                          r: 3,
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

              // Floating glass hover / live-drag HUD
              isDragRange && liveBaseTs !== undefined && liveSelTs !== undefined
                ? m('.pf-memtl__hud', [
                    m(
                      'span.pf-memtl__hud-ts',
                      liveBaseTs === liveSelTs
                        ? `Pin t=${secOf(liveSelTs)}`
                        : `Δ ${secOf(liveBaseTs)} → ${secOf(liveSelTs)}`,
                    ),
                    liveHeaderDelta !== undefined &&
                      m(
                        'span.pf-memtl__delta-badge-val',
                        {className: deltaClassName(liveHeaderDelta)},
                        formatDelta(liveHeaderDelta),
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
                    m('span.pf-memtl__hud-ts', `t=${secOf(hoverTs)}`),
                    hoverRss !== undefined &&
                      (() => {
                        const details: string[] = [];
                        if (hoverRss.anonSwap !== undefined) {
                          details.push(
                            `Anon ${formatBytes(hoverRss.anonSwap)}`,
                          );
                        }
                        if (hoverRss.fileBytes !== undefined) {
                          details.push(
                            `File ${formatBytes(hoverRss.fileBytes)}`,
                          );
                        }
                        if (
                          hoverRss.swapBytes !== undefined &&
                          hoverRss.swapBytes > 0
                        ) {
                          details.push(
                            `Swap ${formatBytes(hoverRss.swapBytes)}`,
                          );
                        }
                        return m(
                          'span.pf-memtl__hud-rss',
                          `RSS+Swap ${formatBytes(hoverRss.totalRssSwap)}` +
                            (details.length > 0
                              ? ` (${details.join(' · ')})`
                              : ''),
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

        // Tier B: Horizontal Aligned Snapshot Card Filmstrip (collapsible)
        data !== undefined &&
          !this.filmstripCollapsed &&
          visibleSnapshots.length > 0 &&
          m('.pf-filmstrip', [
            this.canScrollLeft &&
              m('.pf-filmstrip__scroll-edge.pf-filmstrip__scroll-edge--left', [
                m(Button, {
                  icon: 'chevron_left',
                  compact: true,
                  rounded: true,
                  variant: ButtonVariant.Outlined,
                  className: 'pf-filmstrip__scroll-btn',
                  title: 'Scroll snapshots left',
                  onclick: () => {
                    this.observedTrack?.scrollBy({
                      left: -280,
                      behavior: 'smooth',
                    });
                  },
                }),
              ]),
            m(
              '.pf-filmstrip__track',
              {
                onscroll: (e: Event) => {
                  if (e.currentTarget instanceof HTMLElement) {
                    this.syncScrollFlags(e.currentTarget);
                  }
                },
              },
              visibleSnapshots.map((snap) => {
                const isPendingBase =
                  this.compareArmed && this.pendingBaseSnap?.id === snap.id;
                const isBase =
                  isPendingBase ||
                  (!this.compareArmed && matched.base?.id === snap.id);
                const isActive =
                  !this.compareArmed && matched.active?.id === snap.id;
                const isComparingEndpoints =
                  !this.compareArmed &&
                  matched.base !== undefined &&
                  matched.active !== undefined &&
                  matched.base.id !== matched.active.id;
                const inBridge =
                  !this.compareArmed &&
                  isComparingEndpoints &&
                  rangeLoIdx !== undefined &&
                  rangeHiIdx !== undefined &&
                  snap.index > rangeLoIdx &&
                  snap.index < rangeHiIdx;

                const primaryText =
                  snap.primaryBytes !== undefined
                    ? snap.primarySource === 'native'
                      ? formatCompactDelta(snap.primaryBytes)
                      : formatCompactBytes(snap.primaryBytes)
                    : '—';

                const tooltipParts: string[] = [
                  `Snapshot #${snap.index} at t=${secOf(snap.ts)}`,
                ];
                if (snap.smaps !== undefined) {
                  tooltipParts.push(
                    `Smaps #${snap.smapsIndex}: ${formatBytes(snap.smaps.total)} (t=${secOf(snap.smaps.ts)})`,
                  );
                }
                if (snap.java !== undefined) {
                  tooltipParts.push(
                    `Java #${snap.javaIndex}: ` +
                      (snap.javaBytes !== undefined
                        ? `${formatBytes(snap.javaBytes)} reachable `
                        : '') +
                      `(t=${secOf(snap.java.ts)})`,
                  );
                }
                if (snap.native !== undefined) {
                  tooltipParts.push(
                    `Native #${snap.nativeIndex}: ${formatDelta(snap.native.deltaBytes)} (t=${secOf(snap.native.ts)})`,
                  );
                }
                tooltipParts.push('Click to inspect · Shift+Click to compare');

                return m(
                  'button.pf-snap-card',
                  {
                    key: snap.id,
                    type: 'button',
                    title: tooltipParts.join('\n'),
                    className: classNames(
                      isActive && 'pf-snap-card--active',
                      isActive &&
                        isComparingEndpoints &&
                        'pf-snap-card--compare-target',
                      isBase && 'pf-snap-card--base',
                      isPendingBase && 'pf-snap-card--pending-base',
                      inBridge && 'pf-snap-card--in-range',
                      this.compareArmed && 'pf-snap-card--compare-armed',
                    ),
                    onclick: (e: MouseEvent) => handleCardClick(snap, e),
                    onmouseenter: () => {
                      this.hoveredCardTs = snap.ts;
                    },
                    onmouseleave: () => {
                      if (this.hoveredCardTs === snap.ts) {
                        this.hoveredCardTs = undefined;
                      }
                    },
                  },
                  [
                    // Row 1: #index + timestamp + BASE / ACTIVE role badge
                    m('.pf-snap-card__head', [
                      m('span.pf-snap-card__id', [
                        m('span.pf-snap-card__idx', `#${snap.index}`),
                        m('span.pf-snap-card__ts', `t=${secOf(snap.ts)}`),
                      ]),
                      isBase
                        ? m(
                            'span.pf-snap-card__role.pf-snap-card__role--base',
                            'BASE',
                          )
                        : isActive &&
                          m(
                            'span.pf-snap-card__role',
                            {
                              className: classNames(
                                isComparingEndpoints
                                  ? 'pf-snap-card__role--target'
                                  : 'pf-snap-card__role--active',
                              ),
                            },
                            'ACTIVE',
                          ),
                    ]),

                    // Row 2: Primary memory metric + inline delta vs prev snap
                    m('.pf-snap-card__metric', [
                      m(
                        'span.pf-snap-card__bytes',
                        {
                          className: classNames(
                            snap.primarySource === 'native' &&
                              snap.primaryBytes !== undefined &&
                              deltaClassName(snap.primaryBytes),
                          ),
                        },
                        primaryText,
                      ),
                      snap.deltaFromPrev !== undefined &&
                        m(
                          'span.pf-snap-card__delta',
                          {className: deltaClassName(snap.deltaFromPrev)},
                          formatCompactDelta(snap.deltaFromPrev),
                        ),
                    ]),

                    // Row 3: Aligned source pills (color-coded; dimmed if absent)
                    m('.pf-snap-card__sources', [
                      hasSmapsInTrace &&
                        m(
                          'span.pf-snap-pill.pf-snap-pill--smaps',
                          {
                            className: classNames(
                              snap.smaps === undefined &&
                                'pf-snap-pill--absent',
                            ),
                          },
                          '● Smaps',
                        ),
                      hasJavaInTrace &&
                        m(
                          'span.pf-snap-pill.pf-snap-pill--java',
                          {
                            className: classNames(
                              snap.java === undefined && 'pf-snap-pill--absent',
                            ),
                          },
                          snap.java !== undefined &&
                            snap.javaBytes !== undefined
                            ? `◆ Java ${formatCompactBytes(snap.javaBytes)}`
                            : '◆ Java',
                        ),
                      hasNativeInTrace &&
                        m(
                          'span.pf-snap-pill.pf-snap-pill--native',
                          {
                            className: classNames(
                              snap.native === undefined &&
                                'pf-snap-pill--absent',
                            ),
                          },
                          '▮ Native',
                        ),
                    ]),
                  ],
                );
              }),
            ),
            this.canScrollRight &&
              m('.pf-filmstrip__scroll-edge.pf-filmstrip__scroll-edge--right', [
                m(Button, {
                  icon: 'chevron_right',
                  compact: true,
                  rounded: true,
                  variant: ButtonVariant.Outlined,
                  className: 'pf-filmstrip__scroll-btn',
                  title: 'Scroll snapshots right',
                  onclick: () => {
                    this.observedTrack?.scrollBy({
                      left: 280,
                      behavior: 'smooth',
                    });
                  },
                }),
              ]),
          ]),
      ],
    );
  }
}
