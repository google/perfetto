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

// Full-bleed "Time-Lens" Scrubber Dock: top compare-preset & chord-stepper
// control bar above a 3-column multi-lane SVG scrubber (left lane labels,
// center RSS+Swap sparkline + 3-sub-row capture canvas with vertical alignment
// constellations, right live value/Δ readout column).

import m from 'mithril';
import {AsyncMemo} from '../../../../base/async_memo';
import {classNames} from '../../../../base/classnames';
import {Time, type time} from '../../../../base/time';
import type {Trace} from '../../../../public/trace';
import {LONG, NUM, STR} from '../../../../trace_processor/query_result';
import {Button, ButtonGroup, ButtonVariant} from '../../../../widgets/button';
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

export interface CaptureChord {
  readonly id: string;
  readonly centerTs: time;
  readonly minTs: time;
  readonly maxTs: time;
  readonly smaps?: {readonly snap: SmapsSnap; readonly index: number};
  readonly java?: {readonly dump: HeapDump; readonly index: number};
  readonly native?: {readonly snap: NativeSnap; readonly index: number};
  readonly sourceCount: number;
}

type CaptureSource = 'smaps' | 'java' | 'native';

type CaptureEvent =
  | {
      readonly source: 'smaps';
      readonly ts: time;
      readonly snap: SmapsSnap;
      readonly index: number;
    }
  | {
      readonly source: 'java';
      readonly ts: time;
      readonly dump: HeapDump;
      readonly index: number;
    }
  | {
      readonly source: 'native';
      readonly ts: time;
      readonly snap: NativeSnap;
      readonly index: number;
    };

const SOURCE_ORDER: Record<CaptureSource, number> = {
  smaps: 0,
  java: 1,
  native: 2,
};

// Groups temporally aligned captures across Smaps, Java, and Native within
// `toleranceNs` into vertical alignment constellations (chords). Each chord
// holds at most one capture per source so distinct sequential captures of the
// same source stay separate.
export function computeCaptureChords(
  smaps: ReadonlyArray<SmapsSnap>,
  procDumps: ReadonlyArray<HeapDump>,
  nativeSnaps: ReadonlyArray<NativeSnap>,
  toleranceNs: bigint,
): ReadonlyArray<CaptureChord> {
  const events: CaptureEvent[] = [];
  for (const [index, snap] of smaps.entries()) {
    events.push({source: 'smaps', ts: snap.ts, snap, index});
  }
  for (const [index, dump] of procDumps.entries()) {
    events.push({source: 'java', ts: dump.ts, dump, index});
  }
  for (const [index, snap] of nativeSnaps.entries()) {
    events.push({source: 'native', ts: snap.ts, snap, index});
  }

  events.sort((a, b) => {
    if (a.ts !== b.ts) return a.ts < b.ts ? -1 : 1;
    return SOURCE_ORDER[a.source] - SOURCE_ORDER[b.source];
  });

  interface MutableChord {
    minTs: time;
    maxTs: time;
    sumTs: bigint;
    count: number;
    smaps?: {readonly snap: SmapsSnap; readonly index: number};
    java?: {readonly dump: HeapDump; readonly index: number};
    native?: {readonly snap: NativeSnap; readonly index: number};
  }

  const raw: MutableChord[] = [];
  for (const ev of events) {
    const prev = raw[raw.length - 1];
    const canJoin =
      prev !== undefined &&
      ev.ts - prev.minTs <= toleranceNs &&
      prev[ev.source] === undefined;

    if (canJoin && prev !== undefined) {
      prev.maxTs = ev.ts;
      prev.sumTs += ev.ts;
      prev.count += 1;
      if (ev.source === 'smaps') {
        prev.smaps = {snap: ev.snap, index: ev.index};
      } else if (ev.source === 'java') {
        prev.java = {dump: ev.dump, index: ev.index};
      } else {
        prev.native = {snap: ev.snap, index: ev.index};
      }
    } else {
      const next: MutableChord = {
        minTs: ev.ts,
        maxTs: ev.ts,
        sumTs: ev.ts,
        count: 1,
      };
      if (ev.source === 'smaps') {
        next.smaps = {snap: ev.snap, index: ev.index};
      } else if (ev.source === 'java') {
        next.java = {dump: ev.dump, index: ev.index};
      } else {
        next.native = {snap: ev.snap, index: ev.index};
      }
      raw.push(next);
    }
  }

  return raw.map((c, idx) => ({
    id: `chord-${idx}-${c.minTs.toString()}`,
    centerTs: Time.fromRaw(c.sumTs / BigInt(c.count)),
    minTs: c.minTs,
    maxTs: c.maxTs,
    smaps: c.smaps,
    java: c.java,
    native: c.native,
    sourceCount: c.count,
  }));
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

async function loadHeroTimelineData(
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

  // 3. Optional Java heap size per dump (for rich tooltips / live readouts)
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
    // Module unavailable or empty — pins still render on the sample strip.
  }

  // 4. Optional process RSS + Swap counter series (drawn above capture lanes)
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
  // Optional pre-loaded timeline data (bypasses SQL queries; used by fixtures).
  readonly data?: HeroTimelineData;
}

// Keep these constants synchronized with memory_timeline_hero.scss lane heights
// so left labels and right live-value readouts align pixel-for-pixel with SVG
// rails.
const PAD_X = 8;
const CONTENT_TOP = 4;
const RSS_LANE_H = 34;
const RSS_INNER_PAD_Y = 4;
const LANE_GAP = 6;
const CAPTURE_PAD_Y = 5;
const CAPTURE_ROW_H = 18;
const EMPTY_CAPTURES_H = 32;
const AXIS_H = 16;
const DRAG_THRESHOLD_PX = 6;
const CHORD_HIT_PX = 14;
const TEN_MIB = 10 * 1024 * 1024;

type DragMode = 'range' | 'resize-base' | 'resize-sel';

function formatCompactBytes(bytes: number): string {
  return formatBytes(bytes, {
    fractionDigits: Math.abs(bytes) >= TEN_MIB ? 0 : 1,
  });
}

function formatCompactDelta(bytes: number): string {
  return formatDelta(bytes, {
    fractionDigits: Math.abs(bytes) >= TEN_MIB ? 0 : 1,
  });
}

function deltaModifierClass(n: number | undefined): string | undefined {
  if (n === undefined || n === 0) return undefined;
  return n > 0 ? 'pf-memtl__delta--up' : 'pf-memtl__delta--down';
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

function findCurrentChordIndex(
  chords: ReadonlyArray<CaptureChord>,
  selection: MemSelection | undefined,
): number {
  if (chords.length === 0) return -1;
  if (selection === undefined) return chords.length - 1;

  if (selection.kind === 'single') {
    let bestIdx = -1;
    let bestMatches = 0;
    for (const [i, c] of chords.entries()) {
      let matches = 0;
      if (
        selection.sel.smaps !== undefined &&
        c.smaps?.snap.ts === selection.sel.smaps
      ) {
        matches++;
      }
      if (
        selection.sel.java !== undefined &&
        c.java?.dump.ts === selection.sel.java
      ) {
        matches++;
      }
      if (
        selection.sel.native !== undefined &&
        c.native?.snap.ts === selection.sel.native
      ) {
        matches++;
      }
      if (matches > bestMatches) {
        bestMatches = matches;
        bestIdx = i;
      }
    }
    if (bestIdx !== -1) return bestIdx;
  }

  const refTs =
    selection.kind === 'range'
      ? selection.sel
      : (selection.sel.smaps ?? selection.sel.java ?? selection.sel.native);
  if (refTs === undefined) return chords.length - 1;

  let bestIdx = 0;
  const first = chords[0];
  let bestDist =
    first !== undefined
      ? refTs > first.centerTs
        ? refTs - first.centerTs
        : first.centerTs - refTs
      : 0n;
  for (const [i, c] of chords.entries()) {
    const dist = refTs > c.centerTs ? refTs - c.centerTs : c.centerTs - refTs;
    if (dist < bestDist) {
      bestDist = dist;
      bestIdx = i;
    }
  }
  return bestIdx;
}

export class MemoryTimelineHero implements m.ClassComponent<MemoryTimelineHeroAttrs> {
  private readonly slot = new AsyncMemo<HeroTimelineData>();
  private resizeObserver?: ResizeObserver;
  private observedWrap?: HTMLElement;
  private containerWidth = 600;

  private dragMode?: DragMode;
  private dragAnchorX = 0;
  private dragAnchorTs?: time;
  private dragCurrentX = 0;
  private hoverX?: number;

  private observeWrap(dom: Element) {
    const wrap = dom.querySelector('.pf-memtl__canvas-wrap');
    if (!(wrap instanceof HTMLElement)) return;
    if (this.observedWrap === wrap) return;
    this.resizeObserver?.disconnect();
    this.observedWrap = wrap;
    const update = () => {
      if (wrap.clientWidth === 0) return;
      const w = Math.max(200, Math.floor(wrap.clientWidth));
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
    } = attrs;

    const data =
      'data' in attrs
        ? attrs.data
        : this.slot.use({
            key: {traceId: trace.traceInfo.uuid, upid},
            compute: () => loadHeroTimelineData(trace, upid),
          }).data;

    if (data === undefined) {
      return m('.pf-memtl-dock', [
        m('.pf-memtl-dock__bar', [
          m('.pf-memtl-dock__controls', [
            m('span.pf-memtl-dock__loading-pill', 'Loading time-lens…'),
          ]),
        ]),
        m('.pf-memtl-dock__loading', 'Loading memory timeline captures…'),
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

    const traceStart = trace.traceInfo.start;
    const traceEnd = trace.traceInfo.end;
    const spanNs = Math.max(1, Number(traceEnd - traceStart));
    const durationS = spanNs / 1e9;
    const alignToleranceNs = BigInt(
      Math.round(Math.max(1.5e9, spanNs * 0.025)),
    );

    const chords = computeCaptureChords(
      smaps,
      procDumps,
      nativeSnaps,
      alignToleranceNs,
    );
    const hasSpan = <T extends {readonly ts: time}>(
      arr: ReadonlyArray<T>,
    ): boolean => {
      const first = arr[0];
      const last = arr[arr.length - 1];
      return first !== undefined && last !== undefined && first.ts < last.ts;
    };
    const firstChord = chords[0];
    const lastChord = chords[chords.length - 1];
    const firstCaptureTs = firstChord?.minTs;
    const lastCaptureTs = lastChord?.maxTs;
    const canCompareFullSpan =
      firstCaptureTs !== undefined &&
      lastCaptureTs !== undefined &&
      firstCaptureTs < lastCaptureTs &&
      (chords.length >= 2 ||
        hasSpan(smaps) ||
        hasSpan(procDumps) ||
        hasSpan(nativeSnaps));
    const isFullSpanCompare =
      canCompareFullSpan &&
      selection?.kind === 'range' &&
      selection.base === firstCaptureTs &&
      selection.sel === lastCaptureTs;

    // Vertical lane geometry (matched by CSS heights in memory_timeline_hero.scss)
    const captureTracks: CaptureSource[] = [];
    if (hasSmaps) captureTracks.push('smaps');
    if (hasJava) captureTracks.push('java');
    if (hasNative) captureTracks.push('native');

    const rssTop = CONTENT_TOP;
    const rssBottom = rssTop + RSS_LANE_H;
    const capturesTop = hasRss ? rssBottom + LANE_GAP : CONTENT_TOP;
    const capturesH =
      captureTracks.length > 0
        ? captureTracks.length * CAPTURE_ROW_H + CAPTURE_PAD_Y * 2
        : EMPTY_CAPTURES_H;
    const capturesBottom = capturesTop + capturesH;
    const totalWellH = capturesBottom - CONTENT_TOP;
    const axisY = capturesBottom + 12;
    const svgHeight = capturesBottom + AXIS_H;

    const rowCenterY = (source: CaptureSource): number | undefined => {
      const idx = captureTracks.indexOf(source);
      if (idx === -1) return undefined;
      return (
        capturesTop + CAPTURE_PAD_Y + idx * CAPTURE_ROW_H + CAPTURE_ROW_H / 2
      );
    };
    const smapsY = rowCenterY('smaps');
    const javaY = rowCenterY('java');
    const nativeY = rowCenterY('native');
    const capturesMidY = capturesTop + capturesH / 2;

    const svgW = this.containerWidth;
    const plotW = Math.max(120, svgW - PAD_X * 2);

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

    // Helper: find chord under a given pixel X position
    const chordAtX = (x: number): CaptureChord | undefined => {
      let best: CaptureChord | undefined;
      let bestDist = CHORD_HIT_PX;
      for (const c of chords) {
        const minX = xOfTs(c.minTs);
        const maxX = xOfTs(c.maxTs);
        const dist = x < minX ? minX - x : x > maxX ? x - maxX : 0;
        if (dist <= bestDist) {
          bestDist = dist;
          best = c;
        }
      }
      return best;
    };

    // Active range or live drag preview coordinates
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
    const isRangeMode =
      liveBaseTs !== undefined &&
      liveSelTs !== undefined &&
      liveBaseTs !== liveSelTs;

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
    let liveNativeRangeDelta: number | undefined;
    if (hasNativeRangeDelta) {
      let sum = 0;
      for (const n of nativeSnaps) {
        if (n.ts > liveBaseNative.ts && n.ts <= liveSelNative.ts) {
          sum += n.deltaBytes;
        }
      }
      liveNativeRangeDelta = sum;
    }

    const pinnedSingleTs =
      selection?.kind === 'single'
        ? (selection.sel.smaps ?? selection.sel.java ?? selection.sel.native)
        : undefined;

    const liveBaseRss =
      liveBaseTs !== undefined
        ? rssPointAtTs(rssPoints, liveBaseTs)
        : undefined;
    const liveSelRss =
      liveSelTs !== undefined
        ? rssPointAtTs(rssPoints, liveSelTs)
        : pinnedSingleTs !== undefined
          ? rssPointAtTs(rssPoints, pinnedSingleTs)
          : rssPoints[rssPoints.length - 1];
    const liveRssDelta =
      liveBaseRss !== undefined && liveSelRss !== undefined
        ? liveSelRss.totalRssSwap - liveBaseRss.totalRssSwap
        : undefined;
    const liveHeaderDelta =
      liveSmapsDelta ?? liveRssDelta ?? liveJavaDelta ?? liveNativeRangeDelta;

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

    const xTickCount = Math.max(2, Math.min(7, Math.floor(plotW / 110)));
    const xTicks: {
      readonly x: number;
      readonly label: string;
      readonly anchor: 'start' | 'middle' | 'end';
    }[] = [];
    for (let i = 0; i <= xTickCount; i++) {
      const frac = i / xTickCount;
      xTicks.push({
        x: PAD_X + frac * plotW,
        label: `${(frac * durationS).toFixed(durationS < 10 ? 1 : 0)}s`,
        anchor: i === 0 ? 'start' : i === xTickCount ? 'end' : 'middle',
      });
    }

    const selectChord = (chord: CaptureChord | undefined) => {
      if (chord === undefined) return;
      const smapsSel =
        chord.smaps?.snap.ts ?? nearestByTs(smaps, chord.centerTs)?.ts;
      const javaSel =
        chord.java?.dump ?? nearestByTs(procDumps, chord.centerTs);
      const nativeSel =
        chord.native?.snap.ts ?? nearestByTs(nativeSnaps, chord.centerTs)?.ts;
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

    const curChordIdx = findCurrentChordIndex(chords, selection);
    const canStepPrev = chords.length > 1 && curChordIdx > 0;
    const canStepNext =
      chords.length > 1 && curChordIdx >= 0 && curChordIdx < chords.length - 1;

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

      const emitSingleAtX = (x: number) => {
        const hitChord = chordAtX(x);
        if (hitChord !== undefined) {
          selectChord(hitChord);
          return;
        }
        const targetTs = tsOfX(x);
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

      if (
        mode !== 'range' ||
        Math.abs(currentX - anchorX) >= DRAG_THRESHOLD_PX
      ) {
        const tA = anchorTs ?? tsOfX(anchorX);
        const tB = tsOfX(currentX);
        const tBase = tA <= tB ? tA : tB;
        const tSel = tA <= tB ? tB : tA;
        if (tBase === tSel) {
          emitSingleAtX(currentX);
        } else {
          onSelect({kind: 'range', base: tBase, sel: tSel});
          if (hasJava && onSelectDump !== undefined) {
            const nearestDump = nearestByTs(procDumps, tSel);
            if (nearestDump !== undefined) onSelectDump(nearestDump);
          }
        }
        return;
      }

      emitSingleAtX(currentX);
    };

    const onPointerLeave = () => {
      if (this.dragMode === undefined) {
        this.hoverX = undefined;
      }
    };

    const hoverX = !isDragging ? this.hoverX : undefined;
    const hoverTs = hoverX !== undefined ? tsOfX(hoverX) : undefined;
    const hoverChord = hoverX !== undefined ? chordAtX(hoverX) : undefined;
    const hoverRss =
      hoverTs !== undefined ? rssPointAtTs(rssPoints, hoverTs) : undefined;
    const hoverSnap =
      hoverChord?.smaps?.snap ??
      (hoverTs !== undefined && hasSmaps
        ? nearestByTs(smaps, hoverTs)
        : undefined);
    const hoverDump =
      hoverChord?.java?.dump ??
      (hoverTs !== undefined && hasJava
        ? nearestByTs(procDumps, hoverTs)
        : undefined);
    const hoverNative =
      hoverChord?.native?.snap ??
      (hoverTs !== undefined && hasNative
        ? nearestByTs(nativeSnaps, hoverTs)
        : undefined);
    const hoverDumpBytes =
      hoverDump !== undefined ? javaHeapBytesByTs.get(hoverDump.ts) : undefined;

    const isInRange = (ts: time): boolean => {
      if (liveBaseTs === undefined || liveSelTs === undefined) return false;
      const lo = liveBaseTs < liveSelTs ? liveBaseTs : liveSelTs;
      const hi = liveBaseTs < liveSelTs ? liveSelTs : liveBaseTs;
      return ts >= lo && ts <= hi;
    };

    // Right live-value gutter readouts: drag-range > hover > resting selection
    const showHoverValues = hoverTs !== undefined && !isDragging;
    const showCompareValues = isDragRange || (isRangeMode && !showHoverValues);

    const rssGutterVal = showCompareValues
      ? {
          text:
            liveRssDelta !== undefined ? formatCompactDelta(liveRssDelta) : '—',
          cls: deltaModifierClass(liveRssDelta),
        }
      : showHoverValues
        ? {
            text:
              hoverRss !== undefined
                ? formatCompactBytes(hoverRss.totalRssSwap)
                : '—',
            cls: undefined,
          }
        : {
            text:
              liveSelRss !== undefined
                ? formatCompactBytes(liveSelRss.totalRssSwap)
                : '—',
            cls: undefined,
          };

    const smapsGutterVal = showCompareValues
      ? {
          text:
            liveSmapsDelta !== undefined
              ? formatCompactDelta(liveSmapsDelta)
              : '±0 MiB',
          cls: deltaModifierClass(liveSmapsDelta),
        }
      : showHoverValues
        ? {
            text:
              hoverSnap !== undefined
                ? formatCompactBytes(hoverSnap.total)
                : '—',
            cls: undefined,
          }
        : {
            text:
              liveSelSnap !== undefined
                ? formatCompactBytes(liveSelSnap.total)
                : '—',
            cls: undefined,
          };

    const javaGutterVal = showCompareValues
      ? {
          text:
            liveJavaDelta !== undefined
              ? formatCompactDelta(liveJavaDelta)
              : hasJavaRangeDelta &&
                  liveBaseDump !== undefined &&
                  liveSelDump !== undefined
                ? `#${procDumps.indexOf(liveBaseDump) + 1}→#${procDumps.indexOf(liveSelDump) + 1}`
                : '—',
          cls: deltaModifierClass(liveJavaDelta),
        }
      : showHoverValues
        ? {
            text:
              hoverDumpBytes !== undefined
                ? formatCompactBytes(hoverDumpBytes)
                : hoverDump !== undefined
                  ? `Dump #${procDumps.indexOf(hoverDump) + 1}`
                  : '—',
            cls: undefined,
          }
        : {
            text:
              liveSelJavaBytes !== undefined
                ? formatCompactBytes(liveSelJavaBytes)
                : liveSelDump !== undefined
                  ? `Dump #${procDumps.indexOf(liveSelDump) + 1}`
                  : '—',
            cls: undefined,
          };

    const nativeGutterVal = showCompareValues
      ? {
          text:
            liveNativeRangeDelta !== undefined
              ? formatCompactDelta(liveNativeRangeDelta)
              : '±0 MiB',
          cls: deltaModifierClass(liveNativeRangeDelta),
        }
      : showHoverValues
        ? {
            text:
              hoverNative !== undefined
                ? formatCompactDelta(hoverNative.deltaBytes)
                : '—',
            cls: deltaModifierClass(hoverNative?.deltaBytes),
          }
        : {
            text:
              liveSelNative !== undefined
                ? formatCompactDelta(liveSelNative.deltaBytes)
                : '—',
            cls: deltaModifierClass(liveSelNative?.deltaBytes),
          };

    const rightAxisCaption = showHoverValues
      ? `@ ${secOf(hoverTs)}`
      : showCompareValues
        ? 'Δ compare'
        : pinnedSingleTs !== undefined
          ? `@ ${secOf(pinnedSingleTs)}`
          : 'Latest';

    const gradId = `pf-memtl-rss-grad-${upid}`;
    const wellMidY = CONTENT_TOP + totalWellH / 2;

    const summaryItems: m.Children[] = [];
    if (isRangeMode && liveBaseTs !== undefined && liveSelTs !== undefined) {
      if (liveHeaderDelta !== undefined) {
        summaryItems.push(
          m(
            'span.pf-memtl-dock__summary-delta',
            {className: deltaModifierClass(liveHeaderDelta)},
            `Δ ${formatCompactDelta(liveHeaderDelta)}`,
          ),
        );
      } else {
        summaryItems.push(
          m(
            'span.pf-memtl-dock__summary-ts',
            `Δ ${secOf(liveBaseTs)} → ${secOf(liveSelTs)}`,
          ),
        );
      }
      if (
        hasSmapsRangeDelta &&
        liveBaseSnap !== undefined &&
        liveSelSnap !== undefined
      ) {
        summaryItems.push(
          m(
            'span.pf-memtl-dock__chip.pf-memtl-dock__chip--smaps',
            `● Smaps #${smaps.indexOf(liveBaseSnap) + 1}→#${smaps.indexOf(liveSelSnap) + 1}`,
          ),
        );
      }
      if (
        hasJavaRangeDelta &&
        liveBaseDump !== undefined &&
        liveSelDump !== undefined
      ) {
        summaryItems.push(
          m(
            'span.pf-memtl-dock__chip.pf-memtl-dock__chip--java',
            `◆ Java #${procDumps.indexOf(liveBaseDump) + 1}→#${procDumps.indexOf(liveSelDump) + 1}`,
          ),
        );
      }
      if (
        hasNativeRangeDelta &&
        liveBaseNative !== undefined &&
        liveSelNative !== undefined
      ) {
        summaryItems.push(
          m(
            'span.pf-memtl-dock__chip.pf-memtl-dock__chip--native',
            `▮ Native #${nativeSnaps.indexOf(liveBaseNative) + 1}→#${nativeSnaps.indexOf(liveSelNative) + 1}`,
          ),
        );
      }
    } else {
      if (liveSelSnap !== undefined) {
        summaryItems.push(
          m(
            'span.pf-memtl-dock__chip.pf-memtl-dock__chip--smaps',
            `● Smaps #${smaps.indexOf(liveSelSnap) + 1} (${formatCompactBytes(liveSelSnap.total)})`,
          ),
        );
      }
      if (liveSelDump !== undefined) {
        summaryItems.push(
          m(
            'span.pf-memtl-dock__chip.pf-memtl-dock__chip--java',
            `◆ Java #${procDumps.indexOf(liveSelDump) + 1}` +
              (liveSelJavaBytes !== undefined
                ? ` (${formatCompactBytes(liveSelJavaBytes)})`
                : ''),
          ),
        );
      }
      if (liveSelNative !== undefined) {
        summaryItems.push(
          m(
            'span.pf-memtl-dock__chip.pf-memtl-dock__chip--native',
            `▮ Native #${nativeSnaps.indexOf(liveSelNative) + 1}`,
          ),
        );
      }
      if (summaryItems.length === 0) {
        summaryItems.push(
          m('span.pf-memtl-dock__summary-empty', 'No captures recorded'),
        );
      }
    }

    return m('.pf-memtl-dock', [
      // Top mini control strip: presets + chord steppers + live summary badge
      m('.pf-memtl-dock__bar', [
        m('.pf-memtl-dock__controls', [
          m(Button, {
            label: 'Latest',
            compact: true,
            variant: ButtonVariant.Outlined,
            active: selection === undefined && !isDragRange,
            disabled: totalSamples === 0,
            tooltip: 'Jump to latest capture snapshot',
            onclick: () => onSelect(undefined),
          }),
          totalSamples > 0 &&
            m(Button, {
              label: 'First → Last Δ',
              icon: 'compare_arrows',
              compact: true,
              variant: ButtonVariant.Outlined,
              active: isFullSpanCompare,
              disabled: !canCompareFullSpan,
              tooltip: canCompareFullSpan
                ? 'Compare first capture against last capture'
                : 'Requires at least 2 captures at different timestamps',
              onclick: () => {
                if (
                  firstCaptureTs === undefined ||
                  lastCaptureTs === undefined ||
                  firstCaptureTs >= lastCaptureTs
                ) {
                  return;
                }
                onSelect({
                  kind: 'range',
                  base: firstCaptureTs,
                  sel: lastCaptureTs,
                });
                const lastDump = procDumps[procDumps.length - 1];
                if (lastDump !== undefined) {
                  onSelectDump?.(lastDump);
                }
              },
            }),
          chords.length > 0 &&
            m('.pf-memtl-dock__stepper', [
              m(ButtonGroup, [
                m(Button, {
                  icon: 'chevron_left',
                  compact: true,
                  variant: ButtonVariant.Outlined,
                  disabled: !canStepPrev,
                  tooltip: 'Previous aligned capture point',
                  onclick: () => {
                    if (canStepPrev) {
                      selectChord(chords[curChordIdx - 1]);
                    }
                  },
                }),
                m(Button, {
                  icon: 'chevron_right',
                  compact: true,
                  variant: ButtonVariant.Outlined,
                  disabled: !canStepNext,
                  tooltip: 'Next aligned capture point',
                  onclick: () => {
                    if (canStepNext) {
                      selectChord(chords[curChordIdx + 1]);
                    }
                  },
                }),
              ]),
              curChordIdx >= 0 &&
                m(
                  'span.pf-memtl-dock__step-count',
                  {title: 'Aligned capture point index'},
                  `${curChordIdx + 1}/${chords.length}`,
                ),
            ]),
        ]),

        m('.pf-memtl-dock__summary', [
          m(
            '.pf-memtl-dock__badge',
            {
              className: classNames(
                isRangeMode && 'pf-memtl-dock__badge--compare',
              ),
            },
            summaryItems,
          ),
          selection?.kind === 'range' &&
            m(Button, {
              label: 'Clear Δ',
              icon: 'close',
              compact: true,
              variant: ButtonVariant.Minimal,
              tooltip: 'Clear range comparison and return to latest',
              onclick: () => onSelect(undefined),
            }),
        ]),
      ]),

      // 3-Column Scrubber Body: Left Lane Labels | SVG Canvas | Right Values
      m('.pf-memtl-dock__body', [
        // Left label gutter
        m('.pf-memtl-dock__gutter.pf-memtl-dock__gutter--left', [
          hasRss &&
            m('.pf-memtl-lane-label.pf-memtl-lane-label--rss', [
              m('span.pf-memtl-lane-glyph.pf-memtl-lane-glyph--rss'),
              m('span', 'RSS+Swap'),
            ]),
          m('.pf-memtl-dock__capture-rows', [
            captureTracks.length === 0
              ? m('.pf-memtl-lane-label.pf-memtl-lane-label--empty', 'Captures')
              : captureTracks.map((src) => {
                  if (src === 'smaps') {
                    return m(
                      '.pf-memtl-lane-label.pf-memtl-lane-label--smaps',
                      {key: 'lbl-smaps'},
                      [
                        m(
                          'span.pf-memtl-lane-glyph.pf-memtl-lane-glyph--smaps',
                        ),
                        m('span', 'Smaps'),
                      ],
                    );
                  }
                  if (src === 'java') {
                    return m(
                      '.pf-memtl-lane-label.pf-memtl-lane-label--java',
                      {key: 'lbl-java'},
                      [
                        m('span.pf-memtl-lane-glyph.pf-memtl-lane-glyph--java'),
                        m('span', 'Java'),
                      ],
                    );
                  }
                  return m(
                    '.pf-memtl-lane-label.pf-memtl-lane-label--native',
                    {key: 'lbl-native'},
                    [
                      m('span.pf-memtl-lane-glyph.pf-memtl-lane-glyph--native'),
                      m('span', 'Native'),
                    ],
                  );
                }),
          ]),
        ]),

        // Center SVG Scrubber Canvas
        m('.pf-memtl__canvas-wrap', [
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
              ondblclick: () => onSelect(undefined),
            },
            [
              hasRss &&
                m('defs', [
                  m(
                    'linearGradient',
                    {id: gradId, x1: '0', y1: '0', x2: '0', y2: '1'},
                    [
                      m('stop.pf-memtl__rss-grad-start', {offset: '0%'}),
                      m('stop.pf-memtl__rss-grad-end', {offset: '100%'}),
                    ],
                  ),
                ]),

              // Top RSS + Swap lane backdrop
              hasRss &&
                m('rect.pf-memtl__track-bg.pf-memtl__track-bg--rss', {
                  x: PAD_X,
                  y: rssTop,
                  width: plotW,
                  height: RSS_LANE_H,
                  rx: 6,
                }),

              // Captures lane backdrop
              m('rect.pf-memtl__track-bg.pf-memtl__track-bg--captures', {
                x: PAD_X,
                y: capturesTop,
                width: plotW,
                height: capturesH,
                rx: 6,
              }),

              // Subtle internal vertical time gridlines
              xTicks.slice(1, -1).map((t, i) =>
                m('g', {key: `vg-${i}`}, [
                  hasRss &&
                    m('line.pf-memtl__vgrid', {
                      x1: t.x,
                      y1: rssTop + 2,
                      x2: t.x,
                      y2: rssBottom - 2,
                    }),
                  m('line.pf-memtl__vgrid', {
                    x1: t.x,
                    y1: capturesTop + 2,
                    x2: t.x,
                    y2: capturesBottom - 2,
                  }),
                ]),
              ),

              // Top RSS + Swap step-area sparkline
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
                    {x: PAD_X + 6, y: rssTop + 11},
                    `Peak ${formatCompactBytes(rssMaxBytes)}`,
                  ),
                  liveBaseTs !== undefined &&
                    liveBaseRss !== undefined &&
                    m(
                      'circle.pf-memtl__rss-marker.pf-memtl__rss-marker--base',
                      {
                        cx: xOfTs(liveBaseTs),
                        cy: yOfRss(liveBaseRss.totalRssSwap),
                        r: 3.4,
                      },
                    ),
                  liveSelRss !== undefined &&
                    m('circle.pf-memtl__rss-marker.pf-memtl__rss-marker--sel', {
                      cx: xOfTs(liveSelTs ?? pinnedSingleTs ?? liveSelRss.ts),
                      cy: yOfRss(liveSelRss.totalRssSwap),
                      r: 3.4,
                    }),
                ]),

              // Capture sub-row rails
              m(
                'g.pf-memtl__strip',
                {
                  class: classNames(
                    totalSamples === 0 && 'pf-memtl__track--empty',
                  ),
                },
                [
                  smapsY !== undefined &&
                    m('line.pf-memtl__track-rail', {
                      x1: PAD_X + 6,
                      y1: smapsY,
                      x2: PAD_X + plotW - 6,
                      y2: smapsY,
                    }),
                  javaY !== undefined &&
                    m('line.pf-memtl__track-rail', {
                      x1: PAD_X + 6,
                      y1: javaY,
                      x2: PAD_X + plotW - 6,
                      y2: javaY,
                    }),
                  nativeY !== undefined &&
                    m('line.pf-memtl__track-rail', {
                      x1: PAD_X + 6,
                      y1: nativeY,
                      x2: PAD_X + plotW - 6,
                      y2: nativeY,
                    }),
                  totalSamples === 0 &&
                    m(
                      'text.pf-memtl__track-empty-msg',
                      {x: PAD_X + plotW / 2, y: capturesMidY + 3.5},
                      'No snapshots captured for this process',
                    ),
                ],
              ),

              // Shaded range selection curtain spanning both bands
              liveRange !== undefined &&
                m('rect.pf-memtl__curtain', {
                  x: liveRange.x1,
                  y: CONTENT_TOP,
                  width: Math.max(2, liveRange.x2 - liveRange.x1),
                  height: totalWellH,
                  rx: 4,
                }),

              // Vertical Alignment Constellation Stems connecting aligned
              // Smaps / Java / Native captures into unified chords
              m(
                'g.pf-memtl__stems',
                (() => {
                  const stems: m.Child[] = [];
                  for (const c of chords) {
                    if (c.sourceCount < 2) continue;
                    const pts: Array<{readonly x: number; readonly y: number}> =
                      [];
                    if (c.smaps !== undefined && smapsY !== undefined) {
                      pts.push({x: xOfTs(c.smaps.snap.ts), y: smapsY});
                    }
                    if (c.java !== undefined && javaY !== undefined) {
                      pts.push({x: xOfTs(c.java.dump.ts), y: javaY});
                    }
                    if (c.native !== undefined && nativeY !== undefined) {
                      pts.push({x: xOfTs(c.native.snap.ts), y: nativeY});
                    }
                    if (pts.length < 2) continue;

                    let endHits = 0;
                    let baseHits = 0;
                    if (c.smaps !== undefined) {
                      if (liveSelSnap?.ts === c.smaps.snap.ts) endHits++;
                      if (
                        hasSmapsRangeDelta &&
                        liveBaseSnap?.ts === c.smaps.snap.ts
                      ) {
                        baseHits++;
                      }
                    }
                    if (c.java !== undefined) {
                      if (liveSelDump?.ts === c.java.dump.ts) endHits++;
                      if (
                        hasJavaRangeDelta &&
                        liveBaseDump?.ts === c.java.dump.ts
                      ) {
                        baseHits++;
                      }
                    }
                    if (c.native !== undefined) {
                      if (liveSelNative?.ts === c.native.snap.ts) endHits++;
                      if (
                        hasNativeRangeDelta &&
                        liveBaseNative?.ts === c.native.snap.ts
                      ) {
                        baseHits++;
                      }
                    }

                    const isChordSel = endHits >= 2;
                    const isChordBase = !isChordSel && baseHits >= 2;
                    const isChordHovered =
                      hoverChord !== undefined && hoverChord.id === c.id;
                    const isChordInRange =
                      isInRange(c.minTs) || isInRange(c.maxTs);
                    const pointsAttr = pts
                      .map((p) => `${p.x.toFixed(1)},${p.y.toFixed(1)}`)
                      .join(' ');

                    stems.push(
                      m(
                        'g.pf-memtl__constellation',
                        {
                          key: c.id,
                          class: classNames(
                            isChordSel && 'pf-memtl__constellation--sel',
                            isChordBase && 'pf-memtl__constellation--base',
                            isChordHovered &&
                              'pf-memtl__constellation--hovered',
                            isChordInRange &&
                              'pf-memtl__constellation--in-range',
                          ),
                        },
                        [
                          (isChordSel || isChordBase || isChordHovered) &&
                            m('polyline.pf-memtl__stem-glow', {
                              points: pointsAttr,
                            }),
                          m('polyline.pf-memtl__stem', {
                            points: pointsAttr,
                          }),
                        ],
                      ),
                    );
                  }
                  return stems;
                })(),
              ),

              // Per-rail resolved diff / cumulative span bars
              m('g.pf-memtl__diff-spans', [
                hasSmapsRangeDelta &&
                  liveBaseSnap !== undefined &&
                  liveSelSnap !== undefined &&
                  smapsY !== undefined &&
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
                  javaY !== undefined &&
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
                  nativeY !== undefined &&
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

              // Pinned single-snapshot vertical pin hairline
              pinnedSingleTs !== undefined &&
                liveRange === undefined &&
                m('line.pf-memtl__pin-line', {
                  x1: xOfTs(pinnedSingleTs),
                  y1: CONTENT_TOP,
                  x2: xOfTs(pinnedSingleTs),
                  y2: capturesBottom,
                }),

              // Native heapprofd pills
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
                    const w = isSelected ? 5.5 : isHovered ? 4.5 : 3.5;
                    const h = isSelected ? 11 : isHovered ? 9 : 7;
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

              // Smaps circular pins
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
                    const r = isSelected ? 4.8 : isHovered ? 4 : 3.2;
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
                          r: isSelected ? 1.7 : isHovered ? 1.3 : 1,
                        }),
                        m(
                          'title',
                          `Smaps #${i + 1} · t=${secOf(s.ts)} · ${formatBytes(s.total)}`,
                        ),
                      ],
                    );
                  }),

              // Java Heap Dump faceted diamonds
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
                    const r = isSelected ? 6 : isHovered ? 5 : 4;
                    const pts = `${x},${javaY - r} ${x + r},${javaY} ${x},${javaY + r} ${x - r},${javaY}`;
                    const ringR = r + 2.5;
                    const ringPts = `${x},${javaY - ringR} ${x + ringR},${javaY} ${x},${javaY + ringR} ${x - ringR},${javaY}`;
                    const innerR = r * 0.36;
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

              // Range Selection Edges + Tactile Handles
              liveRange !== undefined &&
                m('g.pf-memtl__selection', [
                  m('line.pf-memtl__edge.pf-memtl__edge--base', {
                    x1: liveRange.x1,
                    y1: CONTENT_TOP - 1,
                    x2: liveRange.x1,
                    y2: capturesBottom + 1,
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
                          x: liveRange.x1 - 4.5,
                          y: wellMidY - 11,
                          width: 9,
                          height: 22,
                          rx: 3.5,
                        }),
                        m('line.pf-memtl__handle-grip', {
                          x1: liveRange.x1,
                          y1: wellMidY - 5,
                          x2: liveRange.x1,
                          y2: wellMidY + 5,
                        }),
                      ],
                    ),
                  m('line.pf-memtl__edge.pf-memtl__edge--sel', {
                    x1: liveRange.x2,
                    y1: CONTENT_TOP - 1,
                    x2: liveRange.x2,
                    y2: capturesBottom + 1,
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
                          x: liveRange.x2 - 4.5,
                          y: wellMidY - 11,
                          width: 9,
                          height: 22,
                          rx: 3.5,
                        }),
                        m('line.pf-memtl__handle-grip', {
                          x1: liveRange.x2,
                          y1: wellMidY - 5,
                          x2: liveRange.x2,
                          y2: wellMidY + 5,
                        }),
                      ],
                    ),
                ]),

              // Hover crosshair + RSS dot
              hoverX !== undefined &&
                m('g', [
                  m('line.pf-memtl__crosshair', {
                    x1: hoverX,
                    y1: CONTENT_TOP,
                    x2: hoverX,
                    y2: capturesBottom,
                  }),
                  hasRss &&
                    hoverRss !== undefined &&
                    m('circle.pf-memtl__rss-dot', {
                      cx: hoverX,
                      cy: yOfRss(hoverRss.totalRssSwap),
                      r: 3.5,
                    }),
                ]),

              // Flush-aligned time tick labels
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

          // Compact floating hover / live-drag HUD below the scrubber canvas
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
                    {className: deltaModifierClass(liveHeaderDelta)},
                    formatCompactDelta(liveHeaderDelta),
                  ),
              ])
            : hoverTs !== undefined &&
              hoverRss !== undefined &&
              (() => {
                const details: string[] = [];
                if (hoverRss.anonSwap !== undefined) {
                  details.push(`Anon ${formatCompactBytes(hoverRss.anonSwap)}`);
                }
                if (hoverRss.fileBytes !== undefined) {
                  details.push(
                    `File ${formatCompactBytes(hoverRss.fileBytes)}`,
                  );
                }
                if (
                  hoverRss.swapBytes !== undefined &&
                  hoverRss.swapBytes > 0
                ) {
                  details.push(
                    `Swap ${formatCompactBytes(hoverRss.swapBytes)}`,
                  );
                }
                if (details.length === 0 && hoverChord === undefined) {
                  return undefined;
                }
                return m('.pf-memtl__hud', [
                  m('span.pf-memtl__hud-ts', `t=${secOf(hoverTs)}`),
                  hoverChord !== undefined &&
                    hoverChord.sourceCount >= 2 &&
                    m(
                      'span.pf-memtl__hud-aligned',
                      `Aligned ×${hoverChord.sourceCount}`,
                    ),
                  details.length > 0 &&
                    m('span.pf-memtl__hud-rss', details.join(' · ')),
                ]);
              })(),
        ]),

        // Right live-value gutter (updates live on hover, drag, or selection)
        m(
          '.pf-memtl-dock__gutter.pf-memtl-dock__gutter--right',
          {
            className: classNames(
              showHoverValues && 'pf-memtl-dock__gutter--hovering',
              showCompareValues && 'pf-memtl-dock__gutter--comparing',
            ),
          },
          [
            hasRss &&
              m(
                '.pf-memtl-lane-val.pf-memtl-lane-val--rss',
                {className: rssGutterVal.cls},
                rssGutterVal.text,
              ),
            m('.pf-memtl-dock__capture-rows', [
              captureTracks.length === 0
                ? m('.pf-memtl-lane-val.pf-memtl-lane-val--empty', '—')
                : captureTracks.map((src) => {
                    if (src === 'smaps') {
                      return m(
                        '.pf-memtl-lane-val.pf-memtl-lane-val--smaps',
                        {key: 'val-smaps', className: smapsGutterVal.cls},
                        smapsGutterVal.text,
                      );
                    }
                    if (src === 'java') {
                      return m(
                        '.pf-memtl-lane-val.pf-memtl-lane-val--java',
                        {key: 'val-java', className: javaGutterVal.cls},
                        javaGutterVal.text,
                      );
                    }
                    return m(
                      '.pf-memtl-lane-val.pf-memtl-lane-val--native',
                      {key: 'val-native', className: nativeGutterVal.cls},
                      nativeGutterVal.text,
                    );
                  }),
            ]),
            m('.pf-memtl-lane-meta', rightAxisCaption),
          ],
        ),
      ]),
    ]);
  }
}
