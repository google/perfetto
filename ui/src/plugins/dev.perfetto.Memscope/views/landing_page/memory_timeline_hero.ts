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

// Integrated Interactive Memory Timeline strip: full-width process RSS + Swap
// counter curve above a compact staggered sample-sprite strip (Smaps, Java
// Heap, Native) on one shared time axis. Drag anywhere across the timeline to
// select a [base → sel] time range and switch pages below into Δ mode; click
// any sprite to pin.

import m from 'mithril';
import {AsyncMemo} from '../../../../base/async_memo';
import {classNames} from '../../../../base/classnames';
import {Time, type time} from '../../../../base/time';
import type {Trace} from '../../../../public/trace';
import {LONG, NUM, STR} from '../../../../trace_processor/query_result';
import {Button, ButtonVariant} from '../../../../widgets/button';
import type {HeapDump} from './java_heap/types';
import {deltaColor, formatBytes, formatDelta} from './mem_format';
import {type MemSelection, nearestByTs} from './selection';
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

// Latest item in a ts-ascending array with `item.ts <= ts`, or the last item
// when `ts` is undefined. Mirrors heapprofd's `a.ts <= selTs` window bound.
function lastAtOrBefore<T extends {readonly ts: time}>(
  items: ReadonlyArray<T>,
  ts?: time,
): T | undefined {
  if (items.length === 0) return undefined;
  if (ts === undefined) return items[items.length - 1];
  const first = items[0];
  if (first === undefined || ts < first.ts) return undefined;
  let lo = 0;
  let hi = items.length - 1;
  while (lo < hi) {
    const mid = (lo + hi + 1) >> 1;
    const it = items[mid];
    if (it !== undefined && it.ts <= ts) {
      lo = mid;
    } else {
      hi = mid - 1;
    }
  }
  return items[lo];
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

  // 3. Optional Java heap size per dump (for rich tooltips / hover HUD)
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

  // 4. Optional process RSS + Swap counter series (drawn above sample strip)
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
  readonly activeDump: HeapDump | null;
  readonly selection?: MemSelection;
  readonly onSelect: (selection: MemSelection | undefined) => void;
  readonly onSelectDump?: (dump: HeapDump) => void;
  // Optional pre-loaded timeline data (bypasses SQL queries; used by fixtures).
  readonly data?: HeroTimelineData;
}

const PAD_X = 6;
const CONTENT_TOP = 2;
const WELL_H = 44;
const RSS_BAND_H = 23;
const RSS_INNER_PAD_Y = 3;
const DRAG_THRESHOLD_PX = 6;

type DragMode = 'range' | 'resize-base' | 'resize-sel';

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
  private containerWidth = 520;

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

    const smaps = data?.smaps ?? [];
    const nativeSnaps = data?.nativeSnaps ?? [];
    const javaHeapBytesByTs =
      data?.javaHeapBytesByTs ?? new Map<bigint, number>();
    const rssPoints = data?.rssPoints ?? [];
    const rssPlotPoints = data?.rssPlotPoints ?? [];
    const rssMaxBytes = data?.rssMaxBytes ?? 0;
    const hasRss = rssPlotPoints.length > 0 && rssMaxBytes > 0;
    const totalSamples = smaps.length + procDumps.length + nativeSnaps.length;

    const rssTop = CONTENT_TOP;
    const rssBottom = rssTop + RSS_BAND_H;
    const stripTop = hasRss ? rssBottom : CONTENT_TOP;
    const stripBottom = CONTENT_TOP + WELL_H;
    const smapsY = hasRss ? stripTop + 4 : CONTENT_TOP + 10;
    const javaY = hasRss ? stripTop + 10.5 : CONTENT_TOP + 22;
    const nativeY = hasRss ? stripTop + 17 : CONTENT_TOP + 34;
    const stripMidY = javaY;
    const axisY = stripBottom + 11;
    const svgHeight = axisY + 2;

    const traceStart = trace.traceInfo.start;
    const traceEnd = trace.traceInfo.end;
    const spanNs = Math.max(1, Number(traceEnd - traceStart));
    const durationS = spanNs / 1e9;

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

    // Sorted, deduplicated dump/sample timestamps across Smaps, Java, and
    // Native so range creation and handle resizing snap cleanly to actual dump
    // points rather than landing on empty space between dumps.
    const snapTsSet = new Set<bigint>();
    for (const s of smaps) snapTsSet.add(s.ts);
    for (const d of procDumps) snapTsSet.add(d.ts);
    for (const n of nativeSnaps) snapTsSet.add(n.ts);
    const snapPoints: ReadonlyArray<{readonly ts: time}> = Array.from(snapTsSet)
      .sort((a, b) => (a < b ? -1 : a > b ? 1 : 0))
      .map((ts) => ({ts: Time.fromRaw(ts)}));

    const snapTsOfX = (x: number): time => {
      const raw = tsOfX(x);
      if (snapPoints.length === 0) return raw;
      return nearestByTs(snapPoints, raw)?.ts ?? raw;
    };

    // Active range or live drag preview coordinates (snapped to dump points).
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
      const tA = this.dragAnchorTs ?? snapTsOfX(this.dragAnchorX);
      const tB = snapTsOfX(this.dragCurrentX);
      dragBaseTs = tA <= tB ? tA : tB;
      dragSelTs = tA <= tB ? tB : tA;
    }

    const liveRange =
      isDragRange && dragBaseTs !== undefined && dragSelTs !== undefined
        ? {
            x1: xOfTs(dragBaseTs),
            x2: xOfTs(dragSelTs),
          }
        : selection?.base !== undefined
          ? {
              x1: Math.min(xOfTs(selection.base), xOfTs(selection.sel)),
              x2: Math.max(xOfTs(selection.base), xOfTs(selection.sel)),
            }
          : undefined;

    const liveBaseTs = isDragRange ? dragBaseTs : selection?.base;
    const liveSelTs = isDragRange ? dragSelTs : selection?.sel;

    const liveBaseSnap =
      liveBaseTs !== undefined && smaps.length > 0
        ? nearestByTs(smaps, liveBaseTs)
        : undefined;
    const liveSelSnap =
      liveSelTs !== undefined && smaps.length > 0
        ? nearestByTs(smaps, liveSelTs)
        : smaps[smaps.length - 1];

    const hasSmapsRangeDelta =
      liveBaseSnap !== undefined &&
      liveSelSnap !== undefined &&
      liveBaseSnap.ts !== liveSelSnap.ts;
    const liveSmapsDelta = hasSmapsRangeDelta
      ? liveSelSnap.total - liveBaseSnap.total
      : undefined;

    // Resolved Java heap dump endpoints matching JavaSection / BitmapsSection.
    const liveBaseDump =
      liveBaseTs !== undefined && procDumps.length > 0
        ? nearestByTs(procDumps, liveBaseTs)
        : undefined;
    const liveSelDump =
      liveSelTs !== undefined && procDumps.length > 0
        ? nearestByTs(procDumps, liveSelTs)
        : (activeDump ?? procDumps[procDumps.length - 1]);
    const hasJavaRangeDelta =
      liveBaseDump !== undefined &&
      liveSelDump !== undefined &&
      liveBaseDump.ts !== liveSelDump.ts;

    // Resolved Native heapprofd endpoints matching NativeSection /
    // NativeFlamegraphView.
    const liveBaseNative =
      liveBaseTs !== undefined
        ? lastAtOrBefore(nativeSnaps, liveBaseTs)
        : undefined;
    const liveSelNative = lastAtOrBefore(nativeSnaps, liveSelTs);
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
    const liveHeaderDelta = liveSmapsDelta ?? liveRssDelta;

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

      if (
        mode !== 'range' ||
        Math.abs(currentX - anchorX) >= DRAG_THRESHOLD_PX
      ) {
        const tA = anchorTs ?? snapTsOfX(anchorX);
        const tB = snapTsOfX(currentX);
        const tBase = tA <= tB ? tA : tB;
        const tSel = tA <= tB ? tB : tA;
        if (tBase === tSel) {
          onSelect({sel: tSel});
        } else {
          onSelect({base: tBase, sel: tSel});
        }
        if (procDumps.length > 0 && onSelectDump !== undefined) {
          const nearestDump = nearestByTs(procDumps, tSel);
          if (nearestDump !== undefined) onSelectDump(nearestDump);
        }
        return;
      }

      // Click: prefer the sprite sub-row closest to Y inside the strip.
      const clickX = this.dragCurrentX;
      const clickY = e.clientY - svg.getBoundingClientRect().top;
      const clickTs = tsOfX(clickX);

      if (clickY >= stripTop && clickY <= stripBottom) {
        const dSmaps = Math.abs(clickY - smapsY);
        const dJava = Math.abs(clickY - javaY);
        const dNative = Math.abs(clickY - nativeY);
        if (dJava <= dSmaps && dJava <= dNative && procDumps.length > 0) {
          const d = nearestByTs(procDumps, clickTs);
          if (d !== undefined && Math.abs(xOfTs(d.ts) - clickX) <= 14) {
            onSelect({sel: d.ts});
            onSelectDump?.(d);
            return;
          }
        } else if (dSmaps <= dJava && dSmaps <= dNative && smaps.length > 0) {
          const s = nearestByTs(smaps, clickTs);
          if (s !== undefined && Math.abs(xOfTs(s.ts) - clickX) <= 14) {
            onSelect({sel: s.ts});
            if (procDumps.length > 0 && onSelectDump !== undefined) {
              const d = nearestByTs(procDumps, s.ts);
              if (d !== undefined) onSelectDump(d);
            }
            return;
          }
        } else if (nativeSnaps.length > 0) {
          const n = nearestByTs(nativeSnaps, clickTs);
          if (n !== undefined && Math.abs(xOfTs(n.ts) - clickX) <= 14) {
            onSelect({sel: n.ts});
            return;
          }
        }
      }

      const candidates: {ts: time; dump?: HeapDump}[] = [
        ...smaps.map((s) => ({ts: s.ts})),
        ...procDumps.map((d) => ({ts: d.ts, dump: d})),
        ...nativeSnaps.map((n) => ({ts: n.ts})),
      ];
      const nearest = nearestByTs(candidates, clickTs);
      const targetTs = nearest?.ts ?? clickTs;
      onSelect({sel: targetTs});
      if (nearest?.dump !== undefined) {
        onSelectDump?.(nearest.dump);
      } else if (procDumps.length > 0 && onSelectDump !== undefined) {
        const d = nearestByTs(procDumps, targetTs);
        if (d !== undefined) onSelectDump(d);
      }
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
    const pickNear = <T extends {readonly ts: time}>(
      items: ReadonlyArray<T>,
      radiusPx: number,
    ): T | undefined => {
      if (hoverX === undefined || hoverTs === undefined || items.length === 0) {
        return undefined;
      }
      const nearest = nearestByTs(items, hoverTs);
      if (nearest === undefined) return undefined;
      return Math.abs(xOfTs(nearest.ts) - hoverX) <= radiusPx
        ? nearest
        : undefined;
    };
    const hoverSnap = pickNear(smaps, 12);
    const hoverDump = pickNear(procDumps, 14);
    const hoverNative = pickNear(nativeSnaps, 10);
    const hoverDumpBytes =
      hoverDump !== undefined ? javaHeapBytesByTs.get(hoverDump.ts) : undefined;

    const isComparing = selection?.base !== undefined;
    const isInRange = (ts: time): boolean => {
      if (liveBaseTs === undefined || liveSelTs === undefined) return false;
      const lo = liveBaseTs < liveSelTs ? liveBaseTs : liveSelTs;
      const hi = liveBaseTs < liveSelTs ? liveSelTs : liveBaseTs;
      return ts >= lo && ts <= hi;
    };

    const gradId = `pf-memtl-rss-grad-${upid}`;
    const wellMidY = CONTENT_TOP + WELL_H / 2;

    return m('.pf-memtl-inline', [
      data === undefined
        ? m('.pf-memtl-inline__loading', 'Loading timeline…')
        : m('.pf-memtl__canvas-wrap', [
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

                // Unified recessed timeline capsule
                m('rect.pf-memtl__track-bg', {
                  x: PAD_X,
                  y: CONTENT_TOP,
                  width: plotW,
                  height: WELL_H,
                  rx: 6,
                }),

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
                      {x: PAD_X + 5, y: rssTop + 10},
                      formatBytes(rssMaxBytes),
                    ),
                    m('line.pf-memtl__band-sep', {
                      x1: PAD_X + 1,
                      y1: rssBottom,
                      x2: PAD_X + plotW - 1,
                      y2: rssBottom,
                    }),
                  ]),

                // Staggered 3-height sample rails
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
                        {x: PAD_X + plotW / 2, y: stripMidY + 3},
                        'No snapshots',
                      ),
                  ],
                ),

                // Subtle internal vertical time gridlines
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

                // Per-strip resolved diff / cumulative spans showing the
                // exact endpoints being compared on Smaps, Java, and Native.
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

                // Native heapprofd capsules (bottom sub-row; paint active/base
                // markers on top so dense neighbors never obscure them)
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
                    const w = isSelected ? 5 : isHovered ? 4 : 3;
                    const h = isSelected ? 10 : isHovered ? 7.5 : 5.5;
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
                        isSelected &&
                          m('rect.pf-memtl__marker-ring', {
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

                // Smaps circular pins (top sub-row; paint active/base on top)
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
                    const r = isSelected ? 4.5 : isHovered ? 3.6 : 2.6;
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
                        isSelected &&
                          m('circle.pf-memtl__marker-ring', {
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
                          r: isSelected ? 1.6 : isHovered ? 1.2 : 0.85,
                        }),
                        m(
                          'title',
                          `Smaps #${i + 1} · t=${secOf(s.ts)} · ${formatBytes(s.total)}`,
                        ),
                      ],
                    );
                  }),

                // Java Heap Dump faceted diamonds (middle sub-row; paint
                // active/base on top)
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
                    const r = isSelected ? 5.6 : isHovered ? 4.4 : 3.3;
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
                        isSelected &&
                          m('polygon.pf-memtl__marker-ring', {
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

                // Single-point active selection playhead (pinned or default latest)
                !isDragRange &&
                  liveRange === undefined &&
                  (() => {
                    const pinTs =
                      selection?.sel ??
                      liveSelSnap?.ts ??
                      liveSelDump?.ts ??
                      liveSelNative?.ts;
                    if (pinTs === undefined) return undefined;
                    const px = xOfTs(pinTs);
                    const isDefault = selection === undefined;
                    const caretTop = CONTENT_TOP - 2;
                    const caretPts = `${px - 4.5},${caretTop} ${px + 4.5},${caretTop} ${px},${caretTop + 5}`;
                    return m(
                      'g.pf-memtl__pin-line',
                      {
                        class: classNames(
                          isDefault && 'pf-memtl__pin-line--default',
                        ),
                      },
                      [
                        m('line.pf-memtl__pin-glow', {
                          x1: px,
                          y1: CONTENT_TOP,
                          x2: px,
                          y2: stripBottom,
                        }),
                        m('line.pf-memtl__pin-stem', {
                          x1: px,
                          y1: CONTENT_TOP,
                          x2: px,
                          y2: stripBottom + 1,
                        }),
                        m('polygon.pf-memtl__pin-caret', {points: caretPts}),
                      ],
                    );
                  })(),

                // Range Selection Edges + Compact Tactile Handles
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
                      y1: CONTENT_TOP,
                      x2: hoverX,
                      y2: stripBottom,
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

            // Floating glass hover / live-drag HUD below the bar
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
                      {style: {color: deltaColor(liveHeaderDelta)}},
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

      // Compact status / action column right beside the canvas
      totalSamples > 0 &&
        m('.pf-memtl-inline__side', [
          this.renderHeaderStatus({
            isComparing,
            selection,
            smaps,
            procDumps,
            nativeSnaps,
            liveBaseSnap,
            liveSelSnap,
            liveBaseDump,
            liveSelDump,
            liveBaseNative,
            liveSelNative,
            liveHeaderDelta,
            secOf,
            onClear: () => onSelect(undefined),
          }),
        ]),
    ]);
  }

  private renderHeaderStatus(opts: {
    readonly isComparing: boolean;
    readonly selection?: MemSelection;
    readonly smaps: ReadonlyArray<SmapsSnap>;
    readonly procDumps: ReadonlyArray<HeapDump>;
    readonly nativeSnaps: ReadonlyArray<NativeSnap>;
    readonly liveBaseSnap?: SmapsSnap;
    readonly liveSelSnap?: SmapsSnap;
    readonly liveBaseDump?: HeapDump;
    readonly liveSelDump?: HeapDump;
    readonly liveBaseNative?: NativeSnap;
    readonly liveSelNative?: NativeSnap;
    readonly liveHeaderDelta?: number;
    readonly secOf: (ts: time) => string;
    readonly onClear: () => void;
  }): m.Children {
    const {
      isComparing,
      selection,
      smaps,
      procDumps,
      nativeSnaps,
      liveBaseSnap,
      liveSelSnap,
      liveBaseDump,
      liveSelDump,
      liveBaseNative,
      liveSelNative,
      liveHeaderDelta,
      secOf,
      onClear,
    } = opts;

    const tags: m.Child[] = [];
    if (smaps.length > 0 && liveSelSnap !== undefined) {
      const selIdx = smaps.indexOf(liveSelSnap) + 1;
      const baseIdx =
        isComparing &&
        liveBaseSnap !== undefined &&
        liveBaseSnap.ts !== liveSelSnap.ts
          ? smaps.indexOf(liveBaseSnap) + 1
          : undefined;
      tags.push(
        m(
          'span.pf-memtl__pin-tag.pf-memtl__pin-tag--smaps',
          {title: `Active smaps snapshot (${selIdx} of ${smaps.length})`},
          baseIdx !== undefined
            ? `● #${baseIdx}→#${selIdx}`
            : `● #${selIdx}/${smaps.length}`,
        ),
      );
    }
    if (procDumps.length > 0 && liveSelDump !== undefined) {
      const selIdx = procDumps.indexOf(liveSelDump) + 1;
      const baseIdx =
        isComparing &&
        liveBaseDump !== undefined &&
        liveBaseDump.ts !== liveSelDump.ts
          ? procDumps.indexOf(liveBaseDump) + 1
          : undefined;
      tags.push(
        m(
          'span.pf-memtl__pin-tag.pf-memtl__pin-tag--java',
          {title: `Active Java heap dump (${selIdx} of ${procDumps.length})`},
          baseIdx !== undefined
            ? `◆ #${baseIdx}→#${selIdx}`
            : `◆ #${selIdx}/${procDumps.length}`,
        ),
      );
    }
    if (nativeSnaps.length > 0 && liveSelNative !== undefined) {
      const selIdx = nativeSnaps.indexOf(liveSelNative) + 1;
      const baseIdx =
        isComparing &&
        liveBaseNative !== undefined &&
        liveBaseNative.ts !== liveSelNative.ts
          ? nativeSnaps.indexOf(liveBaseNative) + 1
          : undefined;
      tags.push(
        m(
          'span.pf-memtl__pin-tag.pf-memtl__pin-tag--native',
          {
            title: `Active native profile sample (${selIdx} of ${nativeSnaps.length})`,
          },
          baseIdx !== undefined
            ? `▮ #${baseIdx}→#${selIdx}`
            : `▮ #${selIdx}/${nativeSnaps.length}`,
        ),
      );
    }

    const activeTs =
      selection?.sel ?? liveSelSnap?.ts ?? liveSelDump?.ts ?? liveSelNative?.ts;

    return m('.pf-memtl__status-controls', [
      m(
        '.pf-memtl__pin-badge',
        {
          className: classNames(
            isComparing && 'pf-memtl__pin-badge--comparing',
          ),
        },
        [
          isComparing && selection?.base !== undefined
            ? m(
                'span.pf-memtl__pin-ts',
                `Δ ${secOf(selection.base)}→${secOf(selection.sel)}`,
              )
            : activeTs !== undefined &&
              m('span.pf-memtl__pin-ts', `t=${secOf(activeTs)}`),
          isComparing &&
            liveHeaderDelta !== undefined &&
            m(
              'span.pf-memtl__delta-badge-val',
              {style: {color: deltaColor(liveHeaderDelta)}},
              formatDelta(liveHeaderDelta),
            ),
          tags,
        ],
      ),
      selection !== undefined &&
        m(Button, {
          icon: 'close',
          title: isComparing ? 'Clear range' : 'Reset selection',
          variant: ButtonVariant.Minimal,
          compact: true,
          onclick: onClear,
        }),
    ]);
  }
}
