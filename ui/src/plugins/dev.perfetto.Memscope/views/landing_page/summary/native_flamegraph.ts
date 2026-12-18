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

// Full-height interactive Native Heap Profile (heapprofd) explorer with
// Flamegraph, Allocation Tree, and Top Allocators subpages that share filter,
// metric, heap, and query-fetcher state across navigation.

import m from 'mithril';
import {AsyncMemo} from '../../../../../base/async_memo';
import {Memo} from '../../../../../base/memo';
import {sqliteString} from '../../../../../base/string_utils';
import {Time, type time} from '../../../../../base/time';
import {formatDuration} from '../../../../../components/time_utils';
import {
  metricsFromTableOrSubquery,
  TreeExplorerFetcher,
  type TreeExplorerQueryMetric,
} from '../../../../../components/tree_explorer_fetcher';
import {TreeExplorerPanel} from '../../../../../components/tree_explorer_panel';
import type {Trace} from '../../../../../public/trace';
import {STR} from '../../../../../trace_processor/query_result';
import {
  Button,
  ButtonGroup,
  ButtonVariant,
} from '../../../../../widgets/button';
import {DetailsShell} from '../../../../../widgets/details_shell';
import {EmptyState} from '../../../../../widgets/empty_state';
import {
  createDefaultTreeExplorerState,
  updateTreeExplorerState,
  type TreeExplorerDisplayMode,
  type TreeExplorerMetric,
  type TreeExplorerState,
} from '../../../../../widgets/tree_explorer';

const DISPLAY_MODE_TITLE: Record<TreeExplorerDisplayMode, string> = {
  flamegraph: 'Native Heap Flamegraph',
  tree: 'Native Allocation Tree',
  flat: 'Top Native Allocators',
};

const ALL_HEAPS = '__all__';

async function loadNativeHeaps(
  trace: Trace,
  upid: number,
): Promise<readonly string[]> {
  const res = await trace.engine.query(`
    SELECT DISTINCT ifnull(heap_name, 'libc.malloc') AS heap_name
    FROM heap_profile_allocation
    WHERE upid = ${upid}
    ORDER BY heap_name ASC
  `);
  const heaps: string[] = [];
  for (const it = res.iter({heap_name: STR}); it.valid(); it.next()) {
    heaps.push(it.heap_name);
  }
  return heaps;
}

function normalizeWindow(
  fromTs: time | undefined,
  toTs: time | undefined,
): {readonly lo?: time; readonly hi?: time} {
  if (fromTs !== undefined && toTs !== undefined && fromTs > toTs) {
    return {lo: toTs, hi: fromTs};
  }
  return {lo: fromTs, hi: toTs};
}

function buildNativeMetrics(
  upid: number,
  fromTs: time | undefined,
  toTs: time | undefined,
  heapName: string,
): ReadonlyArray<TreeExplorerQueryMetric> {
  const {lo, hi} = normalizeWindow(fromTs, toTs);
  const windowWhere =
    (lo !== undefined ? ` AND a.ts > ${lo}` : '') +
    (hi !== undefined ? ` AND a.ts <= ${hi}` : '');
  const heapWhere =
    heapName !== ALL_HEAPS
      ? ` AND ifnull(a.heap_name, 'libc.malloc') = ${sqliteString(heapName)}`
      : '';

  return metricsFromTableOrSubquery({
    tableOrSubquery: `
      (
        WITH alloc_class AS (
          SELECT callsite_id, IIF(SUM(count) > 0, 1, 0) AS positive_alloc
          FROM heap_profile_allocation a
          WHERE a.upid = ${upid}${windowWhere}${heapWhere}
          GROUP BY callsite_id
        )
        SELECT
          id,
          parent_id AS parentId,
          name,
          mapping_name,
          source_file || ':' || line_number AS source_location,
          self_size,
          self_count,
          self_alloc_size,
          self_alloc_count
        FROM _android_heap_profile_callstacks_for_allocations!((
          SELECT
            a.callsite_id,
            IIF(positive_alloc, a.size, 0) AS size,
            IIF(positive_alloc, a.count, 0) AS count,
            MAX(a.size, 0) AS alloc_size,
            MAX(a.count, 0) AS alloc_count
          FROM heap_profile_allocation a
          JOIN alloc_class USING (callsite_id)
          WHERE a.upid = ${upid}${windowWhere}${heapWhere}
        ))
      )
    `,
    tableMetrics: [
      {
        name: 'Unreleased Size',
        unit: 'B',
        columnName: 'self_size',
      },
      {
        name: 'Unreleased Count',
        unit: '',
        columnName: 'self_count',
      },
      {
        name: 'Total Allocated Size',
        unit: 'B',
        columnName: 'self_alloc_size',
      },
      {
        name: 'Total Allocated Count',
        unit: '',
        columnName: 'self_alloc_count',
      },
    ],
    dependencySql:
      'include perfetto module android.memory.heap_profile.callstacks',
    unaggregatableProperties: [{name: 'mapping_name', displayName: 'Mapping'}],
    aggregatableProperties: [
      {
        name: 'source_location',
        displayName: 'Source Location',
        mergeAggregation: 'ONE_OR_SUMMARY',
      },
    ],
    nameColumnLabel: 'Symbol',
  });
}

// Shared state across the three Native Heap sidebar subpages (Flamegraph,
// Allocation Tree, Top Allocators) so filters, metric selection, view
// direction, heap selection, and the underlying TreeExplorerFetcher stay in
// sync when switching between subpages.
export class NativeHeapState {
  private readonly heapsSlot = new AsyncMemo<readonly string[]>();
  private readonly fetcherMemo = new Memo<TreeExplorerFetcher>();
  private activeContext?: {readonly traceId: string; readonly upid: number};
  private selectedHeap = ALL_HEAPS;
  private treeState?: TreeExplorerState;

  syncContext(traceId: string, upid: number): void {
    if (
      this.activeContext?.traceId !== traceId ||
      this.activeContext?.upid !== upid
    ) {
      this.activeContext = {traceId, upid};
      this.selectedHeap = ALL_HEAPS;
      this.treeState = undefined;
    }
  }

  getHeaps(trace: Trace, upid: number): readonly string[] | undefined {
    return this.heapsSlot.use({
      key: {traceId: trace.traceInfo.uuid, upid},
      compute: () => loadNativeHeaps(trace, upid),
    }).data;
  }

  getActiveHeap(heaps: readonly string[]): string {
    return this.selectedHeap === ALL_HEAPS || heaps.includes(this.selectedHeap)
      ? this.selectedHeap
      : ALL_HEAPS;
  }

  setSelectedHeap(heap: string): void {
    this.selectedHeap = heap;
  }

  getFetcher(
    trace: Trace,
    upid: number,
    baseTs: time | undefined,
    selTs: time | undefined,
    activeHeap: string,
  ): TreeExplorerFetcher {
    const {lo, hi} = normalizeWindow(baseTs, selTs);
    return this.fetcherMemo.use({
      key: {
        traceId: trace.traceInfo.uuid,
        upid,
        from: lo !== undefined ? lo.toString() : null,
        to: hi !== undefined ? hi.toString() : null,
        heap: activeHeap,
      },
      compute: () =>
        new TreeExplorerFetcher(
          trace,
          buildNativeMetrics(upid, lo, hi, activeHeap),
        ),
    });
  }

  getTreeState(
    metrics: ReadonlyArray<TreeExplorerMetric>,
    displayMode: TreeExplorerDisplayMode,
  ): TreeExplorerState {
    if (this.treeState === undefined) {
      this.treeState = createDefaultTreeExplorerState(metrics);
    } else {
      const updated = updateTreeExplorerState(this.treeState, metrics);
      if (updated !== this.treeState) {
        this.treeState = updated;
      }
    }
    return this.treeState.displayMode === displayMode
      ? this.treeState
      : {...this.treeState, displayMode};
  }

  setTreeState(next: TreeExplorerState): void {
    this.treeState = next;
  }

  dispose(): void {
    this.heapsSlot.dispose();
    this.fetcherMemo.dispose();
  }
}

export interface NativeFlamegraphViewAttrs {
  readonly trace: Trace;
  readonly upid: number;
  readonly selTs?: time;
  readonly baseTs?: time;
  readonly displayMode: TreeExplorerDisplayMode;
  readonly nativeState: NativeHeapState;
}

export class NativeFlamegraphView implements m.ClassComponent<NativeFlamegraphViewAttrs> {
  view({attrs}: m.Vnode<NativeFlamegraphViewAttrs>): m.Children {
    const {trace, upid, selTs, baseTs, displayMode, nativeState} = attrs;
    nativeState.syncContext(trace.traceInfo.uuid, upid);

    const heaps = nativeState.getHeaps(trace, upid);
    if (heaps === undefined) {
      return m(EmptyState, {
        icon: 'hourglass',
        title: 'Loading native heap profile…',
        fillHeight: true,
      });
    }

    if (heaps.length === 0) {
      return m(
        EmptyState,
        {
          icon: 'local_fire_department',
          title: 'No native heap profile (heapprofd) data for this process',
          fillHeight: true,
        },
        'Capture a heapprofd profile to inspect native allocation flamegraphs.',
      );
    }

    const activeHeap = nativeState.getActiveHeap(heaps);
    const fetcher = nativeState.getFetcher(
      trace,
      upid,
      baseTs,
      selTs,
      activeHeap,
    );
    const treeState = nativeState.getTreeState(fetcher.metrics, displayMode);

    const {lo, hi} = normalizeWindow(baseTs, selTs);
    const fmtTs = (ts: time) =>
      formatDuration(trace, Time.diff(ts, trace.traceInfo.start));
    const windowLabel =
      lo !== undefined && hi !== undefined
        ? `Δ window ${fmtTs(lo)} → ${fmtTs(hi)}`
        : hi !== undefined
          ? `Cumulative up to ${fmtTs(hi)}`
          : 'Full trace (cumulative unreleased)';

    return m(
      DetailsShell,
      {
        title: DISPLAY_MODE_TITLE[displayMode],
        description: windowLabel,
        fillHeight: true,
        buttons:
          heaps.length > 1 &&
          m(ButtonGroup, [
            m(Button, {
              label: 'All heaps',
              variant: ButtonVariant.Outlined,
              active: activeHeap === ALL_HEAPS,
              onclick: () => {
                nativeState.setSelectedHeap(ALL_HEAPS);
              },
            }),
            heaps.map((h) =>
              m(Button, {
                key: h,
                label: h,
                variant: ButtonVariant.Outlined,
                active: activeHeap === h,
                onclick: () => {
                  nativeState.setSelectedHeap(h);
                },
              }),
            ),
          ]),
      },
      m(TreeExplorerPanel, {
        fetcher,
        state: treeState,
        hideDisplayModeTabs: true,
        onStateChange: (next) => {
          nativeState.setTreeState({...next, displayMode});
        },
      }),
    );
  }
}
