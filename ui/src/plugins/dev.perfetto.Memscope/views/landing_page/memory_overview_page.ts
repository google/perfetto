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

// Unified Memory Explorer ("Capture Rail & Ribbon"): full-width horizontal
// workbench with two tailored first-class layouts:
//   1. Single Heap Dump Mode: slim Process & Heap header + unified HDE
//      horizontal ribbon (Overview | Flamegraph | Classes | ... + dynamic tabs),
//      zero timeline chrome or disabled domain tabs.
//   2. Memscope Recorded Trace Mode: Row 1 Context & Domain Segmented Control
//      + Row 2 collapsible full-width Aligned Capture-Column Timeline
//      + Row 3 contextual Java sub-view ribbon with active-dump switcher.

import m from 'mithril';
import {assertUnreachable} from '../../../../base/assert';
import {AsyncMemo} from '../../../../base/async_memo';
import {classNames} from '../../../../base/classnames';
import {Gate} from '../../../../base/mithril_utils';
import {Time, type time} from '../../../../base/time';
import type {Storage, Trace} from '../../../../public/trace';
import type {Engine} from '../../../../trace_processor/engine';
import {
  LONG,
  NUM,
  NUM_NULL,
  STR_NULL,
} from '../../../../trace_processor/query_result';
import {Button, ButtonVariant} from '../../../../widgets/button';
import {Intent} from '../../../../widgets/common';
import {EmptyState} from '../../../../widgets/empty_state';
import {Icon} from '../../../../widgets/icon';
import {MenuItem, PopupMenu} from '../../../../widgets/menu';
import {PopupPosition} from '../../../../widgets/popup';
import type {TreeExplorerDisplayMode} from '../../../../widgets/tree_explorer';
import {
  loadOomeDetails,
  OOME_DETAILS_TITLE,
  type OomeDetails,
  renderOomeDetailsGrid,
} from '../../../dev.perfetto.HeapProfile/oome_callstack_common';
import {Panel} from '../../components/panel';
import {oomBucketLabel, oomScoreBucket} from '../../process_data';
import {shortClassName} from './java_heap/components';
import {fmtHex} from './java_heap/format';
import {HeapDumpContentView} from './java_heap/heap_dump_content_view';
import {
  hasFieldValues as loadHasFieldValues,
  loadDumpsList,
} from './java_heap/queries';
import type {HeapDump} from './java_heap/types';
import {
  flamegraphObjectsPreamble,
  flamegraphQuery,
} from './java_heap/views/flamegraph_objects_view';
import {formatBytes, formatDelta} from './mem_format';
import {
  type FlamegraphNavMode,
  getStoredSelection,
  isJavaHeapView,
  type JavaHeapView,
  type MainPaneKey,
  mainPaneForView,
  memoryHref,
  type MemoryTab,
  memoryTabEquals,
  memoryTabKey,
  type MemoryView,
  type MemscopeState,
  navigateMemory,
  tabForMemoryView,
  viewForMemoryTab,
  withClearedDumpState,
  withRemovedTab,
  withStoredSelection,
} from './memory_route';
import {
  buildCaptureColumns,
  type CaptureColumn,
  findActiveCaptureColumnIndex,
  type HeroTimelineData,
  loadHeroTimelineData,
  MemoryTimelineHero,
  rssPointAtTs,
} from './memory_timeline_hero';
import {type CaptureInfo, loadCaptureInfo} from './proc_mem_overview';
import {
  loadProcessMemoryStats,
  type ProcMemStat,
  type ProcWithMem,
} from './proc_mem_stats';
import {
  type MemSelection,
  nearestByTs,
  selectedBaseTs,
  selectedJavaTs,
  selectedNativeTs,
  selectedSmapsTs,
  withSelectedJavaTs,
} from './selection';
import {SmapsDetail} from './smaps_detail';
import {BitmapsSection} from './summary/bitmaps_section';
import {JavaSection} from './summary/java_section';
import {MemoryMap} from './summary/memory_map';
import {NativeFlamegraphView} from './summary/native_flamegraph';
import {NativeSection} from './summary/native_section';
import {TraceOverview} from './summary/trace_overview';
import './memory_overview_page.scss';

export interface MemoryOverviewPageAttrs {
  readonly trace: Trace;
  readonly upid?: number;
  readonly activeView: MemoryView;
  readonly storage: Storage<MemscopeState>;
}

interface StaticJavaRibbonItem {
  readonly key: string;
  readonly view: JavaHeapView;
  readonly label: string;
  readonly icon: string;
}

const JAVA_RIBBON_ITEMS: ReadonlyArray<StaticJavaRibbonItem> = [
  {
    key: 'flamegraph',
    view: {kind: 'java-flamegraph'},
    label: 'Flamegraph',
    icon: 'local_fire_department',
  },
  {
    key: 'classes',
    view: {kind: 'java-classes'},
    label: 'Classes',
    icon: 'category',
  },
  {
    key: 'objects',
    view: {kind: 'java-objects'},
    label: 'Objects',
    icon: 'data_object',
  },
  {
    key: 'dominators',
    view: {kind: 'java-dominators'},
    label: 'Dominators',
    icon: 'account_tree',
  },
  {
    key: 'bitmaps',
    view: {kind: 'java-bitmaps'},
    label: 'Bitmaps',
    icon: 'photo_library',
  },
  {
    key: 'strings',
    view: {kind: 'java-strings'},
    label: 'Strings',
    icon: 'text_fields',
  },
  {
    key: 'arrays',
    view: {kind: 'java-arrays'},
    label: 'Arrays',
    icon: 'view_array',
  },
  {
    key: 'callstack',
    view: {kind: 'java-callstack'},
    label: 'Callstack',
    icon: 'format_list_numbered',
  },
];

function nativeViewForMode(mode: TreeExplorerDisplayMode): MemoryView {
  switch (mode) {
    case 'tree':
      return {kind: 'native-tree'};
    case 'flat':
      return {kind: 'native-allocators'};
    case 'flamegraph':
      return {kind: 'native-flamegraph'};
    default:
      assertUnreachable(mode);
  }
}

function formatUptimeShort(ns: number): string {
  const secs = Math.max(0, ns) / 1e9;
  if (secs < 60) return `${secs.toFixed(0)}s`;
  const mins = secs / 60;
  if (mins < 60) return `${Math.floor(mins)}m ${Math.round(secs % 60)}s`;
  return `${Math.floor(mins / 60)}h ${Math.round(mins % 60)}m`;
}

interface ProcessHeaderMeta {
  readonly uptimeNs?: number;
  readonly oomScoreAdj?: number;
  readonly oome?: OomeDetails;
  readonly oomeDumpTs?: time;
}

async function loadProcessHeaderMeta(
  trace: Trace,
  upid: number,
): Promise<ProcessHeaderMeta> {
  try {
    await trace.engine.query(
      'INCLUDE PERFETTO MODULE android.memory.heap_graph.heap_graph_stats;',
    );
    const res = await trace.engine.query(`
      SELECT
        s.graph_sample_ts AS dump_ts,
        s.process_uptime AS uptime,
        s.oom_score_adj AS oom_score_adj,
        s.is_out_of_memory_error AS is_oome
      FROM android_heap_graph_stats s
      WHERE s.upid = ${upid}
      ORDER BY s.graph_sample_ts DESC
      LIMIT 1
    `);
    const it = res.iter({
      dump_ts: LONG,
      uptime: NUM_NULL,
      oom_score_adj: NUM_NULL,
      is_oome: NUM_NULL,
    });
    if (!it.valid()) return {};
    const dumpTs = Time.fromRaw(it.dump_ts);
    const uptimeNs = it.uptime ?? undefined;
    const oomScoreAdj = it.oom_score_adj ?? undefined;
    const isOome = it.is_oome !== null && it.is_oome !== 0;
    let oome: OomeDetails | undefined;
    if (isOome) {
      try {
        oome = await loadOomeDetails(trace.engine, dumpTs);
      } catch {
        // OOME module or table unavailable.
      }
    }
    return {
      uptimeNs,
      oomScoreAdj,
      oome,
      oomeDumpTs: oome !== undefined ? dumpTs : undefined,
    };
  } catch {
    return {};
  }
}

interface HeapMeta {
  readonly dumps: ReadonlyArray<HeapDump>;
  readonly hasFieldValues: boolean;
}

const TAB_LABEL_MAX = 26;

function truncateTabLabel(label: string): string {
  return label.length > TAB_LABEL_MAX
    ? label.slice(0, TAB_LABEL_MAX) + '…'
    : label;
}

function defaultMemoryTabLabel(tab: MemoryTab): string {
  switch (tab.kind) {
    case 'instance':
      return `Object ${fmtHex(tab.objId)}`;
    case 'flamegraph':
      return 'Flamegraph objects';
    default:
      assertUnreachable(tab);
  }
}

async function loadMemoryTabLabel(
  engine: Engine,
  tab: MemoryTab,
): Promise<string> {
  switch (tab.kind) {
    case 'instance': {
      const res = await engine.query(`
        SELECT
          coalesce(c.deobfuscated_name, c.name) AS cls,
          od.value_string AS str
        FROM heap_graph_object o
        JOIN heap_graph_class c ON o.type_id = c.id
        LEFT JOIN heap_graph_object_data od ON o.object_data_id = od.id
        WHERE o.id = ${tab.objId}
        LIMIT 1
      `);
      const it = res.iter({cls: STR_NULL, str: STR_NULL});
      if (!it.valid()) return defaultMemoryTabLabel(tab);
      const label =
        it.str !== null
          ? `"${it.str}"`
          : it.cls !== null
            ? `${shortClassName(it.cls)} ${fmtHex(tab.objId)}`
            : defaultMemoryTabLabel(tab);
      return truncateTabLabel(label);
    }
    case 'flamegraph': {
      const preamble = flamegraphObjectsPreamble(tab.isDominator);
      const q = flamegraphQuery(tab.pathHashes, tab.isDominator);
      const res = await engine.query(
        `${preamble}; SELECT COUNT(*) AS c FROM (${q})`,
      );
      const count = res.firstRow({c: NUM}).c;
      return `Objects (${count.toLocaleString()})`;
    }
    default:
      assertUnreachable(tab);
  }
}

interface DynamicRibbonTabAttrs {
  readonly engine: Engine;
  readonly tab: MemoryTab;
  readonly href: string;
  readonly active: boolean;
  readonly onClose: () => void;
}

class DynamicRibbonTab implements m.ClassComponent<DynamicRibbonTabAttrs> {
  private readonly labelMemo = new AsyncMemo<string>();

  onremove() {
    this.labelMemo.dispose();
  }

  view({attrs}: m.Vnode<DynamicRibbonTabAttrs>) {
    const {engine, tab, href, active, onClose} = attrs;
    const label =
      this.labelMemo.use({
        key: memoryTabKey(tab),
        compute: () => loadMemoryTabLabel(engine, tab),
      }).data ?? defaultMemoryTabLabel(tab);
    const icon = tab.kind === 'flamegraph' ? 'filter_list' : 'data_object';

    return m(
      '.pf-memrail-ribbon__tab.pf-memrail-ribbon__tab--dynamic',
      {
        className: classNames(active && 'pf-memrail-ribbon__tab--active'),
      },
      [
        m('a.pf-memrail-ribbon__link', {href, title: label}, [
          m(Icon, {icon, className: 'pf-memrail-ribbon__icon'}),
          m('span.pf-memrail-ribbon__label', label),
        ]),
        m(
          'button.pf-memrail-ribbon__close',
          {
            type: 'button',
            title: `Close ${label}`,
            onclick: (e: Event) => {
              e.stopPropagation();
              onClose();
            },
          },
          m(Icon, {icon: 'close'}),
        ),
      ],
    );
  }
}

export class MemoryOverviewPage implements m.ClassComponent<MemoryOverviewPageAttrs> {
  private readonly procsSlot = new AsyncMemo<ProcWithMem>();
  private readonly heapMetaSlot = new AsyncMemo<HeapMeta>();
  private readonly captureSlot = new AsyncMemo<CaptureInfo>();
  private readonly headerMetaSlot = new AsyncMemo<ProcessHeaderMeta>();
  private readonly timelineSlot = new AsyncMemo<HeroTimelineData>();
  private readonly activatedPanes = new Set<MainPaneKey>();
  private lastNativeDisplayMode: TreeExplorerDisplayMode = 'flamegraph';
  private lastJavaFlamegraphMode: FlamegraphNavMode = 'flamegraph';
  private lastSmapsFilter?: string;
  private lastJavaView: JavaHeapView = {kind: 'java-flamegraph'};
  private timelineExpanded = true;

  onremove() {
    this.procsSlot.dispose();
    this.heapMetaSlot.dispose();
    this.captureSlot.dispose();
    this.headerMetaSlot.dispose();
    this.timelineSlot.dispose();
  }

  view({attrs}: m.Vnode<MemoryOverviewPageAttrs>) {
    const {trace, upid, activeView, storage} = attrs;

    const procs = this.procsSlot.use({
      key: trace.traceInfo.uuid,
      compute: () => loadProcessMemoryStats(trace.engine),
    }).data;

    if (procs === undefined) {
      return m(
        '.pf-memscope-page.pf-memrail-page',
        m(
          '.pf-memtl-page__empty',
          m(EmptyState, {icon: 'hourglass', title: 'Loading processes...'}),
        ),
      );
    }

    if (procs.length === 0) {
      return m(
        '.pf-memscope-page.pf-memrail-page',
        m(
          '.pf-memtl-page__empty',
          m(EmptyState, {
            icon: 'memory',
            title: 'No processes with memory data in this trace',
          }),
        ),
      );
    }

    const heapMeta = this.heapMetaSlot.use({
      key: trace.traceInfo.uuid,
      compute: async () => {
        const dumps = await loadDumpsList(trace.engine);
        const hasFieldValues =
          dumps.length > 0 ? await loadHasFieldValues(trace.engine) : false;
        return {dumps, hasFieldValues};
      },
    }).data;

    const validUpid =
      upid !== undefined && !Number.isNaN(upid) ? upid : undefined;
    const selectedProc =
      validUpid !== undefined
        ? procs.find((p) => p.upid === validUpid)
        : undefined;

    let capture: CaptureInfo | undefined;
    let captureError: string | undefined;
    let headerMeta: ProcessHeaderMeta | undefined;
    if (validUpid !== undefined) {
      try {
        capture = this.captureSlot.use({
          key: {traceId: trace.traceInfo.uuid, upid: validUpid},
          compute: () => loadCaptureInfo(trace, validUpid),
        }).data;
      } catch (e) {
        captureError = String(e);
      }
      headerMeta = this.headerMetaSlot.use({
        key: {traceId: trace.traceInfo.uuid, upid: validUpid},
        compute: () => loadProcessHeaderMeta(trace, validUpid),
      }).data;
    }

    const state = storage.get();
    const currentSelection =
      validUpid !== undefined
        ? getStoredSelection(state, validUpid)
        : undefined;
    const procDumps =
      validUpid !== undefined && heapMeta !== undefined
        ? heapMeta.dumps.filter((d) => d.upid === validUpid)
        : [];
    const javaSelTs = selectedJavaTs(currentSelection);
    const activeDump =
      procDumps.length > 0
        ? javaSelTs !== undefined
          ? nearestByTs(procDumps, javaSelTs)
          : procDumps[procDumps.length - 1]
        : undefined;
    const hasFieldValues = heapMeta?.hasFieldValues ?? false;

    const smapsCount =
      selectedProc?.smapsSnapshots ?? capture?.smaps.samples ?? 0;
    const javaCount = Math.max(
      selectedProc?.heapDumps ?? 0,
      procDumps.length,
      capture?.dumps ?? 0,
    );
    const nativeCount =
      selectedProc?.nativeDumps ?? capture?.native.samples ?? 0;

    const smapsAvailable = smapsCount > 0;
    const dumpsAvailable = javaCount > 0;
    const nativeAvailable = nativeCount > 0;
    const bitmapsAvailable = capture === undefined || capture.hasBitmaps;

    // First-class Single Heap Dump Mode: Java heap dump only (<= 1 dump, no
    // smaps, no native profile). Also hide timeline whenever every capture
    // track has <= 1 event (single capture moment).
    const isSingleHeapDump =
      !smapsAvailable && !nativeAvailable && dumpsAvailable && javaCount <= 1;
    const hasMultiCaptures = smapsCount > 1 || javaCount > 1 || nativeCount > 1;

    // Load timeline data in the host page when multi-capture mode is active so
    // the Domain Segmented Control, collapsed summary bar, dump switcher, and
    // Capture Rail share one cached query with zero re-query on collapse/expand.
    const timelineData =
      validUpid !== undefined && captureError === undefined && hasMultiCaptures
        ? this.timelineSlot.use({
            key: {traceId: trace.traceInfo.uuid, upid: validUpid},
            compute: () => loadHeroTimelineData(trace, validUpid),
          }).data
        : undefined;

    const traceStart = trace.traceInfo.start;
    const spanNs = Math.max(1, Number(trace.traceInfo.end - traceStart));
    const secOf = (ts: time): string =>
      `${(Number(ts - traceStart) / 1e9).toFixed(1)}s`;

    const columns: ReadonlyArray<CaptureColumn> =
      timelineData !== undefined
        ? buildCaptureColumns(
            timelineData.smaps,
            procDumps,
            timelineData.nativeSnaps,
            spanNs,
          )
        : [];

    const activePane = mainPaneForView(activeView);
    if (activeView.kind === 'java-flamegraph') {
      this.lastJavaFlamegraphMode = activeView.mode ?? 'flamegraph';
    }
    if (activePane === 'native') {
      this.lastNativeDisplayMode =
        activeView.kind === 'native-tree'
          ? 'tree'
          : activeView.kind === 'native-allocators'
            ? 'flat'
            : 'flamegraph';
    }
    if (activeView.kind === 'smaps') {
      this.lastSmapsFilter = activeView.filter;
    }
    if (isJavaHeapView(activeView)) {
      this.lastJavaView = activeView;
    } else {
      const lastTab = tabForMemoryView(this.lastJavaView);
      const openTabs = state.tabs ?? [];
      if (
        lastTab !== undefined &&
        !openTabs.some((t) => memoryTabEquals(t, lastTab))
      ) {
        this.lastJavaView = {kind: 'java-flamegraph'};
      }
    }

    const handleSelectTimeline = (next: MemSelection | undefined) => {
      if (validUpid === undefined) return;
      const nextJavaTs = selectedJavaTs(next);
      const nextDump =
        procDumps.length > 0
          ? nextJavaTs !== undefined
            ? nearestByTs(procDumps, nextJavaTs)
            : procDumps[procDumps.length - 1]
          : undefined;
      const dumpChanged = activeDump?.ts !== nextDump?.ts;
      let nextState = withStoredSelection(storage.get(), validUpid, next);
      if (dumpChanged) {
        nextState = withClearedDumpState(nextState);
      }
      storage.set(nextState);
      if (
        dumpChanged &&
        (activeView.kind === 'java-object' ||
          activeView.kind === 'java-flamegraph-objects')
      ) {
        navigateMemory(
          trace,
          validUpid,
          {kind: 'java-flamegraph'},
          {replace: true},
        );
      }
    };

    const handleSelectJavaDump = (dump: HeapDump) => {
      if (validUpid === undefined || activeDump?.ts === dump.ts) return;
      const col = columns.find((c) => c.java?.ts === dump.ts);
      const smapsList = timelineData?.smaps ?? [];
      const nativeList = timelineData?.nativeSnaps ?? [];
      const nextSel: MemSelection =
        col !== undefined
          ? {
              kind: 'single',
              sel: {
                ...(col.smaps !== undefined
                  ? {smaps: col.smaps.ts}
                  : nearestByTs(smapsList, col.ts) !== undefined
                    ? {smaps: nearestByTs(smapsList, col.ts)?.ts}
                    : {}),
                java: dump.ts,
                ...(col.native !== undefined
                  ? {native: col.native.ts}
                  : nearestByTs(nativeList, col.ts) !== undefined
                    ? {native: nearestByTs(nativeList, col.ts)?.ts}
                    : {}),
              },
            }
          : withSelectedJavaTs(
              getStoredSelection(storage.get(), validUpid),
              dump.ts,
            );
      handleSelectTimeline(nextSel);
    };

    const handleSwitchProcess = (proc: ProcMemStat) => {
      if (proc.upid === validUpid) return;
      storage.set(withClearedDumpState(storage.get()));
      let nextView: MemoryView = activeView;
      if (nextView.kind === 'smaps') {
        nextView =
          proc.smapsSnapshots > 0 ? {kind: 'smaps'} : {kind: 'overview'};
      } else if (
        nextView.kind === 'native-flamegraph' ||
        nextView.kind === 'native-tree' ||
        nextView.kind === 'native-allocators'
      ) {
        if (proc.nativeDumps === 0) {
          nextView = {kind: 'overview'};
        }
      } else if (isJavaHeapView(nextView)) {
        if (proc.heapDumps === 0) {
          nextView = {kind: 'overview'};
        } else if (
          nextView.kind === 'java-object' ||
          nextView.kind === 'java-flamegraph-objects'
        ) {
          nextView = {kind: 'java-flamegraph'};
        }
      }
      navigateMemory(trace, proc.upid, nextView);
    };

    const showTimelineBand =
      validUpid !== undefined &&
      captureError === undefined &&
      hasMultiCaptures &&
      this.timelineExpanded;

    const showJavaSubRibbon =
      validUpid !== undefined &&
      captureError === undefined &&
      !isSingleHeapDump &&
      activePane === 'java' &&
      !(heapMeta !== undefined && procDumps.length === 0);

    return m('.pf-memscope-page.pf-memrail-page', [
      // Top Workbench Chrome: Row 1 Context/Domain Bar + Row 2 Capture Rail +
      // Row 3 Contextual Ribbon (or Single-Dump Unified HDE Ribbon).
      m('header.pf-memrail-header', [
        this.renderTopBar({
          trace,
          procs,
          selectedProc,
          validUpid,
          capture,
          headerMeta,
          activeView,
          activePane,
          isSingleHeapDump,
          hasMultiCaptures,
          smapsAvailable,
          dumpsAvailable,
          nativeAvailable,
          smapsCount,
          nativeCount,
          procDumps,
          activeDump,
          selection: currentSelection,
          timelineData,
          columns,
          secOf,
          onSelectProcess: handleSwitchProcess,
          onClearSelection: () => handleSelectTimeline(undefined),
        }),

        // Single Heap Dump Mode: Unified HDE Horizontal Ribbon directly under
        // the compact Process & Heap header.
        validUpid !== undefined &&
          captureError === undefined &&
          isSingleHeapDump &&
          this.renderRibbon({
            trace,
            upid: validUpid,
            activeView,
            storage,
            hasFieldValues,
            includeOverview: true,
            procDumps,
            activeDump,
            timelineData,
            secOf,
            onSelectDump: handleSelectJavaDump,
          }),

        // Memscope Recorded Trace Mode: Row 2 Full-Width Aligned Capture Rail.
        showTimelineBand &&
          m(
            '.pf-memrail-timeline-band',
            m(MemoryTimelineHero, {
              trace,
              upid: validUpid,
              procDumps,
              activeDump,
              selection: currentSelection,
              activePane,
              data: timelineData,
              onSelect: handleSelectTimeline,
            }),
          ),

        // Memscope Recorded Trace Mode: Row 3 Contextual Java Sub-View Ribbon.
        showJavaSubRibbon &&
          this.renderRibbon({
            trace,
            upid: validUpid,
            activeView,
            storage,
            hasFieldValues,
            includeOverview: false,
            procDumps,
            activeDump,
            timelineData,
            secOf,
            onSelectDump: handleSelectJavaDump,
          }),

        captureError !== undefined && m('p.pf-error', `Error: ${captureError}`),
      ]),

      // Full-Width Main Workspace (zero secondary left sidebar)
      validUpid === undefined
        ? m(
            '.pf-memtl-page__empty',
            m(EmptyState, {
              icon: 'error_outline',
              title: 'Unable to resolve process from URL',
            }),
          )
        : captureError === undefined &&
          m(
            '.pf-memrail-workspace',
            this.renderMainContent({
              trace,
              upid: validUpid,
              activeView,
              storage,
              heapMetaLoaded: heapMeta !== undefined,
              procDumps,
              activeDump,
              hasFieldValues,
              smapsAvailable,
              dumpsAvailable,
              bitmapsAvailable,
              nativeAvailable,
              headerMeta,
              selection: currentSelection,
            }),
          ),
    ]);
  }

  private renderTopBar(opts: {
    readonly trace: Trace;
    readonly procs: ProcWithMem;
    readonly selectedProc: ProcMemStat | undefined;
    readonly validUpid: number | undefined;
    readonly capture: CaptureInfo | undefined;
    readonly headerMeta: ProcessHeaderMeta | undefined;
    readonly activeView: MemoryView;
    readonly activePane: MainPaneKey;
    readonly isSingleHeapDump: boolean;
    readonly hasMultiCaptures: boolean;
    readonly smapsAvailable: boolean;
    readonly dumpsAvailable: boolean;
    readonly nativeAvailable: boolean;
    readonly smapsCount: number;
    readonly nativeCount: number;
    readonly procDumps: ReadonlyArray<HeapDump>;
    readonly activeDump: HeapDump | undefined;
    readonly selection: MemSelection | undefined;
    readonly timelineData: HeroTimelineData | undefined;
    readonly columns: ReadonlyArray<CaptureColumn>;
    readonly secOf: (ts: time) => string;
    readonly onSelectProcess: (proc: ProcMemStat) => void;
    readonly onClearSelection: () => void;
  }): m.Children {
    const {
      trace,
      procs,
      selectedProc,
      validUpid,
      capture,
      headerMeta,
      activeView,
      activePane,
      isSingleHeapDump,
      hasMultiCaptures,
      smapsAvailable,
      dumpsAvailable,
      nativeAvailable,
      smapsCount,
      nativeCount,
      procDumps,
      activeDump,
      selection,
      timelineData,
      columns,
      secOf,
      onSelectProcess,
      onClearSelection,
    } = opts;

    const procName = selectedProc?.procName ?? capture?.processName ?? '…';
    const pid = selectedProc?.pid ?? capture?.pid;
    const oomBucket =
      headerMeta?.oomScoreAdj !== undefined
        ? oomScoreBucket(headerMeta.oomScoreAdj)
        : undefined;
    const canSwitchProc = procs.length > 1;
    const hasOome = headerMeta?.oome !== undefined;

    // Live per-domain status tags for the Domain Segmented Control.
    const isRange = selection?.kind === 'range';
    const isPinned = selection?.kind === 'single';

    const smapsSnaps = timelineData?.smaps ?? [];
    const nativeSnaps = timelineData?.nativeSnaps ?? [];

    let smapsTag: string | undefined;
    let smapsTagDelta = false;
    if (isRange && smapsCount > 1) {
      smapsTag = 'Δ';
      smapsTagDelta = true;
    } else if (isPinned && smapsSnaps.length > 1) {
      const selTs = selectedSmapsTs(selection);
      const snap =
        selTs !== undefined ? nearestByTs(smapsSnaps, selTs) : undefined;
      if (snap !== undefined) {
        smapsTag = `#${smapsSnaps.indexOf(snap) + 1}`;
      }
    } else if (smapsCount > 1) {
      smapsTag = `${smapsCount}`;
    }

    let javaTag: string | undefined;
    let javaTagDelta = false;
    if (isRange && procDumps.length > 1) {
      const b = nearestByTs(procDumps, selection.base);
      const s = nearestByTs(procDumps, selection.sel);
      if (b !== undefined && s !== undefined && b.ts !== s.ts) {
        javaTag = 'Δ';
        javaTagDelta = true;
      }
    }
    if (
      javaTag === undefined &&
      procDumps.length > 1 &&
      activeDump !== undefined
    ) {
      const idx = procDumps.indexOf(activeDump);
      if (idx >= 0) javaTag = `#${idx + 1}`;
    }

    let nativeTag: string | undefined;
    let nativeTagDelta = false;
    if (isRange && nativeCount > 1) {
      nativeTag = 'Δ';
      nativeTagDelta = true;
    } else if (isPinned && nativeSnaps.length > 1) {
      const selTs = selectedNativeTs(selection);
      const snap =
        selTs !== undefined ? nearestByTs(nativeSnaps, selTs) : undefined;
      if (snap !== undefined) {
        nativeTag = `#${nativeSnaps.indexOf(snap) + 1}`;
      }
    } else if (nativeCount > 1) {
      nativeTag = `${nativeCount}`;
    }

    // Collapsed-timeline summary delta when in range mode.
    let rangeDeltaBytes: number | undefined;
    if (isRange && timelineData !== undefined) {
      if (smapsSnaps.length > 0) {
        const bSnap = nearestByTs(smapsSnaps, selection.base);
        const sSnap = nearestByTs(smapsSnaps, selection.sel);
        if (
          bSnap !== undefined &&
          sSnap !== undefined &&
          bSnap.ts !== sSnap.ts
        ) {
          rangeDeltaBytes = sSnap.total - bSnap.total;
        }
      }
      if (rangeDeltaBytes === undefined && timelineData.rssPoints.length > 0) {
        const bRss = rssPointAtTs(timelineData.rssPoints, selection.base);
        const sRss = rssPointAtTs(timelineData.rssPoints, selection.sel);
        if (bRss !== undefined && sRss !== undefined) {
          rangeDeltaBytes = sRss.totalRssSwap - bRss.totalRssSwap;
        }
      }
    }

    // Collapsed 1-line summary for pinned/latest state.
    const activeColIdx = findActiveCaptureColumnIndex(
      columns,
      selection,
      activeDump,
    );
    const activeCol = activeColIdx >= 0 ? columns[activeColIdx] : undefined;

    const domainItem = (item: {
      readonly key: MainPaneKey;
      readonly label: string;
      readonly href: string;
      readonly active: boolean;
      readonly dotClass?: string;
      readonly icon?: string;
      readonly tag?: string;
      readonly tagDelta?: boolean;
    }): m.Children =>
      m(
        'a.pf-memrail-domains__item',
        {
          key: item.key,
          href: item.href,
          className: classNames(
            item.active && 'pf-memrail-domains__item--active',
          ),
        },
        [
          item.dotClass !== undefined
            ? m('span.pf-memscope-capture__dot', {className: item.dotClass})
            : item.icon !== undefined &&
              m(Icon, {
                icon: item.icon,
                className: 'pf-memrail-domains__icon',
              }),
          m('span.pf-memrail-domains__label', item.label),
          item.tag !== undefined &&
            m(
              'span.pf-memrail-domains__tag',
              {
                className: classNames(
                  item.tagDelta && 'pf-memrail-domains__tag--delta',
                ),
              },
              item.tag,
            ),
        ],
      );

    const showDomainControl = !isSingleHeapDump && validUpid !== undefined;

    return m(
      '.pf-memrail-topbar',
      {
        className: classNames(
          isSingleHeapDump && 'pf-memrail-topbar--single-dump',
        ),
      },
      [
        // Left: Process selector pill + PID + compact inline Uptime / OOM
        m('.pf-memrail-topbar__left', [
          canSwitchProc
            ? m(
                PopupMenu,
                {
                  position: PopupPosition.BottomStart,
                  trigger: m(
                    'button.pf-memtl-proc-btn',
                    {
                      type: 'button',
                      title: `${procName} (PID ${pid ?? '?'})`,
                    },
                    [
                      m('span.pf-memtl-proc-btn__name', procName),
                      pid !== undefined &&
                        m('span.pf-memtl-proc-btn__pid', `PID ${pid}`),
                      m(Icon, {
                        icon: 'arrow_drop_down',
                        className: 'pf-memtl-proc-btn__caret',
                      }),
                    ],
                  ),
                },
                procs.map((p) =>
                  m(MenuItem, {
                    label: renderProcMenuLabel(p),
                    active: p.upid === validUpid,
                    onclick: () => onSelectProcess(p),
                  }),
                ),
              )
            : m(
                '.pf-memtl-proc-label',
                {title: `${procName} (PID ${pid ?? '?'})`},
                [
                  m('span.pf-memtl-proc-btn__name', procName),
                  pid !== undefined &&
                    m('span.pf-memtl-proc-btn__pid', `PID ${pid}`),
                ],
              ),
          headerMeta?.uptimeNs !== undefined &&
            m(
              'span.pf-memrail-topbar__meta',
              {title: 'Process uptime at heap dump'},
              `Uptime ${formatUptimeShort(headerMeta.uptimeNs)}`,
            ),
          headerMeta?.oomScoreAdj !== undefined &&
            oomBucket !== undefined &&
            m(
              'span.pf-memrail-topbar__meta',
              {title: `OOM adjustment score: ${headerMeta.oomScoreAdj}`},
              `OOM ${headerMeta.oomScoreAdj} (${oomBucketLabel(oomBucket)})`,
            ),
          hasOome &&
            validUpid !== undefined &&
            dumpsAvailable &&
            m(Button, {
              label: 'OOME',
              icon: 'bug_report',
              compact: true,
              variant: ButtonVariant.Outlined,
              intent: Intent.Danger,
              active: activeView.kind === 'java-callstack',
              tooltip: 'OutOfMemoryError detected — jump to OOME callstack',
              onclick: () =>
                navigateMemory(trace, validUpid, {kind: 'java-callstack'}),
            }),
        ]),

        // Center: Domain Segmented Control (Memscope / multi-domain mode only)
        showDomainControl &&
          m(
            'nav.pf-memrail-domains',
            {'aria-label': 'Memory domains'},
            (() => {
              const items: m.Children[] = [
                domainItem({
                  key: 'overview',
                  label: 'Overview',
                  icon: 'donut_large',
                  href: memoryHref(validUpid, {kind: 'overview'}),
                  active: activePane === 'overview',
                }),
              ];
              if (smapsAvailable || activePane === 'smaps') {
                items.push(
                  domainItem({
                    key: 'smaps',
                    label: 'VMA (Smaps)',
                    dotClass: 'pf-memscope-capture__dot--smaps',
                    href: memoryHref(
                      validUpid,
                      this.lastSmapsFilter !== undefined
                        ? {kind: 'smaps', filter: this.lastSmapsFilter}
                        : {kind: 'smaps'},
                    ),
                    active: activePane === 'smaps',
                    tag: smapsTag,
                    tagDelta: smapsTagDelta,
                  }),
                );
              }
              if (dumpsAvailable || activePane === 'java') {
                items.push(
                  domainItem({
                    key: 'java',
                    label: 'Java Heap',
                    dotClass: 'pf-memscope-capture__dot--dump',
                    href: memoryHref(validUpid, this.lastJavaView),
                    active: activePane === 'java',
                    tag: javaTag,
                    tagDelta: javaTagDelta,
                  }),
                );
              }
              if (nativeAvailable || activePane === 'native') {
                items.push(
                  domainItem({
                    key: 'native',
                    label: 'Native Heap',
                    dotClass: 'pf-memscope-capture__dot--native',
                    href: memoryHref(
                      validUpid,
                      nativeViewForMode(this.lastNativeDisplayMode),
                    ),
                    active: activePane === 'native',
                    tag: nativeTag,
                    tagDelta: nativeTagDelta,
                  }),
                );
              }
              return items;
            })(),
          ),

        // Right: Active Δ compare pill / collapsed 1-line summary + Timeline toggle
        hasMultiCaptures &&
          m('.pf-memrail-topbar__right', [
            isRange &&
              m('.pf-memrail-range-pill', [
                m(
                  'span.pf-memrail-range-pill__label',
                  `Δ ${secOf(selection.base)} → ${secOf(selection.sel)}`,
                ),
                !this.timelineExpanded &&
                  rangeDeltaBytes !== undefined &&
                  m(
                    'span.pf-memrail-range-pill__delta',
                    {
                      className: classNames(
                        rangeDeltaBytes > 0 && 'pf-memtl__delta--pos',
                        rangeDeltaBytes < 0 && 'pf-memtl__delta--neg',
                      ),
                    },
                    formatDelta(rangeDeltaBytes),
                  ),
                m(Button, {
                  label: 'Clear Δ',
                  icon: 'close',
                  compact: true,
                  variant: ButtonVariant.Minimal,
                  onclick: onClearSelection,
                }),
              ]),
            !isRange &&
              !this.timelineExpanded &&
              m('.pf-memrail-collapsed-summary', [
                m(
                  'span.pf-memrail-collapsed-summary__text',
                  isPinned
                    ? activeCol !== undefined
                      ? `Pinned · #${activeCol.index} (${secOf(activeCol.ts)})`
                      : 'Pinned snapshot'
                    : activeCol !== undefined
                      ? `Latest · t=${secOf(activeCol.ts)}`
                      : 'Latest',
                ),
                isPinned &&
                  m(Button, {
                    icon: 'close',
                    compact: true,
                    variant: ButtonVariant.Minimal,
                    tooltip: 'Reset to latest capture',
                    onclick: onClearSelection,
                  }),
              ]),
            m(Button, {
              label: 'Timeline',
              icon: 'timeline',
              rightIcon: this.timelineExpanded ? 'expand_less' : 'expand_more',
              compact: true,
              variant: ButtonVariant.Outlined,
              active: this.timelineExpanded,
              tooltip: this.timelineExpanded
                ? 'Collapse capture timeline'
                : 'Expand capture timeline',
              onclick: () => {
                this.timelineExpanded = !this.timelineExpanded;
              },
            }),
          ]),
      ],
    );
  }

  private renderRibbon(opts: {
    readonly trace: Trace;
    readonly upid: number;
    readonly activeView: MemoryView;
    readonly storage: Storage<MemscopeState>;
    readonly hasFieldValues: boolean;
    readonly includeOverview: boolean;
    readonly procDumps: ReadonlyArray<HeapDump>;
    readonly activeDump: HeapDump | undefined;
    readonly timelineData: HeroTimelineData | undefined;
    readonly secOf: (ts: time) => string;
    readonly onSelectDump: (dump: HeapDump) => void;
  }): m.Children {
    const {
      trace,
      upid,
      activeView,
      storage,
      hasFieldValues,
      includeOverview,
      procDumps,
      activeDump,
      timelineData,
      secOf,
      onSelectDump,
    } = opts;

    const storedTabs = storage.get().tabs ?? [];
    const activeTab = tabForMemoryView(activeView);
    const displayTabs =
      activeTab !== undefined &&
      !storedTabs.some((t) => memoryTabEquals(t, activeTab))
        ? [...storedTabs, activeTab]
        : storedTabs;

    const closeTab = (tab: MemoryTab) => {
      const wasActive =
        activeTab !== undefined && memoryTabEquals(activeTab, tab);
      const nextState = withRemovedTab(storage.get(), tab);
      storage.set(nextState);
      if (wasActive) {
        const remaining = nextState.tabs ?? [];
        const fallbackTab = remaining[remaining.length - 1];
        navigateMemory(
          trace,
          upid,
          fallbackTab !== undefined
            ? viewForMemoryTab(fallbackTab)
            : {kind: 'java-flamegraph'},
        );
      }
    };

    const flamegraphView: JavaHeapView =
      this.lastJavaFlamegraphMode !== 'flamegraph'
        ? {kind: 'java-flamegraph', mode: this.lastJavaFlamegraphMode}
        : {kind: 'java-flamegraph'};

    const staticTab = (item: {
      readonly label: string;
      readonly icon: string;
      readonly href: string;
      readonly active: boolean;
    }): m.Children =>
      m(
        '.pf-memrail-ribbon__tab',
        {
          className: classNames(
            item.active && 'pf-memrail-ribbon__tab--active',
          ),
        },
        m('a.pf-memrail-ribbon__link', {href: item.href, title: item.label}, [
          m(Icon, {icon: item.icon, className: 'pf-memrail-ribbon__icon'}),
          m('span.pf-memrail-ribbon__label', item.label),
        ]),
      );

    const activeDumpIdx =
      activeDump !== undefined ? procDumps.indexOf(activeDump) : -1;
    const javaBytesMap = timelineData?.javaHeapBytesByTs;

    return m(
      'nav.pf-memrail-ribbon',
      {
        'aria-label': includeOverview ? 'Heap dump views' : 'Java heap views',
      },
      [
        m('.pf-memrail-ribbon__tabs', [
          includeOverview &&
            staticTab({
              label: 'Overview',
              icon: 'donut_large',
              href: memoryHref(upid, {kind: 'overview'}),
              active: activeView.kind === 'overview',
            }),
          JAVA_RIBBON_ITEMS.map((item) =>
            staticTab({
              label: item.label,
              icon: item.icon,
              href: memoryHref(
                upid,
                item.view.kind === 'java-flamegraph'
                  ? flamegraphView
                  : item.view,
              ),
              active: activeView.kind === item.view.kind,
            }),
          ),
          hasFieldValues &&
            staticTab({
              label: 'Duplicates',
              icon: 'content_copy',
              href: memoryHref(upid, {kind: 'java-duplicates'}),
              active: activeView.kind === 'java-duplicates',
            }),
          displayTabs.length > 0 && m('.pf-memrail-ribbon__divider'),
          displayTabs.map((tab) =>
            m(DynamicRibbonTab, {
              key: memoryTabKey(tab),
              engine: trace.engine,
              tab,
              href: memoryHref(upid, viewForMemoryTab(tab)),
              active:
                activeTab !== undefined && memoryTabEquals(activeTab, tab),
              onClose: () => closeTab(tab),
            }),
          ),
        ]),

        // Right end: Active Java dump switcher pill when multiple dumps exist
        !includeOverview &&
          procDumps.length > 1 &&
          activeDump !== undefined &&
          m(
            '.pf-memrail-ribbon__right',
            m(
              PopupMenu,
              {
                position: PopupPosition.BottomEnd,
                trigger: m(
                  'button.pf-memrail-dump-pill',
                  {
                    type: 'button',
                    title:
                      'Switch active Java heap dump (synced with timeline)',
                  },
                  [
                    m('span.pf-memrail-dump-pill__diamond'),
                    m(
                      'span.pf-memrail-dump-pill__text',
                      `Java Dump #${activeDumpIdx + 1} · t=${secOf(activeDump.ts)}`,
                    ),
                    m(Icon, {
                      icon: 'arrow_drop_down',
                      className: 'pf-memrail-dump-pill__caret',
                    }),
                  ],
                ),
              },
              procDumps.map((d, idx) => {
                const bytes = javaBytesMap?.get(d.ts);
                const label =
                  `Dump #${idx + 1} · t=${secOf(d.ts)}` +
                  (bytes !== undefined ? ` (${formatBytes(bytes)})` : '');
                return m(MenuItem, {
                  key: `dump-opt-${d.ts.toString()}`,
                  label,
                  active: d.ts === activeDump.ts,
                  onclick: () => onSelectDump(d),
                });
              }),
            ),
          ),
      ],
    );
  }

  private renderMainContent(opts: {
    readonly trace: Trace;
    readonly upid: number;
    readonly activeView: MemoryView;
    readonly storage: Storage<MemscopeState>;
    readonly heapMetaLoaded: boolean;
    readonly procDumps: ReadonlyArray<HeapDump>;
    readonly activeDump: HeapDump | undefined;
    readonly hasFieldValues: boolean;
    readonly smapsAvailable: boolean;
    readonly dumpsAvailable: boolean;
    readonly bitmapsAvailable: boolean;
    readonly nativeAvailable: boolean;
    readonly headerMeta?: ProcessHeaderMeta;
    readonly selection?: MemSelection;
  }): m.Children {
    const {
      trace,
      upid,
      activeView,
      storage,
      heapMetaLoaded,
      procDumps,
      activeDump,
      hasFieldValues,
      smapsAvailable,
      dumpsAvailable,
      bitmapsAvailable,
      nativeAvailable,
      headerMeta,
      selection,
    } = opts;

    const activePane = mainPaneForView(activeView);
    this.activatedPanes.add(activePane);

    const selectDumpTs = (ts: time) => {
      if (activeDump?.ts === ts) return;
      const target = nearestByTs(procDumps, ts);
      if (target === undefined || target.ts === activeDump?.ts) return;
      const curState = storage.get();
      const nextSel = withSelectedJavaTs(
        getStoredSelection(curState, upid),
        target.ts,
      );
      const next = withClearedDumpState(
        withStoredSelection(curState, upid, nextSel),
      );
      storage.set(next);
    };

    const openJavaHeap = dumpsAvailable
      ? (ts: time, view: JavaHeapView) => {
          selectDumpTs(ts);
          navigateMemory(trace, upid, view);
        }
      : undefined;
    const selectDump = dumpsAvailable ? selectDumpTs : undefined;

    // Each top-level pane is lazily mounted on first visit and kept alive in
    // the DOM behind a Gate so switching between Overview, Smaps, Java, and
    // Native preserves loaded AsyncMemo data, component state, and scroll
    // positions instead of re-querying on every switch.
    return [
      m(
        Gate,
        {key: 'overview', open: activePane === 'overview'},
        this.activatedPanes.has('overview')
          ? m(
              'main.pf-memrail-main.pf-memrail-main--scroll',
              m(
                '.pf-memrail-stack',
                this.renderOverviewSections({
                  trace,
                  upid,
                  smapsAvailable,
                  dumpsAvailable,
                  bitmapsAvailable,
                  nativeAvailable,
                  headerMeta,
                  selection,
                  selectDump,
                  openJavaHeap,
                }),
              ),
            )
          : undefined,
      ),

      m(
        Gate,
        {key: 'smaps', open: activePane === 'smaps'},
        this.activatedPanes.has('smaps')
          ? m(
              'main.pf-memrail-main.pf-memrail-main--scroll',
              m(
                '.pf-memrail-stack',
                m(SmapsDetail, {
                  trace,
                  upid,
                  selTs: selectedSmapsTs(selection),
                  baseTs: selectedBaseTs(selection),
                  urlFilter:
                    activeView.kind === 'smaps'
                      ? activeView.filter
                      : this.lastSmapsFilter,
                  onUrlFilterChange: (filter) =>
                    navigateMemory(
                      trace,
                      upid,
                      filter !== undefined
                        ? {kind: 'smaps', filter}
                        : {kind: 'smaps'},
                      {replace: true},
                    ),
                }),
              ),
            )
          : undefined,
      ),

      m(
        Gate,
        {key: 'java', open: activePane === 'java'},
        this.activatedPanes.has('java')
          ? heapMetaLoaded && procDumps.length === 0
            ? m(
                'main.pf-memrail-main.pf-memrail-main--scroll',
                m(
                  '.pf-memrail-empty',
                  m(
                    EmptyState,
                    {
                      icon: 'account_tree',
                      title: 'No Java heap dumps for this process',
                    },
                    'Capture a java_hprof dump to inspect Java flamegraphs, classes, ' +
                      'objects, dominators, bitmaps, and strings.',
                  ),
                ),
              )
            : m(
                'main.pf-memrail-main.pf-memrail-main--fill',
                m(HeapDumpContentView, {
                  trace,
                  storage,
                  upid,
                  activeDump,
                  hasFieldValues,
                  view: isJavaHeapView(activeView)
                    ? activeView
                    : this.lastJavaView,
                }),
              )
          : undefined,
      ),

      m(
        Gate,
        {key: 'native', open: activePane === 'native'},
        this.activatedPanes.has('native')
          ? m(
              'main.pf-memrail-main.pf-memrail-main--fill',
              m(NativeFlamegraphView, {
                trace,
                upid,
                selTs: selectedNativeTs(selection),
                baseTs: selectedBaseTs(selection),
                displayMode: this.lastNativeDisplayMode,
                onDisplayModeChange: (mode) => {
                  this.lastNativeDisplayMode = mode;
                  navigateMemory(trace, upid, nativeViewForMode(mode), {
                    replace: true,
                  });
                },
              }),
            )
          : undefined,
      ),
    ];
  }

  private renderOverviewSections(opts: {
    readonly trace: Trace;
    readonly upid: number;
    readonly smapsAvailable: boolean;
    readonly dumpsAvailable: boolean;
    readonly bitmapsAvailable: boolean;
    readonly nativeAvailable: boolean;
    readonly headerMeta?: ProcessHeaderMeta;
    readonly selection?: MemSelection;
    readonly selectDump?: (ts: time) => void;
    readonly openJavaHeap?: (ts: time, view: JavaHeapView) => void;
  }): m.Child[] {
    const {
      trace,
      upid,
      smapsAvailable,
      dumpsAvailable,
      bitmapsAvailable,
      nativeAvailable,
      headerMeta,
      selection,
      selectDump,
      openJavaHeap,
    } = opts;

    const children: m.Child[] = [];
    if (headerMeta?.oome !== undefined) {
      const oomeBanner = this.renderOomeBanner(
        headerMeta.oome,
        headerMeta.oomeDumpTs,
        openJavaHeap,
      );
      if (oomeBanner !== undefined) {
        children.push(oomeBanner);
      }
    }
    const baseTs = selectedBaseTs(selection);
    children.push(
      m(TraceOverview, {
        key: 'trace-overview',
        trace,
        upid,
        selTs: selectedSmapsTs(selection),
        baseTs,
        smapsAvailable,
      }),
    );

    const sections: Array<{
      readonly hasData: boolean;
      readonly content: m.Child;
    }> = [];
    if (smapsAvailable) {
      sections.push({
        hasData: true,
        content: m(MemoryMap, {
          key: 'memory-map',
          trace,
          upid,
          selTs: selectedSmapsTs(selection),
          baseTs,
          onNavigate: (view) => navigateMemory(trace, upid, view),
          onOpenJavaHeap: openJavaHeap,
        }),
      });
    }
    if (dumpsAvailable) {
      sections.push(
        {
          hasData: true,
          content: m(JavaSection, {
            key: 'java',
            trace,
            upid,
            selTs: selectedJavaTs(selection),
            baseTs,
            onSelectDump: selectDump,
            onOpenJavaHeap: openJavaHeap,
          }),
        },
        {
          hasData: bitmapsAvailable,
          content: m(BitmapsSection, {
            key: 'bitmaps',
            trace,
            upid,
            selTs: selectedJavaTs(selection),
            baseTs,
            onSelectDump: selectDump,
            onOpenBitmapsGallery:
              openJavaHeap !== undefined
                ? (ts, filter) =>
                    openJavaHeap(ts, {
                      kind: 'java-bitmaps',
                      ...(filter?.filterKey !== undefined
                        ? {filterKey: filter.filterKey}
                        : {}),
                      ...(filter?.dimensions !== undefined
                        ? {dimensions: filter.dimensions}
                        : {}),
                    })
                : undefined,
          }),
        },
      );
    }
    if (nativeAvailable) {
      sections.push({
        hasData: true,
        content: m(NativeSection, {
          key: 'native',
          trace,
          upid,
          selTs: selectedNativeTs(selection),
          baseTs,
          onOpenFlamegraph: () =>
            navigateMemory(trace, upid, {kind: 'native-flamegraph'}),
        }),
      });
    }

    sections.sort((a, b) => Number(b.hasData) - Number(a.hasData));
    for (const section of sections) {
      children.push(section.content);
    }
    return children;
  }

  private renderOomeBanner(
    oome: OomeDetails,
    dumpTs: time | undefined,
    onOpenJavaHeap: ((ts: time, view: JavaHeapView) => void) | undefined,
  ): m.Child {
    const grid = renderOomeDetailsGrid(oome);
    if (grid === undefined) return undefined;
    return m(
      Panel,
      {key: 'oome', className: 'pf-memtl-oome-panel'},
      m(Panel.Header, {
        title: OOME_DETAILS_TITLE,
        subtitle: 'Heap dump triggered by an OutOfMemoryError',
        help:
          'OutOfMemoryError metadata and allocation failure details recorded ' +
          'when ART triggered this heap dump (android_heap_graph_stats).',
        controls:
          dumpTs !== undefined &&
          onOpenJavaHeap !== undefined &&
          m(Button, {
            label: 'Inspect OOME Callstack',
            icon: 'bug_report',
            variant: ButtonVariant.Outlined,
            intent: Intent.Danger,
            onclick: () => onOpenJavaHeap(dumpTs, {kind: 'java-callstack'}),
          }),
      }),
      m(Panel.Body, grid),
    );
  }
}

function renderProcMenuLabel(p: ProcMemStat): m.Children {
  const tags: m.Children[] = [];
  if (p.smapsSnapshots > 0) {
    tags.push(
      m('span.pf-memtl-proc-opt__tag', [
        m('span.pf-memscope-capture__dot.pf-memscope-capture__dot--smaps'),
        `${p.smapsSnapshots} smaps`,
      ]),
    );
  }
  if (p.heapDumps > 0) {
    tags.push(
      m('span.pf-memtl-proc-opt__tag', [
        m('span.pf-memscope-capture__dot.pf-memscope-capture__dot--dump'),
        `${p.heapDumps} java`,
      ]),
    );
  }
  if (p.nativeDumps > 0) {
    tags.push(
      m('span.pf-memtl-proc-opt__tag', [
        m('span.pf-memscope-capture__dot.pf-memscope-capture__dot--native'),
        `${p.nativeDumps} native`,
      ]),
    );
  }
  return m('.pf-memtl-proc-opt', [
    m('.pf-memtl-proc-opt__main', [
      m('span.pf-memtl-proc-opt__name', p.procName),
      m('span.pf-memtl-proc-opt__pid', `PID ${p.pid}`),
    ]),
    tags.length > 0 && m('.pf-memtl-proc-opt__tags', tags),
  ]);
}
