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

// The top-level "trace overview" billboard: headline memory stat cards for one
// process (Peak / Anon RSS, memory Δ + trend, and DMA Buffer RSS when present).
// Uptime and OOM score live in the top process header bar beside the process
// selector.

import m from 'mithril';
import {AsyncMemo} from '../../../../../base/async_memo';
import {Time, type time} from '../../../../../base/time';
import type {Trace} from '../../../../../public/trace';
import {LONG, NUM, NUM_NULL} from '../../../../../trace_processor/query_result';
import {BillboardStrip} from '../../../components/billboard';
import {deltaText, formatBytes, formatDelta, statCard} from '../mem_format';
import {nearestByTs} from '../selection';

// Process memory stats from heap-graph dumps (useful on heap-dump-only
// traces without smaps, and for DMA-BUF RSS), ts-sorted ascending.
interface DumpMemStat {
  readonly ts: time;
  readonly anonRssAndSwapSize?: number;
  readonly dmabufRssSize?: number;
}

// Per-snapshot total anon+swap (smaps), ts-sorted across the whole trace.
type AnonSwapSeries = readonly {ts: time; total: number}[];

async function loadDumpMemStats(
  trace: Trace,
  upid: number,
): Promise<readonly DumpMemStat[]> {
  try {
    await trace.engine.query(
      'INCLUDE PERFETTO MODULE android.memory.heap_graph.heap_graph_stats;',
    );
    const res = await trace.engine.query(`
      SELECT
        s.graph_sample_ts AS ts,
        s.anon_rss_and_swap_size AS anon_rss_and_swap_size,
        s.dmabuf_rss_size AS dmabuf_rss_size
      FROM android_heap_graph_stats s
      WHERE s.upid = ${upid}
      ORDER BY s.graph_sample_ts ASC
    `);
    const rows: DumpMemStat[] = [];
    for (
      const it = res.iter({
        ts: LONG,
        anon_rss_and_swap_size: NUM_NULL,
        dmabuf_rss_size: NUM_NULL,
      });
      it.valid();
      it.next()
    ) {
      rows.push({
        ts: Time.fromRaw(it.ts),
        anonRssAndSwapSize: it.anon_rss_and_swap_size ?? undefined,
        dmabufRssSize: it.dmabuf_rss_size ?? undefined,
      });
    }
    return rows;
  } catch {
    return [];
  }
}

async function loadAnonSwap(
  trace: Trace,
  upid: number,
): Promise<AnonSwapSeries> {
  const anonSwap: {ts: time; total: number}[] = [];
  const res = await trace.engine.query(`
    SELECT
      s.ts AS ts,
      CAST(ifnull(SUM(s.anonymous_kb + s.swap_kb), 0) * 1024 AS INT) AS total
    FROM profiler_smaps s
    WHERE s.upid = ${upid}
    GROUP BY s.ts
    ORDER BY s.ts ASC
  `);
  for (const it = res.iter({ts: LONG, total: NUM}); it.valid(); it.next()) {
    anonSwap.push({ts: Time.fromRaw(it.ts), total: it.total});
  }
  return anonSwap;
}

// One stat slot: the value when known, `undefined` once loaded but absent
// (→ "-"), and a `loading` flag while the underlying query is in flight
// (→ "…"). `sub` is an optional caption shown under an available value.
interface Cell {
  readonly label: string;
  readonly loading: boolean;
  readonly value?: m.Children;
  readonly sub?: m.Children;
  readonly help?: m.Children;
}

function renderCell(c: Cell): {
  label: string;
  value: m.Children;
  sub?: m.Children;
  help?: m.Children;
} {
  if (c.loading) return {label: c.label, value: '…', help: c.help};
  if (c.value === undefined) {
    return {label: c.label, value: '-', sub: 'not available', help: c.help};
  }
  return {label: c.label, value: c.value, sub: c.sub, help: c.help};
}

function cellCard(cells: Cell[]): m.Child {
  return statCard(cells.map(renderCell));
}

export interface TraceOverviewAttrs {
  readonly trace: Trace;
  readonly upid: number;
  readonly selTs?: time;
  readonly baseTs?: time;
  // When false, suppresses loading placeholders for smaps-only cards (e.g.
  // single Java heap dump traces without profiler_smaps).
  readonly smapsAvailable?: boolean;
}

export class TraceOverview implements m.ClassComponent<TraceOverviewAttrs> {
  private readonly dumpStatsSlot = new AsyncMemo<readonly DumpMemStat[]>();
  private readonly smapsSlot = new AsyncMemo<AnonSwapSeries>();

  onremove() {
    this.dumpStatsSlot.dispose();
    this.smapsSlot.dispose();
  }

  view({attrs}: m.Vnode<TraceOverviewAttrs>): m.Children {
    const {trace, upid, selTs, baseTs} = attrs;
    const key = {traceId: trace.traceInfo.uuid, upid};
    const dumpStats = this.dumpStatsSlot.use({
      key,
      compute: () => loadDumpMemStats(trace, upid),
    }).data;
    const snaps = this.smapsSlot.use({
      key,
      compute: () => loadAnonSwap(trace, upid),
    }).data;

    const dumpStatsLoading = dumpStats === undefined;
    const snapsLoading = snaps === undefined;
    const effectiveSnapsLoading =
      snapsLoading && attrs.smapsAvailable !== false;
    const isDiff = baseTs !== undefined && selTs !== undefined;

    const baseSnap =
      isDiff && snaps !== undefined && snaps.length > 0
        ? nearestByTs(snaps, baseTs)
        : undefined;
    const selSnap =
      isDiff && snaps !== undefined && snaps.length > 0
        ? nearestByTs(snaps, selTs)
        : undefined;
    const comparingSmaps =
      baseSnap !== undefined &&
      selSnap !== undefined &&
      baseSnap.ts !== selSnap.ts;

    const curDump =
      dumpStats !== undefined && dumpStats.length > 0
        ? isDiff
          ? nearestByTs(dumpStats, selTs)
          : dumpStats[dumpStats.length - 1]
        : undefined;
    const baseDumpCandidate =
      isDiff && dumpStats !== undefined && dumpStats.length > 0
        ? nearestByTs(dumpStats, baseTs)
        : undefined;
    const baseDump =
      baseDumpCandidate !== undefined &&
      curDump !== undefined &&
      baseDumpCandidate.ts !== curDump.ts
        ? baseDumpCandidate
        : undefined;

    // Card 1: Peak RSS (smaps anon+swap across the selected range when diffing
    // or across the whole trace otherwise, falling back to counter-backed
    // anon_rss_and_swap_size at dump time when smaps is absent).
    let smapsPeak: number | undefined;
    if (snaps !== undefined && snaps.length > 0) {
      if (comparingSmaps) {
        const loTs = baseSnap.ts <= selSnap.ts ? baseSnap.ts : selSnap.ts;
        const hiTs = baseSnap.ts <= selSnap.ts ? selSnap.ts : baseSnap.ts;
        const inRange = snaps.filter((r) => r.ts >= loTs && r.ts <= hiTs);
        smapsPeak = Math.max(...inRange.map((r) => r.total));
      } else {
        smapsPeak = Math.max(...snaps.map((r) => r.total));
      }
    }
    const fallbackAnon = curDump?.anonRssAndSwapSize;
    const fallbackAnonBase = baseDump?.anonRssAndSwapSize;
    const peak = smapsPeak ?? fallbackAnon;
    const peakLoading =
      effectiveSnapsLoading || (smapsPeak === undefined && dumpStatsLoading);
    const showRssCard = peakLoading || peak !== undefined;
    const rssCard = showRssCard
      ? cellCard([
          {
            label: smapsPeak !== undefined ? 'Peak RSS' : 'Anon RSS + Swap',
            loading: peakLoading,
            value: peak !== undefined ? formatBytes(peak) : undefined,
            sub:
              smapsPeak !== undefined
                ? comparingSmaps
                  ? 'rss anon + swap in range'
                  : 'rss anon + swap'
                : fallbackAnon !== undefined && fallbackAnonBase !== undefined
                  ? deltaText(
                      fallbackAnon - fallbackAnonBase,
                      `Δ ${formatDelta(fallbackAnon - fallbackAnonBase)} vs baseline`,
                    )
                  : 'at heap dump',
            help:
              smapsPeak !== undefined
                ? comparingSmaps
                  ? 'Peak private anonymous RSS plus swap (anonymous_kb + swap_kb) ' +
                    'across smaps snapshots within the selected range.'
                  : 'Peak private anonymous RSS plus swap (anonymous_kb + swap_kb) ' +
                    'across all smaps snapshots for this process.'
                : 'Process anonymous RSS plus swap at the time of the selected ' +
                  'Java heap dump.',
          },
        ])
      : undefined;

    // Card 2: Memory Δ + trend (smaps, selected range when diffing, else
    // first → last snapshot). Omitted when smaps has fewer than 2 snapshots so
    // single-dump traces never show an empty "- / not available" card.
    const showDeltaCard =
      effectiveSnapsLoading || (snaps !== undefined && snaps.length > 1);
    const first = comparingSmaps
      ? baseSnap
      : snaps !== undefined && snaps.length > 1
        ? snaps[0]
        : undefined;
    const last = comparingSmaps
      ? selSnap
      : snaps !== undefined && snaps.length > 1
        ? snaps[snaps.length - 1]
        : undefined;
    const total =
      first !== undefined && last !== undefined
        ? last.total - first.total
        : undefined;
    const spanSeconds =
      first !== undefined && last !== undefined
        ? Number(last.ts - first.ts) / 1e9
        : 0;
    const deltaCard = showDeltaCard
      ? cellCard([
          {
            label: 'Memory Δ',
            loading: effectiveSnapsLoading,
            value: total !== undefined ? deltaText(total) : undefined,
            sub: comparingSmaps ? 'selected range' : 'first → last',
            help: comparingSmaps
              ? 'Net change in smaps anonymous RSS + swap across the selected range.'
              : 'Net change in smaps anonymous RSS + swap from the first to the ' +
                'last smaps snapshot in this trace.',
          },
          {
            label: 'Trend',
            loading: effectiveSnapsLoading,
            value:
              total !== undefined && spanSeconds > 0
                ? deltaText(
                    total,
                    `${formatDelta((total / spanSeconds) * 3600)}/h`,
                  )
                : undefined,
            help: comparingSmaps
              ? 'Linearized hourly growth rate of smaps anonymous RSS + swap ' +
                'across the selected range.'
              : 'Linearized hourly growth rate of smaps anonymous RSS + swap from ' +
                'the first to the last snapshot.',
          },
        ])
      : undefined;

    // Card 3 (optional): DMA Buffer RSS when captured in heap-graph stats.
    const dmabufSize = curDump?.dmabufRssSize;
    const baseDmabufSize = baseDump?.dmabufRssSize;
    const dmabufCard =
      dmabufSize !== undefined
        ? cellCard([
            {
              label: 'DMA Buffer RSS',
              loading: false,
              value: formatBytes(dmabufSize),
              sub:
                baseDmabufSize !== undefined
                  ? deltaText(
                      dmabufSize - baseDmabufSize,
                      `Δ ${formatDelta(dmabufSize - baseDmabufSize)} vs baseline`,
                    )
                  : 'at heap dump',
              help:
                'Resident DMA-BUF memory attributed to this process at the ' +
                'time of the Java heap dump (e.g. GPU and media buffers).',
            },
          ])
        : undefined;

    const cards: m.Child[] = [];
    if (rssCard !== undefined) cards.push(rssCard);
    if (deltaCard !== undefined) cards.push(deltaCard);
    if (dmabufCard !== undefined) cards.push(dmabufCard);
    if (cards.length === 0) return undefined;

    return m(BillboardStrip, cards);
  }
}
