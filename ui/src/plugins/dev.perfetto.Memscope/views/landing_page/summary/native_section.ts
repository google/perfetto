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

// "Native Memory" - heapprofd coverage vs the smaps native total, plus the top
// unreleased call-stacks over the whole trace, for one process. Self-contained:
// owns its query slot and loading logic.

import m from 'mithril';
import {AsyncMemo} from '../../../../../base/async_memo';
import {Time, type time} from '../../../../../base/time';
import type {Trace} from '../../../../../public/trace';
import {
  LONG_NULL,
  NUM,
  STR,
  STR_NULL,
} from '../../../../../trace_processor/query_result';
import {Panel} from '../../../components/panel';
import {Callout} from '../../../../../widgets/callout';
import {Intent} from '../../../../../widgets/common';
import {deltaText, formatDelta, statCard} from '../mem_format';
import {Ratio} from '../../../components/ratio';
import {ProgressBar} from '../../../components/progress_bar';
import {HEAP_PROFILE_TRACK_RENDERER} from '../../../../dev.perfetto.HeapProfile/heap_profile_track';
import {findProcessTrack, showAreaInTimelineLink} from '../process_links';
import {emptyPanel, loadingPanel, topTable} from '../section_widgets';
import {SMAPS_CATEGORY_CASE_SQL} from '../smaps_categories';
import {Stack} from '../../../../../widgets/stack';
import {BillboardStrip} from '../../../components/billboard';
import {Checkbox} from '../../../../../widgets/checkbox';
import {Tooltip} from '../../../../../widgets/tooltip';
import {PopupPosition} from '../../../../../widgets/popup';
import {
  categorizeFrame,
  extractProcessToken,
  type FrameCategory,
} from './frame_categories';
import {formatBytesIec} from '../../../../../base/bytes_format';

const TITLE = 'Native Memory';
const MAX_STACK_ROWS = 5;
const COLLAPSED_MIDDLE_FRAMES = 3;
const COLLAPSED_ROOT_FRAMES = 2;
const COLLAPSED_FRAME_THRESHOLD =
  1 + COLLAPSED_MIDDLE_FRAMES + COLLAPSED_ROOT_FRAMES;

const COLLAPSE_CATEGORIES: ReadonlyArray<{
  readonly id: Exclude<FrameCategory, 'app'>;
  readonly label: string;
  readonly tooltip: string;
  readonly defaultCollapsed: boolean;
}> = [
  {
    id: 'system',
    label: 'System',
    tooltip: 'Android framework and native OS/vendor libraries',
    defaultCollapsed: false,
  },
  {
    id: 'runtime',
    label: 'Runtime',
    tooltip:
      'Allocators, libc/ART/JNI glue, event-loop/IPC/coroutine scaffolding, ' +
      'and unwinder markers',
    defaultCollapsed: true,
  },
];

interface NativeFrame {
  readonly name: string;
  readonly mapping?: string;
  readonly category: FrameCategory;
}

// One top-unreleased heapprofd callsite with its frame chain (leaf → root).
interface NativeStack {
  readonly topId: number;
  readonly unreleased: number;
  readonly allocs: number;
  readonly frames: NativeFrame[];
}

interface NativeData {
  readonly hasProfile: boolean;
  // App-attributed callsites by unreleased bytes in the selected window.
  readonly stacks: NativeStack[];
  // Total positive-net unreleased bytes in the window (share-bar denominator).
  readonly profileTotal: number;
  // Cumulative unreleased bytes the profiler observed up to the selected
  // snapshot.
  readonly seen: number;
  // In compare mode, the cumulative unreleased up to the baseline snapshot.
  readonly baseSeen?: number;
  // Native allocator footprint (rss+swap) at the selected smaps snapshot.
  readonly nativeRss: number;
  // Thread-stack footprint (rss+swap) at the selected smaps snapshot.
  readonly stackBytes: number;
  readonly threads?: number;
  // First and last native-profile snapshot included in the displayed window.
  // These become the timeline area selection for the aggregated flamegraph.
  readonly rangeStart?: time;
  readonly rangeEnd?: time;
}

// heapprofd data is incremental (per-dump deltas), so a window sum is "what
// was allocated and still unreleased in that window":
//   - single snapshot → window (start, selTs] → cumulative unreleased up to it.
//   - range brushed → window (baseTs, selTs] → net unreleased between the two.
async function loadNativeData(
  trace: Trace,
  upid: number,
  selTs: time | undefined,
  baseTs: time | undefined,
): Promise<NativeData> {
  const countRes = await trace.engine.query(`
    SELECT COUNT(*) AS n FROM heap_profile_allocation WHERE upid = ${upid}
  `);
  const hasProfile = countRes.firstRow({n: NUM}).n > 0;
  if (!hasProfile) {
    return {
      hasProfile: false,
      stacks: [],
      profileTotal: 0,
      seen: 0,
      nativeRss: 0,
      stackBytes: 0,
    };
  }

  // The smaps snapshot to read the native/stack footprint from: the selected
  // one, or the latest when nothing is selected.
  const tsRes = await trace.engine.query(
    `SELECT MAX(ts) AS ts FROM profiler_smaps WHERE upid = ${upid}`,
  );
  const lastSmapsTs = tsRes.firstRow({ts: LONG_NULL}).ts;
  const snapTs: bigint | null = selTs ?? lastSmapsTs;
  let nativeRss = 0;
  let stackBytes = 0;
  if (snapTs !== null) {
    const catRes = await trace.engine.query(`
      SELECT
        ${SMAPS_CATEGORY_CASE_SQL} AS category,
        CAST(ifnull(SUM(s.anonymous_kb + s.swap_kb), 0) * 1024 AS INT) AS bytes
      FROM profiler_smaps s
      WHERE s.upid = ${upid} AND s.ts = ${snapTs}
      GROUP BY category
    `);
    for (
      const it = catRes.iter({category: STR, bytes: NUM});
      it.valid();
      it.next()
    ) {
      if (it.category === 'native') nativeRss = it.bytes;
      else if (it.category === 'stack') stackBytes = it.bytes;
    }
  }

  // Cumulative unreleased up to the selected snapshot (and the baseline, for
  // the compare delta).
  const seen = await cumulativeUnreleased(trace, upid, snapTs);
  const baseSeen =
    baseTs !== undefined
      ? await cumulativeUnreleased(trace, upid, baseTs)
      : undefined;

  const threadsRes = await trace.engine.query(
    `SELECT COUNT(*) AS n FROM thread WHERE upid = ${upid}`,
  );
  const threads = threadsRes.firstRow({n: NUM}).n;

  // Call-stacks and the exact native-snapshot range over the window
  // (baseTs, selTs].
  const {stacks, profileTotal, rangeStart, rangeEnd} = await loadNativeStacks(
    trace,
    upid,
    baseTs,
    snapTs,
  );

  return {
    hasProfile: true,
    stacks,
    profileTotal,
    seen,
    baseSeen,
    nativeRss,
    stackBytes,
    threads: threads > 0 ? threads : undefined,
    rangeStart,
    rangeEnd,
  };
}

// Cumulative positive+negative unreleased bytes for the process up to `toTs`
// (the whole trace when null).
async function cumulativeUnreleased(
  trace: Trace,
  upid: number,
  toTs: bigint | null,
): Promise<number> {
  const res = await trace.engine.query(`
    SELECT CAST(ifnull(SUM(a.size), 0) AS INT) AS seen
    FROM heap_profile_allocation a
    WHERE a.upid = ${upid}${toTs !== null ? ` AND a.ts <= ${toTs}` : ''}
  `);
  return Math.max(0, res.firstRow({seen: NUM}).seen);
}

// Loads the top native allocation call-stacks for one process over the window
// (fromTs, toTs]. Frame chains are filtered to app frames.
async function loadNativeStacks(
  trace: Trace,
  upid: number,
  fromTs: time | undefined,
  toTs: bigint | null,
): Promise<{
  stacks: NativeStack[];
  profileTotal: number;
  rangeStart?: time;
  rangeEnd?: time;
}> {
  let lo = fromTs;
  let hi = toTs;
  if (lo !== undefined && hi !== null && lo > hi) {
    const tmp = lo;
    lo = Time.fromRaw(hi);
    hi = tmp;
  }
  const window =
    (lo !== undefined ? ` AND a.ts > ${lo}` : '') +
    (hi !== null ? ` AND a.ts <= ${hi}` : '');
  const unrelCte = `
    unrel AS (
      SELECT
        a.callsite_id AS callsite_id,
        SUM(a.size) AS unreleased,
        SUM(CASE WHEN a.count > 0 THEN a.count ELSE 0 END) AS allocs
      FROM heap_profile_allocation a
      WHERE a.upid = ${upid}${window}
      GROUP BY a.callsite_id
      HAVING SUM(a.size) > 0
    )`;

  const procRes = await trace.engine.query(
    `SELECT name FROM process WHERE upid = ${upid}`,
  );
  const procToken = extractProcessToken(
    procRes.maybeFirstRow({name: STR_NULL})?.name ?? undefined,
  );

  const stackRes = await trace.engine.query(`
    INCLUDE PERFETTO MODULE callstacks.stack_profile;

    WITH
    ${unrelCte},
    chain(top_id, unreleased, allocs, node_id, depth) AS (
      SELECT u.callsite_id, u.unreleased, u.allocs, f.id, 0
      FROM unrel u
      JOIN _callstack_spc_forest f USING (callsite_id)
      WHERE f.is_leaf_function_in_callsite_frame
      UNION ALL
      SELECT c.top_id, c.unreleased, c.allocs, f.parent_id, c.depth + 1
      FROM chain c
      JOIN _callstack_spc_forest f ON f.id = c.node_id
      WHERE f.parent_id IS NOT NULL AND c.depth < 128
    )
    SELECT
      c.top_id AS top_id,
      CAST(c.unreleased AS INT) AS unreleased,
      CAST(c.allocs AS INT) AS allocs,
      c.depth AS depth,
      f.name AS frame_name,
      mp.name AS mapping_name
    FROM chain c
    JOIN _callstack_spc_forest f ON f.id = c.node_id
    LEFT JOIN stack_profile_mapping mp ON f.mapping_id = mp.id
    ORDER BY c.top_id, c.depth ASC
  `);
  const stacks: NativeStack[] = [];
  let cur: NativeStack | undefined;
  for (
    const it = stackRes.iter({
      top_id: NUM,
      unreleased: NUM,
      allocs: NUM,
      depth: NUM,
      frame_name: STR,
      mapping_name: STR_NULL,
    });
    it.valid();
    it.next()
  ) {
    if (cur === undefined || cur.topId !== it.top_id) {
      cur = {
        topId: it.top_id,
        unreleased: it.unreleased,
        allocs: it.allocs,
        frames: [],
      };
      stacks.push(cur);
    }
    const name = it.frame_name.trim() || 'unknown';
    const mapping = it.mapping_name ?? undefined;
    cur.frames.push({
      name,
      mapping,
      category: categorizeFrame(name, mapping, procToken),
    });
  }

  stacks.sort((a, b) => b.unreleased - a.unreleased);

  const totRes = await trace.engine.query(`
    WITH ${unrelCte}
    SELECT
      CAST(ifnull(SUM(unreleased), 0) AS INT) AS total,
      (SELECT MIN(a.ts) FROM heap_profile_allocation a
        WHERE a.upid = ${upid}${window}) AS range_start,
      (SELECT MAX(a.ts) FROM heap_profile_allocation a
        WHERE a.upid = ${upid}${window}) AS range_end
    FROM unrel
  `);
  const totals = totRes.firstRow({
    total: NUM,
    range_start: LONG_NULL,
    range_end: LONG_NULL,
  });

  return {
    stacks,
    profileTotal: totals.total,
    rangeStart:
      totals.range_start !== null
        ? Time.fromRaw(totals.range_start)
        : undefined,
    rangeEnd:
      totals.range_end !== null ? Time.fromRaw(totals.range_end) : undefined,
  };
}

// Renders a frame chain (leaf → root), collapsing the middle when
// > COLLAPSED_FRAME_THRESHOLD frames unless expanded, with an inline toggle
// link.
function renderStackFrames(
  frames: NativeFrame[],
  expanded: boolean,
  onToggle: () => void,
): m.Children {
  const frameEl = (f: NativeFrame) => {
    const title =
      f.mapping !== undefined
        ? `[${f.category}] ${f.name}\n${f.mapping}`
        : `[${f.category}] ${f.name}`;
    return m('.pf-memscope-stack__frame', {title}, f.name);
  };
  const toggleLink = (label: string) =>
    m(
      '.pf-memscope-stack__frame',
      m(
        'a.pf-memscope-show-more',
        {
          href: '#',
          onclick: (e: Event) => {
            e.preventDefault();
            onToggle();
          },
        },
        label,
      ),
    );

  if (frames.length <= COLLAPSED_FRAME_THRESHOLD) {
    return frames.map(frameEl);
  }
  if (expanded) {
    return [...frames.map(frameEl), toggleLink('Show less')];
  }
  const leaf = frames[0]!;
  const middle = frames
    .slice(1, -COLLAPSED_ROOT_FRAMES)
    .slice(0, COLLAPSED_MIDDLE_FRAMES);
  const root = frames.slice(-COLLAPSED_ROOT_FRAMES);
  const hiddenCount = frames.length - 1 - middle.length - root.length;
  return [
    frameEl(leaf),
    ...middle.map(frameEl),
    toggleLink(`Show all (${hiddenCount} more)…`),
    ...root.map(frameEl),
  ];
}

export interface NativeSectionAttrs {
  readonly trace: Trace;
  readonly upid: number;
  // The page-wide selection (by ts). Undefined → whole trace / latest.
  readonly selTs?: time;
  readonly baseTs?: time;
}

export class NativeSection implements m.ClassComponent<NativeSectionAttrs> {
  private readonly slot = new AsyncMemo<NativeData>();
  private readonly collapsedCategories = new Set<FrameCategory>(
    COLLAPSE_CATEGORIES.filter((c) => c.defaultCollapsed).map((c) => c.id),
  );
  private rowLimit = MAX_STACK_ROWS;
  private readonly expandedStacks = new Set<number>();

  onremove() {
    this.slot.dispose();
  }

  view({attrs}: m.Vnode<NativeSectionAttrs>): m.Children {
    const {trace, upid, selTs, baseTs} = attrs;
    const data = this.slot.use({
      key: {
        traceId: trace.traceInfo.uuid,
        upid,
        sel: selTs !== undefined ? selTs.toString() : null,
        base: baseTs !== undefined ? baseTs.toString() : null,
      },
      compute: () => loadNativeData(trace, upid, selTs, baseTs),
      // Keep the previous window's data while the new one loads, so the panel
      // doesn't flash empty on every snapshot change.
      retainOn: ['sel', 'base'],
    }).data;
    if (data === undefined) {
      return loadingPanel({title: TITLE}); // Still loading.
    }

    if (!data.hasProfile) {
      return emptyPanel({
        title: TITLE,
        message:
          'No native heap profile (heapprofd) data in this trace for this ' +
          'process.',
      });
    }

    const {seen, baseSeen, nativeRss, stackBytes, threads, profileTotal} = data;
    const comparing = baseTs !== undefined && baseSeen !== undefined;
    const coveragePct = nativeRss > 0 ? (seen / nativeRss) * 100 : undefined;
    const overhead = nativeRss > seen ? nativeRss - seen : 0;

    const stackRows = data.stacks.slice(0, this.rowLimit).map((s) => {
      const frames = s.frames.filter(
        (f) => !this.collapsedCategories.has(f.category),
      );
      const expanded = this.expandedStacks.has(s.topId);
      return [
        m(
          '.pf-memscope-stack',
          frames.length > 0
            ? renderStackFrames(frames, expanded, () => {
                if (this.expandedStacks.has(s.topId)) {
                  this.expandedStacks.delete(s.topId);
                } else {
                  this.expandedStacks.add(s.topId);
                }
              })
            : m('.pf-memscope-stack__empty', '(all frames hidden by filter)'),
        ),
        formatBytesIec(s.unreleased),
        s.allocs.toLocaleString(),
        m(ProgressBar, {
          pct: profileTotal > 0 ? (s.unreleased / profileTotal) * 100 : 0,
        }),
      ];
    });
    if (data.stacks.length > this.rowLimit) {
      stackRows.push([
        m(
          'a.pf-memscope-show-more',
          {
            href: '#',
            onclick: (e: Event) => {
              e.preventDefault();
              this.rowLimit += 10;
            },
          },
          'Show more…',
        ),
        '',
        '',
        '',
      ]);
    }

    return m(
      Panel,
      m(Panel.Header, {
        title: TITLE,
        help:
          'Native allocations tracked by heapprofd, paired with native and ' +
          'thread-stack RSS anon + swap from the nearest smaps snapshot.',
        controls: showAreaInTimelineLink(
          trace,
          findProcessTrack(
            trace,
            upid,
            (t) =>
              t
                .getRendererParams(HEAP_PROFILE_TRACK_RENDERER)
                ?.profileType.startsWith('heap_profile:') === true,
          )
            ?.key,
          data.rangeStart,
          data.rangeEnd,
        ),
      }),
      m(
        Panel.Body,
        m(Stack, {spacing: 'large'}, [
          m(
            Callout,
            {icon: 'info', intent: Intent.Warning},
            'The native profiler only sees allocations made ',
            m('b', 'after'),
            " tracing started - it can't explain the past. Leaks present " +
              'before t=0 are invisible here; trust the composition totals ' +
              'above for the full resident picture.',
          ),
          m(BillboardStrip, [
            nativeRss > 0 &&
              statCard([
                {
                  label: 'RSS anon + swap',
                  desc:
                    'Total anonymous RSS + swap in native allocator mappings ' +
                    'from the nearest smaps snapshot.',
                  value: formatBytesIec(nativeRss),
                  sub: 'total native private footprint',
                },
              ]),
            statCard([
              {
                label: 'Seen by profiler',
                desc:
                  'Cumulative unreleased bytes recorded by heapprofd for ' +
                  'allocations made after tracing started.',
                value: formatBytesIec(seen),
                sub:
                  comparing && baseSeen !== undefined
                    ? deltaText(
                        seen - baseSeen,
                        `Δ ${formatDelta(seen - baseSeen)} vs baseline`,
                      )
                    : coveragePct !== undefined
                      ? `${Math.round(coveragePct)}% coverage`
                      : 'unreleased over the whole trace',
              },
            ]),
            overhead > 0 &&
              statCard([
                {
                  label: 'Allocator overhead + unseen',
                  desc:
                    'Gap between smaps native RSS anon + swap and bytes seen ' +
                    'by heapprofd — includes allocator metadata, ' +
                    'fragmentation, and allocations made before tracing started.',
                  value: formatBytesIec(overhead),
                  sub: 'metadata, fragmentation, pre-trace',
                },
              ]),
            stackBytes > 0 &&
              statCard([
                {
                  label: 'Thread stacks',
                  desc:
                    'Anonymous RSS + swap attributed to thread stack ' +
                    'mappings from the nearest smaps snapshot.',
                  value: formatBytesIec(stackBytes),
                  sub: threads !== undefined ? `${threads} threads` : undefined,
                },
              ]),
          ]),
          coveragePct !== undefined &&
            m(Ratio, {
              label: 'Profiler coverage',
              tooltip:
                'Unreleased bytes the profiler observed vs the native ' +
                'allocator footprint from smaps. The rest predates the trace.',
              pct: coveragePct,
              headline: 'of native RSS explained by the profiler',
              color: '#4285f4',
              aLabel: 'Seen by profiler',
              aBytes: seen,
              bLabel: 'Unseen (pre-trace)',
              bBytes: overhead,
            }),
          data.stacks.length > 0
            ? topTable({
                title: 'Top allocation call-stacks',
                help:
                  'App-attributed call sites ranked by net unreleased bytes ' +
                  'captured by heapprofd in the selected window.',
                controls: m('.pf-memscope-stack-legend', [
                  m('span.pf-memscope-stack-legend__label', 'Hide frames:'),
                  COLLAPSE_CATEGORIES.map((cat) => {
                    const collapsed = this.collapsedCategories.has(cat.id);
                    return m(
                      Tooltip,
                      {
                        trigger: m(Checkbox, {
                          label: cat.label,
                          checked: collapsed,
                          onchange: (e) => {
                            if ((e.target as HTMLInputElement).checked) {
                              this.collapsedCategories.add(cat.id);
                            } else {
                              this.collapsedCategories.delete(cat.id);
                            }
                          },
                        }),
                        position: PopupPosition.Top,
                      },
                      cat.tooltip,
                    );
                  }),
                ]),
                cols: [
                  {label: 'Call-stack snippet'},
                  {
                    label: comparing ? 'Δ unreleased' : 'Unreleased',
                    num: true,
                    help:
                      'Bytes allocated at this call site that were not freed ' +
                      'within the profiled window (only allocations made ' +
                      'after tracing started).',
                  },
                  {label: 'Allocs', num: true},
                  {label: 'Share of profiled', num: true},
                ],
                rows: stackRows,
              })
            : m(
                '.pf-memscope-placeholder',
                comparing
                  ? 'No app allocations captured between these snapshots.'
                  : 'No app allocations captured by the profiler here.',
              ),
        ]),
      ),
    );
  }
}
