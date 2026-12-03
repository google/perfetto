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

// "Bitmaps" - reachable android.graphics.Bitmap instances grouped by dimensions
// and storage backing, from the latest heap dump of one process.
// Self-contained: owns its query slot and loading logic.

import m from 'mithril';
import {AsyncMemo} from '../../../../../base/async_memo';
import {Time, type time} from '../../../../../base/time';
import type {Trace} from '../../../../../public/trace';
import * as hdeQueries from '../java_heap/queries';
import type {DuplicateBitmapGroup} from '../java_heap/types';
import {
  LONG,
  NUM,
  NUM_NULL,
  STR_NULL,
} from '../../../../../trace_processor/query_result';
import {Panel} from '../../../components/panel';
import {Button, ButtonVariant} from '../../../../../widgets/button';
import {Icon} from '../../../../../widgets/icon';
import {
  deltaText,
  formatBytes,
  formatCountDelta,
  formatDelta,
  statCard,
} from '../mem_format';
import {nearestByTs} from '../selection';
import {
  deltaCell,
  emptyPanel,
  heapDumpBitmapsHref,
  loadingPanel,
  topTable,
  type TopTableRow,
} from '../section_widgets';
import {ProgressBar} from '../../../components/progress_bar';
import {Stack} from '../../../../../widgets/stack';
import {BillboardStrip} from '../../../components/billboard';

const TITLE = 'Bitmaps';
const SECTION_HELP =
  'Reachable android.graphics.Bitmap instances from the Java heap dump ' +
  '(heap_graph_bitmaps), grouped by dimensions and storage backing (heap, ' +
  'ashmem, hardware), plus content-hash duplicate detection when HPROF field ' +
  'values are present.';

// One reachable-bitmap group at the latest dump: (dimensions, storage backing)
// with its count and sizes. width/height are undefined on proto-format heap
// graphs (only ART HPROF dumps record field values).
interface BitmapGroup {
  width?: number;
  height?: number;
  storage?: string;
  count: number;
  selfSize: number;
  nativeSize: number;
}

interface BitmapsData {
  // All dumps with reachable bitmaps, ts-ascending (empty → none).
  readonly dumps: {ts: time}[];
  // Bitmap groups per dump, keyed by dump ts (raw bigint).
  readonly groupsByTs: ReadonlyMap<bigint, BitmapGroup[]>;
  // Reachable Java heap + registered native per dump (for the "share of Java
  // retained" card), keyed by dump ts.
  readonly javaRetainedByTs: ReadonlyMap<bigint, number>;
}

async function loadBitmapsData(
  trace: Trace,
  upid: number,
): Promise<BitmapsData> {
  await trace.engine.query(
    'INCLUDE PERFETTO MODULE android.memory.heap_graph.bitmap;',
  );
  const groupsByTs = new Map<bigint, BitmapGroup[]>();
  const res = await trace.engine.query(`
    SELECT
      b.graph_sample_ts AS ts,
      b.width AS width,
      b.height AS height,
      b.bitmap_storage_type AS storage,
      COUNT(*) AS cnt,
      CAST(ifnull(SUM(b.self_size), 0) AS INT) AS self_size,
      CAST(ifnull(SUM(b.native_size), 0) AS INT) AS native_size
    FROM heap_graph_bitmaps b
    WHERE b.upid = ${upid} AND b.reachable
    GROUP BY b.graph_sample_ts, b.width, b.height, b.bitmap_storage_type
    ORDER BY b.graph_sample_ts ASC
  `);
  for (
    const it = res.iter({
      ts: LONG,
      width: NUM_NULL,
      height: NUM_NULL,
      storage: STR_NULL,
      cnt: NUM,
      self_size: NUM,
      native_size: NUM,
    });
    it.valid();
    it.next()
  ) {
    let list = groupsByTs.get(it.ts);
    if (list === undefined) {
      list = [];
      groupsByTs.set(it.ts, list);
    }
    list.push({
      width: it.width ?? undefined,
      height: it.height ?? undefined,
      storage: it.storage ?? undefined,
      count: it.cnt,
      selfSize: it.self_size,
      nativeSize: it.native_size,
    });
  }
  const dumps = Array.from(groupsByTs.keys())
    .sort((a, b) => (a < b ? -1 : a > b ? 1 : 0))
    .map((ts) => ({ts: Time.fromRaw(ts)}));

  const javaRetainedByTs = new Map<bigint, number>();
  try {
    await trace.engine.query(
      'INCLUDE PERFETTO MODULE android.memory.heap_graph.heap_graph_stats;',
    );
    const statsRes = await trace.engine.query(`
      SELECT
        s.graph_sample_ts AS ts,
        CAST(s.reachable_heap_size + s.reachable_native_alloc_registry_size
          AS INT) AS retained
      FROM android_heap_graph_stats s
      WHERE s.upid = ${upid}
    `);
    for (
      const it = statsRes.iter({ts: LONG, retained: NUM});
      it.valid();
      it.next()
    ) {
      javaRetainedByTs.set(it.ts, Math.max(0, it.retained));
    }
  } catch {
    // No heap-graph stats - leave the "of Java retained" card hidden.
  }

  return {dumps, groupsByTs, javaRetainedByTs};
}

// Pixel bytes for non-heap backings (ashmem / hardware) are not part of
// self/native size - estimate them as w*h*4 when dimensions are known.
function bytesOf(g: BitmapGroup): number {
  const estPixels =
    g.storage !== 'heap' && g.width !== undefined && g.height !== undefined
      ? g.width * g.height * 4 * g.count
      : 0;
  return g.selfSize + g.nativeSize + estPixels;
}

// Group bitmaps by dimensions only (current dump's count + bytes per size).
function groupByDims(
  groups: BitmapGroup[],
): Map<string, {count: number; bytes: number}> {
  const byDims = new Map<string, {count: number; bytes: number}>();
  for (const g of groups) {
    const key =
      g.width !== undefined && g.height !== undefined
        ? `${g.width}×${g.height}`
        : 'unknown';
    const e = byDims.get(key) ?? {count: 0, bytes: 0};
    e.count += g.count;
    e.bytes += bytesOf(g);
    byDims.set(key, e);
  }
  return byDims;
}

export interface BitmapsGalleryFilter {
  readonly filterKey?: string;
  readonly dimensions?: string;
}

export interface BitmapsSectionAttrs {
  readonly trace: Trace;
  readonly upid: number;
  // The page-wide selection (by ts). Undefined → latest dump.
  readonly selTs?: time;
  readonly baseTs?: time;
  // Syncs the active Java heap dump before following an anchor link.
  readonly onSelectDump?: (ts: time) => void;
  // Jump to the Java → Bitmaps view (optionally filtered to specific
  // dimensions or a duplicate-pixel group key).
  readonly onOpenBitmapsGallery?: (
    ts: time,
    filter?: BitmapsGalleryFilter,
  ) => void;
}

export class BitmapsSection implements m.ClassComponent<BitmapsSectionAttrs> {
  private readonly slot = new AsyncMemo<BitmapsData>();
  private readonly dupSlot = new AsyncMemo<readonly DuplicateBitmapGroup[]>();

  onremove() {
    this.slot.dispose();
    this.dupSlot.dispose();
  }

  view({attrs}: m.Vnode<BitmapsSectionAttrs>): m.Children {
    const {trace, upid, selTs, baseTs} = attrs;
    const data = this.slot.use({
      key: {traceId: trace.traceInfo.uuid, upid},
      compute: () => loadBitmapsData(trace, upid),
      // Emulate an empty response
      // queryFn: async () => ({
      //   dumps: [],
      //   groupsByTs: new Map<bigint, BitmapGroup[]>(),
      //   javaRetainedByTs: new Map<bigint, number>(),
      // }),
    }).data;
    if (data === undefined) {
      return loadingPanel({title: TITLE, help: SECTION_HELP}); // Still loading.
    }
    if (data.dumps.length === 0) {
      return emptyPanel({
        title: TITLE,
        help: SECTION_HELP,
        message: 'No reachable bitmaps found',
        detail:
          'This trace has no Java heap graph, or the process allocated none.',
      });
    }

    // Resolve the selection to dumps. No selection → latest.
    const cur = nearestByTs(data.dumps, selTs)!;
    const baseDump =
      baseTs !== undefined ? nearestByTs(data.dumps, baseTs) : undefined;
    const comparing = baseDump !== undefined && baseDump.ts !== cur.ts;

    // Content-hash duplicate bitmaps (available on HPROF dumps with field
    // values). Shares the exact query implementation with HDE.
    const duplicateGroups =
      this.dupSlot.use({
        key: {
          traceId: trace.traceInfo.uuid,
          upid,
          dumpTs: cur.ts.toString(),
        },
        compute: async () => {
          const hasFields = await hdeQueries.hasFieldValues(trace.engine);
          if (!hasFields) return [];
          return hdeQueries.getDuplicateBitmaps(trace.engine, {
            upid,
            ts: cur.ts,
            processName: null,
            pid: null,
          });
        },
        retainOn: ['dumpTs'],
      }).data ?? [];
    const totalDupWasted = duplicateGroups.reduce(
      (s, g) => s + g.wastedBytes,
      0,
    );
    const groups = data.groupsByTs.get(cur.ts) ?? [];
    const baseGroups = comparing
      ? (data.groupsByTs.get(baseDump.ts) ?? [])
      : [];

    const totalCount = groups.reduce((s, g) => s + g.count, 0);
    const totalBytes = groups.reduce((s, g) => s + bytesOf(g), 0);
    const baseCount = baseGroups.reduce((s, g) => s + g.count, 0);
    const baseBytes = baseGroups.reduce((s, g) => s + bytesOf(g), 0);
    const heapBytes = groups
      .filter((g) => g.storage === 'heap')
      .reduce((s, g) => s + g.selfSize + g.nativeSize, 0);
    const ashmemBytes = groups
      .filter((g) => g.storage === 'ashmem')
      .reduce((s, g) => s + bytesOf(g), 0);

    const byDims = groupByDims(groups);
    const byDimsBase = comparing ? groupByDims(baseGroups) : undefined;
    const dims = Array.from(byDims.entries()).map(([key, e]) => ({key, ...e}));
    const bySize = dims.slice().sort((a, b) => b.bytes - a.bytes);
    const byCount = dims.slice().sort((a, b) => b.count - a.count);
    const hasDims = dims.some((d) => d.key !== 'unknown');
    const largest = bySize[0]!;

    const javaRetained = data.javaRetainedByTs.get(cur.ts) ?? 0;
    // Bitmap heap-self + registered-native bytes (excludes the estimated ashmem
    // pixels, which aren't part of the Java retained total) as a % of the
    // dump's reachable heap + native, with the baseline equivalent for the diff.
    const bitmapHeapNative = groups.reduce(
      (s, g) => s + g.selfSize + g.nativeSize,
      0,
    );
    const javaRetainedPct =
      javaRetained > 0 ? (bitmapHeapNative / javaRetained) * 100 : 0;
    const baseJavaRetained = comparing
      ? (data.javaRetainedByTs.get(baseDump.ts) ?? 0)
      : 0;
    const baseBitmapHeapNative = baseGroups.reduce(
      (s, g) => s + g.selfSize + g.nativeSize,
      0,
    );
    const baseJavaRetainedPct =
      baseJavaRetained > 0
        ? (baseBitmapHeapNative / baseJavaRetained) * 100
        : 0;
    const javaRetainedPtsDelta = javaRetainedPct - baseJavaRetainedPct;

    const onOpenGallery = attrs.onOpenBitmapsGallery;
    const dimLinkCell = (
      label: string,
      filter: {readonly filterKey?: string; readonly dimensions?: string},
    ): m.Children =>
      onOpenGallery !== undefined
        ? m(
            'a.pf-memscope-table__linkcell',
            {
              href: heapDumpBitmapsHref(upid, filter),
              onclick: (e: MouseEvent) => {
                e.stopPropagation();
                attrs.onSelectDump?.(cur.ts);
              },
            },
            [
              label,
              m(Icon, {
                icon: 'open_in_new',
                className: 'pf-memscope-table__linkicon',
              }),
            ],
          )
        : label;

    const dimRows = (
      list: {key: string; count: number; bytes: number}[],
    ): TopTableRow[] =>
      list.slice(0, 5).map((d) => {
        const base = byDimsBase?.get(d.key);
        const shareFrac = totalBytes > 0 ? d.bytes / totalBytes : 0;
        const baseShareFrac =
          base !== undefined && baseBytes > 0 ? base.bytes / baseBytes : 0;
        const targetDim = d.key === 'unknown' ? '0\u00d70' : d.key;
        return {
          title:
            onOpenGallery !== undefined
              ? `Inspect ${d.count.toLocaleString()} ${d.key} bitmap${d.count === 1 ? '' : 's'} in Java → Bitmaps`
              : undefined,
          onclick:
            onOpenGallery !== undefined
              ? () => onOpenGallery(cur.ts, {dimensions: targetDim})
              : undefined,
          cells: [
            dimLinkCell(d.key, {dimensions: targetDim}),
            deltaCell(
              d.count.toLocaleString(),
              base !== undefined ? d.count - base.count : undefined,
              comparing,
              formatCountDelta,
            ),
            deltaCell(
              formatBytes(d.bytes),
              base !== undefined ? d.bytes - base.bytes : undefined,
              comparing,
            ),
            // Share of all bitmap bytes, with the change in share (percentage
            // points, this snapshot's total vs the baseline's) below in diff mode.
            deltaCell(
              m(ProgressBar, {pct: shareFrac * 100}),
              comparing ? (shareFrac - baseShareFrac) * 100 : undefined,
              comparing,
              (n) =>
                n === 0 ? '±0 pts' : `${n > 0 ? '+' : ''}${n.toFixed(1)} pts`,
            ),
          ],
        };
      });

    return m(
      Panel,
      m(Panel.Header, {
        title: TITLE,
        help: SECTION_HELP,
        controls:
          attrs.onOpenBitmapsGallery !== undefined &&
          m(Button, {
            label: 'Inspect Bitmap Gallery',
            icon: 'photo_library',
            variant: ButtonVariant.Outlined,
            compact: true,
            onclick: () => attrs.onOpenBitmapsGallery?.(cur.ts),
          }),
      }),
      m(
        Panel.Body,
        m(Stack, {spacing: 'large'}, [
          m(BillboardStrip, [
            statCard([
              {
                label: 'Total bitmaps',
                value: totalCount.toLocaleString(),
                sub: comparing
                  ? deltaText(
                      totalCount - baseCount,
                      `Δ ${formatCountDelta(totalCount - baseCount)} vs baseline`,
                    )
                  : 'live android.graphics.Bitmap',
                help:
                  'Count of reachable android.graphics.Bitmap instances in ' +
                  'this Java heap dump.',
              },
            ]),
            statCard([
              {
                label: 'Bitmap memory',
                value: formatBytes(totalBytes),
                sub: comparing
                  ? deltaText(
                      totalBytes - baseBytes,
                      `Δ ${formatDelta(totalBytes - baseBytes)} vs baseline`,
                    )
                  : `${formatBytes(heapBytes)} heap - ${formatBytes(
                      ashmemBytes,
                    )} ashmem (est.)`,
                help:
                  'Combined Java + registered-native memory of heap-backed ' +
                  'bitmaps plus estimated pixel buffer size for ' +
                  'ashmem/hardware-backed bitmaps.',
              },
            ]),
            hasDims &&
              statCard([
                {
                  label: 'Largest group',
                  value: formatBytes(largest.bytes),
                  sub: `${largest.key} ×${largest.count}`,
                  help:
                    'Bitmap dimension bucket (width × height) consuming the ' +
                    'most total bitmap memory in this dump.',
                },
              ]),
            javaRetained > 0 &&
              statCard([
                {
                  label: 'Of Java retained',
                  value: `${Math.round(javaRetainedPct)}%`,
                  sub: comparing
                    ? deltaText(
                        javaRetainedPtsDelta,
                        `Δ ${javaRetainedPtsDelta >= 0 ? '+' : ''}${Math.round(
                          javaRetainedPtsDelta,
                        )} pts vs baseline`,
                      )
                    : 'share of heap + native',
                  help:
                    'Share of total reachable Java heap + registered native ' +
                    'memory accounted for by bitmaps (excludes estimated ' +
                    'ashmem pixels not in the Java heap total).',
                },
              ]),
            duplicateGroups.length > 0 &&
              statCard([
                {
                  label: 'Duplicate waste',
                  value: formatBytes(totalDupWasted),
                  sub: `${duplicateGroups.length} identical pixel ${duplicateGroups.length === 1 ? 'group' : 'groups'}`,
                  help:
                    'Bytes recoverable by deduplicating bitmaps with ' +
                    'identical pixel content (keeps one copy per group).',
                },
              ]),
          ]),
          hasDims &&
            m('.pf-memscope-tables', [
              topTable({
                title: 'Largest bitmaps',
                cols: [
                  {label: 'Dimensions'},
                  {label: 'Count', num: true},
                  {label: 'Size', num: true},
                  {label: 'Share of all bitmap', num: true},
                ],
                rows: dimRows(bySize),
              }),
              topTable({
                title: 'Most frequent bitmaps',
                cols: [
                  {label: 'Dimensions'},
                  {label: 'Count', num: true},
                  {label: 'Size', num: true},
                  {label: 'Share of all bitmap', num: true},
                ],
                rows: dimRows(byCount),
              }),
            ]),
          duplicateGroups.length > 0 &&
            topTable({
              title: 'Duplicate bitmaps (identical pixel data)',
              cols: [
                {label: 'Dimensions'},
                {label: 'Copies', num: true},
                {label: 'Total', num: true},
                {label: 'Wasted', num: true},
              ],
              rows: duplicateGroups.slice(0, 8).map((g): TopTableRow => ({
                title:
                  onOpenGallery !== undefined
                    ? `Inspect ${g.count.toLocaleString()} identical ${g.width}×${g.height} bitmaps in Java → Bitmaps`
                    : undefined,
                onclick:
                  onOpenGallery !== undefined
                    ? () => onOpenGallery(cur.ts, {filterKey: g.groupKey})
                    : undefined,
                cells: [
                  dimLinkCell(`${g.width}×${g.height}`, {
                    filterKey: g.groupKey,
                  }),
                  g.count.toLocaleString(),
                  formatBytes(g.totalBytes),
                  formatBytes(g.wastedBytes),
                ],
              })),
            }),
        ]),
      ),
    );
  }
}
