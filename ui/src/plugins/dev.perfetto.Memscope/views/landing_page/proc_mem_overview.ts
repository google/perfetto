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
import {AsyncMemo} from '../../../../base/async_memo';
import {Time, type time} from '../../../../base/time';
import {ProportionBar} from '../../../../components/widgets/charts/proportion_bar';
import type {Trace} from '../../../../public/trace';
import {LONG, NUM, STR} from '../../../../trace_processor/query_result';
import {EmptyState} from '../../../../widgets/empty_state';
import {Inset} from '../../components/inset';
import {SubPage} from '../../components/page';
import {deltaColor, formatDelta} from './mem_format';
import {type MemSelection, nearestByTs} from './selection';
import {SmapsDetail} from './smaps_detail';
import {SMAPS_CATEGORIES, SMAPS_CATEGORY_CASE_SQL} from './smaps_categories';
import type {SnapshotCluster, SnapshotSelection} from './snapshot_clusters';
import {BitmapsSection} from './summary/bitmaps_section';
import {CompositionTimeline} from './summary/composition_timeline';
import {DuplicateArraysSection} from './summary/duplicate_arrays_section';
import {DuplicateBitmapsSection} from './summary/duplicate_bitmaps_section';
import {DuplicateStringsSection} from './summary/duplicate_strings_section';
import {JavaSection} from './summary/java_section';
import {MemoryMap} from './summary/memory_map';
import {NativeSection} from './summary/native_section';
import {OomeSection} from './summary/oome_section';
import {TraceOverview} from './summary/trace_overview';

// Per-source availability for a process, used to sort empty summary sections
// below sections with data.
interface CaptureInfo {
  readonly smapsSamples: number;
  readonly dumps: number;
  readonly hasBitmaps: boolean;
  readonly nativeSamples: number;
}

// One smaps snapshot's resident+swap memory for one process, split by the full
// smaps category taxonomy. Powers the "memory delta" bar, which spans
// the whole trace. Uses the same rss+swap metric and category split as the
// composition-over-time chart so the two read consistently.
interface GrowthSnapshot {
  ts: time;
  total: number;
  byCategory: ReadonlyMap<string, number>; // category key → rss+swap bytes
}

// Loads the per-snapshot rss+swap breakdown for one process across the whole
// trace, for the growth bar (same path → category classification as the
// composition chart).
async function loadGrowthData(
  trace: Trace,
  upid: number,
): Promise<GrowthSnapshot[]> {
  const byTs = new Map<
    bigint,
    {ts: time; total: number; byCategory: Map<string, number>}
  >();
  const res = await trace.engine.query(`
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
    const it = res.iter({ts: LONG, category: STR, bytes: NUM});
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
  return Array.from(byTs.values());
}

export type MemoryOverviewTab = 'summary' | 'smaps';

export interface ProcessMemDetailsAttrs {
  readonly trace: Trace;
  readonly upid: number;
  readonly tab: MemoryOverviewTab;
  readonly snapSelection: SnapshotSelection;
  readonly activeCluster: SnapshotCluster;
  readonly baseCluster?: SnapshotCluster;
  readonly hasFieldValues: boolean;
  readonly onSelectTimeRange?: (selection: MemSelection) => void;
}

export class ProcessMemDetails implements m.ClassComponent<ProcessMemDetailsAttrs> {
  // Per-source availability counts for ordering summary sections. Keyed by
  // (trace, upid) so it reloads when the selected process changes.
  private readonly captureSlot = new AsyncMemo<CaptureInfo>();
  // Whole-trace per-snapshot smaps breakdown for the growth bar (keyed by
  // upid; independent of the page's snapshot selection).
  private readonly growthSlot = new AsyncMemo<GrowthSnapshot[]>();

  onremove() {
    this.captureSlot.dispose();
    this.growthSlot.dispose();
  }

  view({attrs}: m.Vnode<ProcessMemDetailsAttrs>) {
    const {
      trace,
      upid,
      tab,
      snapSelection,
      activeCluster,
      baseCluster,
      hasFieldValues,
      onSelectTimeRange,
    } = attrs;
    let capture: CaptureInfo | undefined;
    let error: string | undefined;
    if (tab === 'summary') {
      try {
        capture = this.captureSlot.use({
          key: {traceId: trace.traceInfo.uuid, upid},
          compute: () => loadCaptureInfo(trace, upid),
        }).data;
      } catch (e) {
        error = String(e);
      }
    }

    const selection: MemSelection = {
      sel: activeCluster.ts,
      base: baseCluster?.ts,
    };
    const smapsMissing = activeCluster.smapsTs === undefined;

    return [
      error !== undefined && m('p.pf-error', `Error: ${error}`),
      error === undefined &&
        tab === 'summary' &&
        // SubPage gives its direct children the cascading fade-up entrance
        // animation (.pf-memscope-subpage > *), matching the rest of the page.
        m(
          SubPage,
          ...this.renderSummarySections(
            trace,
            upid,
            snapSelection,
            activeCluster,
            hasFieldValues,
            selection,
            onSelectTimeRange,
            capture,
          ),
        ),
      error === undefined &&
        tab === 'smaps' &&
        m(
          SubPage,
          smapsMissing
            ? m(EmptyState, {
                icon: 'table_rows',
                title: 'No smaps snapshots for this process',
              })
            : m(SmapsDetail, {
                trace,
                upid,
                activeCluster,
                baseCluster,
              }),
        ),
    ];
  }

  private renderSummarySections(
    trace: Trace,
    upid: number,
    snapSelection: SnapshotSelection,
    activeCluster: SnapshotCluster,
    hasFieldValues: boolean,
    selection: MemSelection,
    onSelectTimeRange?: (selection: MemSelection) => void,
    capture?: CaptureInfo,
  ): m.Child[] {
    // Keep the headline billboards pinned to the top. Once the lightweight
    // capture query completes, move empty detail sections below sections with
    // data while preserving the normal order within each group. Keys ensure
    // in-flight section queries and component state survive the reorder.
    const smapsAvailable = capture === undefined || capture.smapsSamples > 0;
    const timelineAvailable = capture === undefined || capture.smapsSamples > 1;
    const dumpsAvailable = capture === undefined || capture.dumps > 0;
    const bitmapsAvailable = capture === undefined || capture.hasBitmaps;
    const nativeAvailable = capture === undefined || capture.nativeSamples > 0;
    const activeDump = activeCluster.javaDump;
    const sections = [
      {
        hasData: timelineAvailable,
        content: m(CompositionTimeline, {
          key: 'composition',
          trace,
          upid,
          selection,
          onSelect: (s: MemSelection) => onSelectTimeRange?.(s),
          belowChart: this.renderGrowthBar(
            trace,
            upid,
            selection.sel,
            selection.base,
          ),
        }),
      },
      {
        hasData: smapsAvailable,
        content: m(MemoryMap, {
          key: 'memory-map',
          trace,
          upid,
          selTs: selection.sel,
          baseTs: selection.base,
        }),
      },
      {
        hasData: dumpsAvailable,
        content: m(JavaSection, {
          key: 'java',
          trace,
          upid,
          snapSelection,
          selTs: selection.sel,
          baseTs: selection.base,
        }),
      },
      {
        hasData: bitmapsAvailable,
        content: m(BitmapsSection, {
          key: 'bitmaps',
          trace,
          upid,
          snapSelection,
          selTs: selection.sel,
          baseTs: selection.base,
        }),
      },
      ...(activeDump !== undefined && hasFieldValues
        ? [
            {
              hasData: bitmapsAvailable,
              content: m(DuplicateBitmapsSection, {
                key: 'duplicate-bitmaps',
                trace,
                upid,
                snapSelection,
                activeDump,
              }),
            },
            {
              hasData: dumpsAvailable,
              content: m(DuplicateStringsSection, {
                key: 'duplicate-strings',
                trace,
                upid,
                snapSelection,
                activeDump,
              }),
            },
            {
              hasData: dumpsAvailable,
              content: m(DuplicateArraysSection, {
                key: 'duplicate-arrays',
                trace,
                upid,
                snapSelection,
                activeDump,
              }),
            },
          ]
        : []),
      {
        hasData: nativeAvailable,
        content: m(NativeSection, {
          key: 'native',
          trace,
          upid,
          selTs: selection.sel,
          baseTs: selection.base,
        }),
      },
    ];
    sections.sort((a, b) => Number(b.hasData) - Number(a.hasData));
    return [
      m(TraceOverview, {key: 'trace-overview', trace, upid}),
      ...(activeDump !== undefined
        ? [
            m(OomeSection, {
              key: 'oome',
              trace,
              upid,
              snapSelection,
              activeDump,
            }),
          ]
        : []),
      ...sections.map((section) => section.content),
    ];
  }

  // "Where the growth went" bar (rendered below the composition chart): the
  // per-category memory delta between the baseline and selected snapshots (or
  // over the whole trace when unselected). Undefined while loading, or when
  // there aren't two snapshots to diff (the composition panel covers that case).
  private renderGrowthBar(
    trace: Trace,
    upid: number,
    selTs?: time,
    baseTs?: time,
  ): m.Children {
    const snaps = this.growthSlot.use({
      key: {traceId: trace.traceInfo.uuid, upid},
      compute: () => loadGrowthData(trace, upid),
    }).data;
    if (snaps === undefined || snaps.length < 2) return undefined;
    const firstSnap = snaps[0]!;
    const lastSnap = snaps[snaps.length - 1]!;
    // Selected endpoint (nearest snapshot), or the latest when unselected.
    const sel = selTs !== undefined ? nearestByTs(snaps, selTs)! : lastSnap;
    // Baseline endpoint: an explicit baseline (when diffing), otherwise the
    // first snapshot so a single selection reads as "growth up to here".
    const resolvedBase =
      baseTs !== undefined ? nearestByTs(snaps, baseTs) : undefined;
    const diffing = resolvedBase !== undefined;
    const base = resolvedBase ?? firstSnap;
    const wholeTrace = base.ts === firstSnap.ts && sel.ts === lastSnap.ts;
    const first = base;
    const last = sel;
    const total = last.total - first.total;
    const categories = SMAPS_CATEGORIES.map((c) => ({
      name: c.label,
      color: c.color,
      delta:
        (last.byCategory.get(c.key) ?? 0) - (first.byCategory.get(c.key) ?? 0),
    }));
    const shrinking = total < 0;
    // Growth rate, normalised to bytes/hour over the observed snapshot span.
    const spanSeconds = Number(last.ts - first.ts) / 1e9;
    const ratePerHour =
      spanSeconds > 0 ? (total / spanSeconds) * 3600 : undefined;

    return m(Inset, {className: 'pf-memscope-growth'}, [
      m('.pf-memscope-growth__label', 'Memory delta'),
      m('.pf-memscope-growth__headline', [
        m(
          'span.pf-memscope-growth__delta',
          {style: {color: deltaColor(total)}},
          formatDelta(total),
        ),
        m(
          'span.pf-memscope-growth__context',
          `${shrinking ? 'removed' : 'added'} ` +
            (diffing
              ? 'vs baseline'
              : wholeTrace
                ? 'over the trace'
                : 'up to selection'),
        ),
        ratePerHour !== undefined &&
          m(
            'span.pf-memscope-growth__context',
            `- ${formatDelta(ratePerHour)}/hour`,
          ),
      ]),
      m(ProportionBar, {
        segments: categories.map((c) => ({
          label: c.name,
          // Only regions moving in the dominant direction size the bar; the
          // rest get zero width but still appear in the legend.
          weight: (shrinking ? c.delta < 0 : c.delta > 0)
            ? Math.abs(c.delta)
            : 0,
          color: c.color,
          value: formatDelta(c.delta),
          valueColor: deltaColor(c.delta),
        })),
      }),
    ]);
  }
}

// Loads all source availability in one lightweight query so the summary can put
// empty sections last without waiting for every section's full data query.
async function loadCaptureInfo(
  trace: Trace,
  upid: number,
): Promise<CaptureInfo> {
  const res = await trace.engine.query(`
    SELECT
      (
        SELECT COUNT(DISTINCT ts)
        FROM profiler_smaps
        WHERE upid = ${upid}
      ) AS smaps_n,
      (
        SELECT COUNT(*) FROM heap_profile_events
        WHERE upid = ${upid} AND type = 'java_heap_graph'
      ) AS dumps,
      EXISTS(
        SELECT 1
        FROM heap_graph_object o
        JOIN heap_graph_class c ON c.id = o.type_id
        WHERE o.upid = ${upid} AND o.reachable
          AND (c.name = 'android.graphics.Bitmap'
            OR c.deobfuscated_name = 'android.graphics.Bitmap')
        LIMIT 1
      ) AS has_bitmaps,
      (
        SELECT COUNT(DISTINCT ts)
        FROM heap_profile_allocation
        WHERE upid = ${upid}
      ) AS native_n
  `);
  const row = res.firstRow({
    smaps_n: NUM,
    dumps: NUM,
    has_bitmaps: NUM,
    native_n: NUM,
  });
  return {
    smapsSamples: row.smaps_n,
    dumps: row.dumps,
    hasBitmaps: row.has_bitmaps !== 0,
    nativeSamples: row.native_n,
  };
}
