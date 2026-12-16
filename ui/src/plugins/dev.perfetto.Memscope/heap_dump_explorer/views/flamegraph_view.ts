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
import {download} from '../../../../base/download_utils';
import type {Trace} from '../../../../public/trace';
import type {time} from '../../../../base/time';
import {
  TreeExplorerFetcher,
  type TreeExplorerQueryMetric,
} from '../../../../components/tree_explorer_fetcher';
import {Memo} from '../../../../base/memo';
import {TreeExplorerPanel} from '../../../../components/tree_explorer_panel';
import type {
  TreeExplorerState,
  TreeExplorerOptionalAction,
} from '../../../../widgets/tree_explorer';
import {AsyncMemo} from '../../../../base/async_memo';
import {
  isHeapGraphIncomplete,
  incompleteFlamegraphModal,
} from '../../../dev.perfetto.HeapProfile/incomplete_flamegraph';
import {
  convertTrace,
  type PprofProfileType,
} from '../../../../base/trace_converter';
import {TRACECONV_ENABLED} from '../../../../virtual/build_config';

import {showModal} from '../../../../widgets/modal';
import {
  mergedClassNodeIcon,
  mergedClassNodeTooltipRenderer,
} from '../../../../components/merged_class_flamegraph_hooks';
import {
  MERGED_CLASS_FLAMEGRAPH_PROPERTY,
  MERGED_CLASS_PROPERTY,
  mergedClassColumnSql,
} from '../../../dev.perfetto.HeapProfile/merged_class_sql';
import {NUM} from '../../../../trace_processor/query_result';

// Referenced by session.openFlamegraphPivotedAt.
export const METRIC_OBJECT_SIZE = 'Object Size';
export const METRIC_DOMINATED_OBJECT_SIZE = 'Dominated Object Size';

interface FlamegraphViewAttrs {
  readonly trace: Trace;
  readonly upid: number;
  readonly ts: time;
  readonly state: TreeExplorerState | undefined;
  readonly onStateChange: (state: TreeExplorerState) => void;
  // Open the flamegraph-objects tab for `pathHashes` (CSV).
  readonly onShowObjects: (pathHashes: string, isDominator: boolean) => void;
}

// path_hash_stable is exposed unaggregatable (and CAST to TEXT in SQL,
// since the stdlib emits it as INT64 and the flamegraph reads
// unaggregatable columns as STR_NULL) so it lands in `matchingColumns`
// — that's what lets a PIVOT filter target a specific node by its hash.
// Hidden from the tooltip via `isVisible: false`.
const UNAGG_PROPS = [
  {name: 'root_type', displayName: 'Root Type'},
  {name: 'heap_type', displayName: 'Heap Type'},
  MERGED_CLASS_FLAMEGRAPH_PROPERTY,
  {
    name: 'path_hash_stable',
    displayName: 'Path Hash',
    isVisible: () => false,
  },
];

// Flag potentially merged classes (see merged_class_sql.ts).
const MERGED_CLASS_NODE_ICON = mergedClassNodeIcon(MERGED_CLASS_PROPERTY);
const MERGED_CLASS_NODE_TOOLTIP = mergedClassNodeTooltipRenderer(
  MERGED_CLASS_PROPERTY,
);

const SELF_COUNT_AGG_PROP = {
  name: 'self_count',
  displayName: 'Self Count',
  mergeAggregation: 'SUM' as const,
};

// Build a JAVA_HEAP_GRAPH metric for the BFS or dominator class tree,
// projecting `valueColumn` as `value` and the other column for tooltips.
function buildMetric(
  upid: number,
  ts: time,
  name: string,
  unit: string,
  valueColumn: 'self_size' | 'self_count',
  isDominator: boolean,
  showObjectsAction: TreeExplorerOptionalAction,
): TreeExplorerQueryMetric {
  const tree = isDominator
    ? '_heap_graph_dominator_class_tree'
    : '_heap_graph_class_tree';
  const dependencyModule = isDominator
    ? 'android.memory.heap_graph.dominator_class_tree'
    : 'android.memory.heap_graph.class_tree';
  const otherCol = valueColumn === 'self_size' ? 'self_count' : 'self_size';
  return {
    name,
    unit,
    dependencySql: `include perfetto module ${dependencyModule};`,
    statement: `
      select
        id,
        parent_id as parentId,
        ifnull(name, 'unknown') as name,
        root_type,
        heap_type,
        ${valueColumn} as value,
        ${otherCol},
        CAST(path_hash_stable AS TEXT) AS path_hash_stable,
        ${mergedClassColumnSql('t.name', upid, ts)}
      from ${tree} t
      where graph_sample_ts = ${ts} and upid = ${upid}
    `,
    unaggregatableProperties: UNAGG_PROPS,
    aggregatableProperties:
      valueColumn === 'self_size' ? [SELF_COUNT_AGG_PROP] : [],
    optionalNodeActions: [showObjectsAction],
  };
}

interface MetricSpec {
  readonly name: string;
  readonly unit: string;
  readonly valueColumn: 'self_size' | 'self_count';
  readonly isDominator: boolean;
}

const METRIC_SPECS: ReadonlyArray<MetricSpec> = [
  {
    name: METRIC_OBJECT_SIZE,
    unit: 'B',
    valueColumn: 'self_size',
    isDominator: false,
  },
  {
    name: 'Object Count',
    unit: '',
    valueColumn: 'self_count',
    isDominator: false,
  },
  {
    name: METRIC_DOMINATED_OBJECT_SIZE,
    unit: 'B',
    valueColumn: 'self_size',
    isDominator: true,
  },
  {
    name: 'Dominated Object Count',
    unit: '',
    valueColumn: 'self_count',
    isDominator: true,
  },
];

function buildHeapGraphMetrics(
  upid: number,
  ts: time,
  onShowObjects: (pathHashes: string, isDominator: boolean) => void,
): ReadonlyArray<TreeExplorerQueryMetric> {
  const showObjectsAction = (
    isDominator: boolean,
  ): TreeExplorerOptionalAction => ({
    name: 'Show objects from this class',
    icon: 'data_object',
    category: 'DRILL',
    description: 'List the individual objects of this class.',
    execute: async ({properties}) => {
      const pathHashes = properties.get('path_hash_stable');
      if (pathHashes === undefined) return;
      onShowObjects(pathHashes, isDominator);
    },
  });
  return METRIC_SPECS.map((s) =>
    buildMetric(
      upid,
      ts,
      s.name,
      s.unit,
      s.valueColumn,
      s.isDominator,
      showObjectsAction(s.isDominator),
    ),
  );
}

export function FlamegraphView(): m.Component<FlamegraphViewAttrs> {
  // The fetcher is created for the dump it serves and disposed by the memo when
  // the dump changes or when this view is removed.
  const fetcherMemo = new Memo<TreeExplorerFetcher>();

  // Mirrors dev.perfetto.HeapProfile: if the heap graph is incomplete we gate
  // the flamegraph behind a dismissible warning modal. Keyed by dump so it
  // re-arms when the dump changes; the check runs (and the modal is shown) only
  // when this view is rendered, i.e. when the flamegraph tab is active.
  const incompleteSlot = new AsyncMemo<{
    isIncomplete: boolean;
    dismissed: boolean;
  }>();

  // Keep a mutable ref to the latest onShowObjects callback so fetcherMemo's
  // cached TreeExplorerFetcher doesn't hold a stale snapSelection closure when
  // diff mode or the active smaps snapshot changes while (upid, ts) stays same.
  let latestOnShowObjects:
    ((pathHashes: string, isDominator: boolean) => void) | undefined;

  return {
    view({attrs}) {
      latestOnShowObjects = attrs.onShowObjects;
      const fetcher = fetcherMemo.use({
        key: {upid: attrs.upid, ts: attrs.ts},
        compute: () =>
          new TreeExplorerFetcher(
            attrs.trace,
            buildHeapGraphMetrics(attrs.upid, attrs.ts, (h, d) =>
              latestOnShowObjects?.(h, d),
            ),
          ),
      });

      const incomplete = incompleteSlot.use({
        key: {upid: attrs.upid, ts: attrs.ts},
        compute: async () => ({
          isIncomplete: await isHeapGraphIncomplete(attrs.trace),
          dismissed: false,
        }),
      }).data;

      return [
        incomplete !== undefined &&
          incomplete.isIncomplete &&
          !incomplete.dismissed &&
          incompleteFlamegraphModal(attrs.trace, () => {
            incomplete.dismissed = true;
          }),
        m(TreeExplorerPanel, {
          fetcher,
          state: attrs.state,
          onStateChange: attrs.onStateChange,
          nodeIcon: MERGED_CLASS_NODE_ICON,
          renderNodeTooltip: MERGED_CLASS_NODE_TOOLTIP,
          extraDownloadItems: TRACECONV_ENABLED
            ? [
                {
                  label: 'Pprof profile (.pb)',
                  icon: 'file_download',
                  description:
                    'Whole snapshot, converted from the trace: filters, the ' +
                    'selected measure and the view direction are not applied.',
                  title:
                    'Download the full profile as pprof, for use with pprof tools',
                  onDownload: () =>
                    downloadPprof(attrs.trace, attrs.upid, attrs.ts),
                },
              ]
            : [],
        }),
      ];
    },
    onremove() {
      fetcherMemo.dispose();
      incompleteSlot.dispose();
    },
  };
}

const HEAP_PPROFILE_TYPE: PprofProfileType = 'java-heap';

async function downloadPprof(trace: Trace, upid: number, ts: time) {
  const pid = await trace.engine.query(
    `select pid from process where upid = ${upid}`,
  );
  if (!trace.traceInfo.downloadable) {
    showModal({
      title: 'Download not supported',
      content: m('div', 'This trace file does not support downloads'),
    });
    return;
  }
  const blob = await trace.getTraceFile();
  const result = await convertTrace(blob, {
    format: 'pprof',
    profileType: HEAP_PPROFILE_TYPE,
    pid: pid.firstRow({pid: NUM}).pid,
    ts,
    onStatus: (s) => trace.omnibox.showStatusMessage(s),
  });
  if (!result.ok) {
    showModal({
      title: 'Pprof conversion failed',
      content: m('div', result.error.message),
    });
    return;
  }
  download({content: result.result.buffer, fileName: result.result.name});
}
