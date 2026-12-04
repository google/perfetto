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
import {Tooltip} from '../../../../widgets/tooltip';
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
import {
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
  type AlignedSnapshot,
  clusterSnapshots,
  findMatchingSnapshot,
  formatCompactBytes,
  type HeroTimelineData,
  loadHeroTimelineData,
  MemoryTimelineHero,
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

interface StaticJavaNavItem {
  readonly key: string;
  readonly view: JavaHeapView;
  readonly label: string;
  readonly icon: string;
}

const JAVA_NAV_ITEMS: ReadonlyArray<StaticJavaNavItem> = [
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

function nativeViewForDisplayMode(mode: TreeExplorerDisplayMode): MemoryView {
  switch (mode) {
    case 'flamegraph':
      return {kind: 'native-flamegraph'};
    case 'tree':
      return {kind: 'native-tree'};
    case 'flat':
      return {kind: 'native-allocators'};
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

const TAB_LABEL_MAX = 28;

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

interface DynamicTabChipAttrs {
  readonly engine: Engine;
  readonly tab: MemoryTab;
  readonly href: string;
  readonly active: boolean;
  readonly onClose: () => void;
}

class DynamicTabChip implements m.ClassComponent<DynamicTabChipAttrs> {
  private readonly labelMemo = new AsyncMemo<string>();

  onremove() {
    this.labelMemo.dispose();
  }

  view({attrs}: m.Vnode<DynamicTabChipAttrs>) {
    const {engine, tab, href, active, onClose} = attrs;
    const label =
      this.labelMemo.use({
        key: memoryTabKey(tab),
        compute: () => loadMemoryTabLabel(engine, tab),
      }).data ?? defaultMemoryTabLabel(tab);
    const icon = tab.kind === 'flamegraph' ? 'filter_list' : 'data_object';

    return m(
      '.pf-memnav-chip',
      {className: classNames(active && 'pf-memnav-chip--active')},
      [
        m('a.pf-memnav-chip__link', {href, title: label}, [
          m(Icon, {icon, className: 'pf-memnav-chip__icon'}),
          m('span.pf-memnav-chip__label', label),
        ]),
        m(
          'button.pf-memnav-chip__close',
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
  private lastSmapsFilter?: string;
  private lastJavaView: JavaHeapView = {kind: 'java-flamegraph'};
  private railCollapsed = false;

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
        '.pf-memscope-page.pf-memtree-page',
        m(
          '.pf-memtl-page__empty',
          m(EmptyState, {icon: 'hourglass', title: 'Loading processes...'}),
        ),
      );
    }

    if (procs.length === 0) {
      return m(
        '.pf-memscope-page.pf-memtree-page',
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
      capture !== undefined
        ? capture.smaps.samples
        : (selectedProc?.smapsSnapshots ?? 0);
    const javaCount = Math.max(
      selectedProc?.heapDumps ?? 0,
      procDumps.length,
      capture?.dumps ?? 0,
    );
    const nativeCount =
      capture !== undefined
        ? capture.native.samples
        : (selectedProc?.nativeDumps ?? 0);
    const countsKnown = selectedProc !== undefined || capture !== undefined;

    const smapsAvailable = !countsKnown || smapsCount > 0;
    const dumpsAvailable = !countsKnown || javaCount > 0;
    const bitmapsAvailable = capture === undefined || capture.hasBitmaps;
    const nativeAvailable = !countsKnown || nativeCount > 0;

    const totalDumps = smapsCount + javaCount + nativeCount;
    const isSingleHeapDumpMode =
      countsKnown &&
      !smapsAvailable &&
      !nativeAvailable &&
      dumpsAvailable &&
      javaCount <= 1;

    // Load timeline data once at the page level in Memscope multi-capture mode
    // so both the Top Stage Filmstrip and the Overview / Java alignment chips
    // share the exact same clustered snapshots without duplicate SQL queries.
    let timelineData: HeroTimelineData | undefined;
    if (
      validUpid !== undefined &&
      captureError === undefined &&
      !isSingleHeapDumpMode &&
      totalDumps > 0
    ) {
      timelineData = this.timelineSlot.use({
        key: {traceId: trace.traceInfo.uuid, upid: validUpid},
        compute: () => loadHeroTimelineData(trace, validUpid),
      }).data;
    }

    const snapshots: ReadonlyArray<AlignedSnapshot> | undefined =
      timelineData !== undefined
        ? clusterSnapshots(
            timelineData,
            procDumps,
            trace.traceInfo.start,
            trace.traceInfo.end,
          )
        : undefined;

    // Hide the filmstrip/timeline whenever there is <= 1 distinct capture
    // moment (including Single Heap Dump Mode or a single aligned burst).
    const showFilmstrip =
      validUpid !== undefined &&
      captureError === undefined &&
      !isSingleHeapDumpMode &&
      totalDumps > 1 &&
      (snapshots === undefined || snapshots.length > 1);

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

    const selectDumpTs = (ts: time) => {
      if (validUpid === undefined) return;
      if (activeDump?.ts === ts) return;
      const target = nearestByTs(procDumps, ts);
      if (target === undefined || target.ts === activeDump?.ts) return;
      const curState = storage.get();
      const nextSel = withSelectedJavaTs(
        getStoredSelection(curState, validUpid),
        target.ts,
      );
      const next = withClearedDumpState(
        withStoredSelection(curState, validUpid, nextSel),
      );
      storage.set(next);
      if (
        activeView.kind === 'java-object' ||
        activeView.kind === 'java-flamegraph-objects'
      ) {
        navigateMemory(
          trace,
          validUpid,
          {kind: 'java-flamegraph'},
          {replace: true},
        );
      }
    };

    const openJavaHeap =
      validUpid !== undefined && dumpsAvailable
        ? (ts: time, view: JavaHeapView) => {
            selectDumpTs(ts);
            navigateMemory(trace, validUpid, view);
          }
        : undefined;

    const tabs = state.tabs ?? [];
    const activeTab = tabForMemoryView(activeView);
    const closeTab = (tab: MemoryTab) => {
      if (validUpid === undefined) return;
      const wasActive =
        activeTab !== undefined && memoryTabEquals(activeTab, tab);
      storage.set(withRemovedTab(storage.get(), tab));
      if (wasActive) {
        navigateMemory(trace, validUpid, {kind: 'java-flamegraph'});
      }
    };
    const closeAllTabs = () => {
      if (validUpid === undefined) return;
      let nextState = storage.get();
      for (const tab of tabs) {
        nextState = withRemovedTab(nextState, tab);
      }
      storage.set(nextState);
      if (activeTab !== undefined) {
        navigateMemory(trace, validUpid, {kind: 'java-flamegraph'});
      }
    };

    const processIdentity = this.renderProcessIdentity({
      procs,
      selectedProc,
      validUpid,
      capture,
      headerMeta,
      onSelectProcess: handleSwitchProcess,
      openJavaHeap,
    });

    return m(
      '.pf-memscope-page.pf-memtree-page',
      {
        className: classNames(
          isSingleHeapDumpMode && 'pf-memscope-page--single-dump',
        ),
      },
      [
        // Top Chrome:
        // 1) Single Heap Dump Mode -> Focused Header + Inline Pill Nav Bar
        //    (+ inline dynamic inspection bar when dynamic tabs are open)
        // 2) Memscope Mode with >1 capture moment -> Two-Tier Snapshot Filmstrip
        // 3) Single capture moment with Memscope domains -> Compact Top Bar
        m('.pf-memtree-header', [
          isSingleHeapDumpMode && validUpid !== undefined
            ? this.renderSingleDumpHeader({
                trace,
                upid: validUpid,
                activeView,
                hasFieldValues,
                tabs,
                activeTab,
                processIdentity,
                onCloseTab: closeTab,
                onCloseAllTabs: closeAllTabs,
              })
            : showFilmstrip
              ? m(MemoryTimelineHero, {
                  trace,
                  upid: validUpid,
                  procDumps,
                  activeDump,
                  selection: currentSelection,
                  data: timelineData,
                  snapshots,
                  headerLeft: processIdentity,
                  onSelect: handleSelectTimeline,
                })
              : this.renderCompactHeader(
                  trace,
                  processIdentity,
                  snapshots,
                  timelineData,
                  procDumps,
                ),
          captureError !== undefined &&
            m('p.pf-error', `Error: ${captureError}`),
        ]),

        // Main Workspace Body
        validUpid === undefined
          ? m(
              '.pf-memtl-page__empty',
              m(EmptyState, {
                icon: 'error_outline',
                title: 'Unable to resolve process from URL',
              }),
            )
          : captureError === undefined &&
            m('.pf-memtree-workspace', [
              !isSingleHeapDumpMode &&
                this.renderDomainRail({
                  upid: validUpid,
                  activeView,
                  smapsAvailable,
                  dumpsAvailable,
                  nativeAvailable,
                  dynamicTabCount: tabs.length,
                }),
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
                isSingleHeapDumpMode,
                headerMeta,
                selection: currentSelection,
                timelineData,
                snapshots,
                tabs,
                activeTab,
                selectDump: dumpsAvailable ? selectDumpTs : undefined,
                openJavaHeap,
                onSelectTimeline: handleSelectTimeline,
                onCloseTab: closeTab,
                onCloseAllTabs: closeAllTabs,
              }),
            ]),
      ],
    );
  }

  private renderProcessIdentity(opts: {
    readonly procs: ProcWithMem;
    readonly selectedProc: ProcMemStat | undefined;
    readonly validUpid: number | undefined;
    readonly capture: CaptureInfo | undefined;
    readonly headerMeta: ProcessHeaderMeta | undefined;
    readonly onSelectProcess: (proc: ProcMemStat) => void;
    readonly openJavaHeap?: (ts: time, view: JavaHeapView) => void;
  }): m.Children {
    const {
      procs,
      selectedProc,
      validUpid,
      capture,
      headerMeta,
      onSelectProcess,
      openJavaHeap,
    } = opts;
    const procName = selectedProc?.procName ?? capture?.processName ?? '…';
    const pid = selectedProc?.pid ?? capture?.pid;
    const oomBucket =
      headerMeta?.oomScoreAdj !== undefined
        ? oomScoreBucket(headerMeta.oomScoreAdj)
        : undefined;
    const canSwitchProc = procs.length > 1;
    const oomeDumpTs = headerMeta?.oomeDumpTs;

    return m('.pf-memtl-identity-cluster', [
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
          'span.pf-memtl-topbar__meta',
          {title: 'Process uptime at heap dump'},
          `Uptime ${formatUptimeShort(headerMeta.uptimeNs)}`,
        ),

      headerMeta?.oomScoreAdj !== undefined &&
        oomBucket !== undefined &&
        m(
          'span.pf-memtl-topbar__meta.pf-memtl-topbar__oom',
          {title: `OOM adjustment score: ${headerMeta.oomScoreAdj}`},
          `OOM ${headerMeta.oomScoreAdj} (${oomBucketLabel(oomBucket)})`,
        ),

      headerMeta?.oome !== undefined &&
        m(
          Tooltip,
          {
            position: PopupPosition.Bottom,
            trigger: m(
              'button.pf-memtl-oome-pill',
              {
                type: 'button',
                onclick: () => {
                  if (oomeDumpTs !== undefined && openJavaHeap !== undefined) {
                    openJavaHeap(oomeDumpTs, {kind: 'java-callstack'});
                  }
                },
              },
              [m(Icon, {icon: 'error'}), m('span', 'OOME')],
            ),
          },
          'Heap dump triggered by OutOfMemoryError — click to inspect callstack',
        ),
    ]);
  }

  private renderSingleDumpHeader(opts: {
    readonly trace: Trace;
    readonly upid: number;
    readonly activeView: MemoryView;
    readonly hasFieldValues: boolean;
    readonly tabs: ReadonlyArray<MemoryTab>;
    readonly activeTab: MemoryTab | undefined;
    readonly processIdentity: m.Children;
    readonly onCloseTab: (tab: MemoryTab) => void;
    readonly onCloseAllTabs: () => void;
  }): m.Children {
    const {
      trace,
      upid,
      activeView,
      hasFieldValues,
      tabs,
      activeTab,
      processIdentity,
      onCloseTab,
      onCloseAllTabs,
    } = opts;

    return m('.pf-hde-focus-chrome', [
      m('header.pf-hde-focus-header', [
        m('.pf-hde-focus-header__left', processIdentity),
        m('nav.pf-memnav-pills', {'aria-label': 'Heap dump views'}, [
          m(
            'a.pf-memnav-pill',
            {
              href: memoryHref(upid, {kind: 'overview'}),
              className: classNames(
                activeView.kind === 'overview' && 'pf-memnav-pill--active',
              ),
            },
            [
              m(Icon, {
                icon: 'donut_large',
                className: 'pf-memnav-pill__icon',
              }),
              m('span', 'Overview'),
            ],
          ),
          JAVA_NAV_ITEMS.map((item) => {
            const isActive = activeView.kind === item.view.kind;
            return m(
              'a.pf-memnav-pill',
              {
                href: memoryHref(upid, item.view),
                className: classNames(isActive && 'pf-memnav-pill--active'),
              },
              [
                m(Icon, {
                  icon: item.icon,
                  className: 'pf-memnav-pill__icon',
                }),
                m('span', item.label),
              ],
            );
          }),
          hasFieldValues &&
            m(
              'a.pf-memnav-pill',
              {
                href: memoryHref(upid, {kind: 'java-duplicates'}),
                className: classNames(
                  activeView.kind === 'java-duplicates' &&
                    'pf-memnav-pill--active',
                ),
              },
              [
                m(Icon, {
                  icon: 'content_copy',
                  className: 'pf-memnav-pill__icon',
                }),
                m('span', 'Duplicates'),
              ],
            ),
        ]),
      ]),
      tabs.length > 0 &&
        m('.pf-memnav-dynamic-bar', [
          m('span.pf-memnav-dynamic-bar__label', [
            m(Icon, {icon: 'manage_search'}),
            'Inspecting:',
          ]),
          m(
            '.pf-memnav-dynamic-bar__chips',
            tabs.map((tab) =>
              m(DynamicTabChip, {
                key: memoryTabKey(tab),
                engine: trace.engine,
                tab,
                href: memoryHref(upid, viewForMemoryTab(tab)),
                active:
                  activeTab !== undefined && memoryTabEquals(activeTab, tab),
                onClose: () => onCloseTab(tab),
              }),
            ),
          ),
          tabs.length > 2 &&
            m(Button, {
              label: 'Close all',
              compact: true,
              variant: ButtonVariant.Minimal,
              onclick: onCloseAllTabs,
            }),
        ]),
    ]);
  }

  private renderCompactHeader(
    trace: Trace,
    processIdentity: m.Children,
    snapshots: ReadonlyArray<AlignedSnapshot> | undefined,
    timelineData: HeroTimelineData | undefined,
    procDumps: ReadonlyArray<HeapDump>,
  ): m.Children {
    const singleSnap =
      snapshots !== undefined && snapshots.length === 1
        ? snapshots[0]
        : undefined;
    const secOf = (ts: time) =>
      `${(Number(ts - trace.traceInfo.start) / 1e9).toFixed(1)}s`;
    const hasSmaps =
      singleSnap?.smaps !== undefined || (timelineData?.smaps.length ?? 0) > 0;
    const hasJava = singleSnap?.java !== undefined || procDumps.length > 0;
    const hasNative =
      singleSnap?.native !== undefined ||
      (timelineData?.nativeSnaps.length ?? 0) > 0;

    return m('header.pf-memtl-topbar.pf-memtl-topbar--compact', [
      m('.pf-memtl-topbar__left', processIdentity),
      singleSnap !== undefined &&
        m('.pf-memtl-topbar__single-snap', [
          m('span.pf-memtl-topbar__snap-ts', `t=${secOf(singleSnap.ts)}`),
          hasSmaps && m('span.pf-snap-pill.pf-snap-pill--smaps', '● Smaps'),
          hasJava &&
            m(
              'span.pf-snap-pill.pf-snap-pill--java',
              singleSnap.javaBytes !== undefined
                ? `◆ Java ${formatCompactBytes(singleSnap.javaBytes)}`
                : '◆ Java',
            ),
          hasNative && m('span.pf-snap-pill.pf-snap-pill--native', '▮ Native'),
        ]),
    ]);
  }

  private renderDomainRail(opts: {
    readonly upid: number;
    readonly activeView: MemoryView;
    readonly smapsAvailable: boolean;
    readonly dumpsAvailable: boolean;
    readonly nativeAvailable: boolean;
    readonly dynamicTabCount: number;
  }): m.Children {
    const {
      upid,
      activeView,
      smapsAvailable,
      dumpsAvailable,
      nativeAvailable,
      dynamicTabCount,
    } = opts;
    const activePane = mainPaneForView(activeView);
    const collapsed = this.railCollapsed;

    interface RailDomain {
      readonly key: MainPaneKey;
      readonly label: string;
      readonly icon: string;
      readonly href: string;
      readonly accent?: 'smaps' | 'java' | 'native';
      readonly badge?: number;
    }

    const domains: RailDomain[] = [
      {
        key: 'overview',
        label: 'Overview',
        icon: 'donut_large',
        href: memoryHref(upid, {kind: 'overview'}),
      },
    ];
    if (smapsAvailable) {
      domains.push({
        key: 'smaps',
        label: 'VMA (Smaps)',
        icon: 'table_rows',
        href: memoryHref(
          upid,
          this.lastSmapsFilter !== undefined
            ? {kind: 'smaps', filter: this.lastSmapsFilter}
            : {kind: 'smaps'},
        ),
        accent: 'smaps',
      });
    }
    if (dumpsAvailable) {
      domains.push({
        key: 'java',
        label: 'Java Heap',
        icon: 'coffee',
        href: memoryHref(upid, this.lastJavaView),
        accent: 'java',
        badge: dynamicTabCount > 0 ? dynamicTabCount : undefined,
      });
    }
    if (nativeAvailable) {
      domains.push({
        key: 'native',
        label: 'Native Heap',
        icon: 'memory_alt',
        href: memoryHref(
          upid,
          nativeViewForDisplayMode(this.lastNativeDisplayMode),
        ),
        accent: 'native',
      });
    }

    return m(
      'aside.pf-memrail',
      {
        'aria-label': 'Memory domains',
        'className': classNames(collapsed && 'pf-memrail--collapsed'),
      },
      [
        m(
          'nav.pf-memrail__nav',
          domains.map((domain) => {
            const isActive = activePane === domain.key;
            const link = m(
              'a.pf-memrail__item',
              {
                ...(collapsed ? {} : {key: domain.key}),
                href: domain.href,
                className: classNames(
                  isActive && 'pf-memrail__item--active',
                  domain.accent !== undefined &&
                    `pf-memrail__item--${domain.accent}`,
                ),
              },
              [
                m(Icon, {icon: domain.icon, className: 'pf-memrail__icon'}),
                !collapsed && m('span.pf-memrail__label', domain.label),
                domain.badge !== undefined &&
                  m(
                    'span.pf-memrail__badge',
                    {
                      title: `${domain.badge} open inspection tab${domain.badge === 1 ? '' : 's'}`,
                    },
                    `${domain.badge}`,
                  ),
              ],
            );

            if (collapsed) {
              return m(
                Tooltip,
                {
                  key: domain.key,
                  position: PopupPosition.Right,
                  trigger: link,
                },
                domain.badge !== undefined
                  ? `${domain.label} (${domain.badge} open)`
                  : domain.label,
              );
            }
            return link;
          }),
        ),
        m(
          '.pf-memrail__footer',
          m(Button, {
            icon: collapsed ? 'chevron_right' : 'chevron_left',
            ...(collapsed ? {} : {label: 'Collapse'}),
            compact: true,
            variant: ButtonVariant.Minimal,
            className: 'pf-memrail__toggle',
            tooltip: collapsed ? 'Expand domain rail' : 'Collapse domain rail',
            onclick: () => {
              this.railCollapsed = !this.railCollapsed;
            },
          }),
        ),
      ],
    );
  }

  private renderJavaSubNav(opts: {
    readonly trace: Trace;
    readonly upid: number;
    readonly activeView: MemoryView;
    readonly hasFieldValues: boolean;
    readonly tabs: ReadonlyArray<MemoryTab>;
    readonly activeTab: MemoryTab | undefined;
    readonly procDumps: ReadonlyArray<HeapDump>;
    readonly activeDump: HeapDump | undefined;
    readonly timelineData: HeroTimelineData | undefined;
    readonly snapshots: ReadonlyArray<AlignedSnapshot> | undefined;
    readonly onSelectDump?: (ts: time) => void;
    readonly onCloseTab: (tab: MemoryTab) => void;
    readonly onCloseAllTabs: () => void;
  }): m.Children {
    const {
      trace,
      upid,
      activeView,
      hasFieldValues,
      tabs,
      activeTab,
      procDumps,
      activeDump,
      timelineData,
      snapshots,
      onSelectDump,
      onCloseTab,
      onCloseAllTabs,
    } = opts;

    const secOf = (ts: time) =>
      `${(Number(ts - trace.traceInfo.start) / 1e9).toFixed(1)}s`;

    const dumpIdx =
      activeDump !== undefined
        ? procDumps.findIndex((d) => d.ts === activeDump.ts) + 1
        : 0;
    const alignedSnap =
      activeDump !== undefined && snapshots !== undefined
        ? snapshots.find((s) => s.java?.ts === activeDump.ts)
        : undefined;
    const smaps = timelineData?.smaps ?? [];
    let alignmentHint: string | undefined;
    let alignmentSynced = false;
    let alignmentTooltip: string | undefined;

    if (activeDump !== undefined && alignedSnap !== undefined) {
      if (alignedSnap.smaps !== undefined) {
        alignmentHint = `Synced with Snap #${alignedSnap.index}`;
        alignmentSynced = true;
        alignmentTooltip =
          `Java Dump #${dumpIdx} (t=${secOf(activeDump.ts)}) is aligned with ` +
          `Smaps #${alignedSnap.smapsIndex} (t=${secOf(alignedSnap.smaps.ts)}) in Snap #${alignedSnap.index}`;
      } else if (smaps.length > 0) {
        const nearestSmaps = nearestByTs(smaps, activeDump.ts);
        if (nearestSmaps !== undefined) {
          const offsetS = Number(activeDump.ts - nearestSmaps.ts) / 1e9;
          const absS = Math.abs(offsetS).toFixed(1);
          alignmentHint =
            Math.abs(offsetS) < 0.1
              ? `Synced with Snap #${alignedSnap.index}`
              : `Snap #${alignedSnap.index} · Smaps ${offsetS >= 0 ? '-' : '+'}${absS}s`;
          alignmentSynced = Math.abs(offsetS) < 0.1;
          alignmentTooltip =
            `Java Dump #${dumpIdx} at t=${secOf(activeDump.ts)}; ` +
            `nearest Smaps at t=${secOf(nearestSmaps.ts)}`;
        }
      } else {
        alignmentHint = `Snap #${alignedSnap.index}`;
      }
    }

    const dumpBadgeContent = activeDump !== undefined && [
      m('span.pf-memjava-align__dot'),
      m(
        'span.pf-memjava-align__primary',
        `Java Dump #${dumpIdx > 0 ? dumpIdx : 1} · t=${secOf(activeDump.ts)}`,
      ),
      alignmentHint !== undefined &&
        m(
          'span.pf-memjava-align__sync',
          {
            className: classNames(
              alignmentSynced && 'pf-memjava-align__sync--ok',
            ),
          },
          alignmentHint,
        ),
    ];

    return m('.pf-memjava-subnav', [
      m('.pf-memjava-subnav__bar', [
        m('nav.pf-memjava-subnav__pills', {'aria-label': 'Java heap views'}, [
          JAVA_NAV_ITEMS.map((item) => {
            const isActive = activeView.kind === item.view.kind;
            return m(
              'a.pf-memnav-pill.pf-memnav-pill--sub',
              {
                href: memoryHref(upid, item.view),
                className: classNames(isActive && 'pf-memnav-pill--active'),
              },
              [
                m(Icon, {
                  icon: item.icon,
                  className: 'pf-memnav-pill__icon',
                }),
                m('span', item.label),
              ],
            );
          }),
          hasFieldValues &&
            m(
              'a.pf-memnav-pill.pf-memnav-pill--sub',
              {
                href: memoryHref(upid, {kind: 'java-duplicates'}),
                className: classNames(
                  activeView.kind === 'java-duplicates' &&
                    'pf-memnav-pill--active',
                ),
              },
              [
                m(Icon, {
                  icon: 'content_copy',
                  className: 'pf-memnav-pill__icon',
                }),
                m('span', 'Duplicates'),
              ],
            ),
          tabs.length > 0 && [
            m('span.pf-memjava-subnav__divider'),
            tabs.map((tab) =>
              m(DynamicTabChip, {
                key: memoryTabKey(tab),
                engine: trace.engine,
                tab,
                href: memoryHref(upid, viewForMemoryTab(tab)),
                active:
                  activeTab !== undefined && memoryTabEquals(activeTab, tab),
                onClose: () => onCloseTab(tab),
              }),
            ),
            tabs.length > 2 &&
              m(Button, {
                icon: 'close',
                compact: true,
                variant: ButtonVariant.Minimal,
                tooltip: 'Close all dynamic inspection tabs',
                onclick: onCloseAllTabs,
              }),
          ],
        ]),

        activeDump !== undefined &&
          m(
            '.pf-memjava-subnav__align',
            procDumps.length > 1 && onSelectDump !== undefined
              ? m(
                  PopupMenu,
                  {
                    position: PopupPosition.BottomEnd,
                    trigger: m(
                      'button.pf-memjava-align.pf-memjava-align--interactive',
                      {
                        type: 'button',
                        title:
                          alignmentTooltip ?? 'Click to switch Java heap dump',
                      },
                      [
                        dumpBadgeContent,
                        m(Icon, {
                          icon: 'arrow_drop_down',
                          className: 'pf-memjava-align__caret',
                        }),
                      ],
                    ),
                  },
                  procDumps.map((d, i) => {
                    const bytes = timelineData?.javaHeapBytesByTs.get(d.ts);
                    return m(MenuItem, {
                      key: d.ts.toString(),
                      label:
                        `Java Dump #${i + 1} · t=${secOf(d.ts)}` +
                        (bytes !== undefined
                          ? ` (${formatCompactBytes(bytes)})`
                          : ''),
                      active: d.ts === activeDump.ts,
                      onclick: () => onSelectDump(d.ts),
                    });
                  }),
                )
              : m(
                  '.pf-memjava-align',
                  {title: alignmentTooltip},
                  dumpBadgeContent,
                ),
          ),
      ]),
    ]);
  }

  private renderAlignedCaptureStrip(opts: {
    readonly trace: Trace;
    readonly timelineData: HeroTimelineData | undefined;
    readonly snapshots: ReadonlyArray<AlignedSnapshot> | undefined;
    readonly procDumps: ReadonlyArray<HeapDump>;
    readonly selection: MemSelection | undefined;
    readonly onSelectTimeline: (next: MemSelection | undefined) => void;
  }): m.Child {
    const {
      trace,
      timelineData,
      snapshots,
      procDumps,
      selection,
      onSelectTimeline,
    } = opts;
    if (timelineData === undefined) return undefined;

    const smaps = timelineData.smaps;
    const nativeSnaps = timelineData.nativeSnaps;
    if (
      smaps.length === 0 &&
      procDumps.length === 0 &&
      nativeSnaps.length === 0
    ) {
      return undefined;
    }

    const secOf = (ts: time) =>
      `${(Number(ts - trace.traceInfo.start) / 1e9).toFixed(1)}s`;
    const matched =
      snapshots !== undefined ? findMatchingSnapshot(snapshots, selection) : {};

    const baseTs = selectedBaseTs(selection);
    const smapsSelTs = selectedSmapsTs(selection);
    const javaSelTs = selectedJavaTs(selection);
    const nativeSelTs = selectedNativeTs(selection);

    const selSmaps =
      smaps.length > 0 ? nearestByTs(smaps, smapsSelTs) : undefined;
    const selJava =
      procDumps.length > 0 ? nearestByTs(procDumps, javaSelTs) : undefined;
    const selNative =
      nativeSnaps.length > 0
        ? nearestByTs(nativeSnaps, nativeSelTs)
        : undefined;

    if (selection?.kind === 'range' && baseTs !== undefined) {
      const baseSmaps =
        smaps.length > 0 ? nearestByTs(smaps, baseTs) : undefined;
      const baseJava =
        procDumps.length > 0 ? nearestByTs(procDumps, baseTs) : undefined;
      const baseNative =
        nativeSnaps.length > 0 ? nearestByTs(nativeSnaps, baseTs) : undefined;

      const headline =
        matched.base !== undefined &&
        matched.active !== undefined &&
        matched.base.id !== matched.active.id
          ? `Comparing #${matched.base.index} → #${matched.active.index}`
          : `Comparing ${secOf(selection.base)} → ${secOf(selection.sel)}`;

      return m(
        '.pf-memcapture-strip.pf-memcapture-strip--compare',
        {key: 'aligned-capture-strip'},
        [
          m('.pf-memcapture-strip__items', [
            m('span.pf-memcapture-strip__lead', [
              m(Icon, {icon: 'compare_arrows'}),
              headline,
            ]),
            baseSmaps !== undefined &&
              selSmaps !== undefined &&
              m('span.pf-memcapture-strip__item', [
                m(
                  'span.pf-memscope-capture__dot.pf-memscope-capture__dot--smaps',
                ),
                baseSmaps.ts !== selSmaps.ts
                  ? `Smaps ${secOf(baseSmaps.ts)} → ${secOf(selSmaps.ts)}`
                  : `Smaps ${secOf(selSmaps.ts)}`,
              ]),
            baseJava !== undefined &&
              selJava !== undefined &&
              m('span.pf-memcapture-strip__item', [
                m(
                  'span.pf-memscope-capture__dot.pf-memscope-capture__dot--dump',
                ),
                baseJava.ts !== selJava.ts
                  ? `Java ${secOf(baseJava.ts)} → ${secOf(selJava.ts)}`
                  : `Java ${secOf(selJava.ts)}`,
              ]),
            baseNative !== undefined &&
              selNative !== undefined &&
              m('span.pf-memcapture-strip__item', [
                m(
                  'span.pf-memscope-capture__dot.pf-memscope-capture__dot--native',
                ),
                baseNative.ts !== selNative.ts
                  ? `Native ${secOf(baseNative.ts)} → ${secOf(selNative.ts)}`
                  : `Native → ${secOf(selNative.ts)}`,
              ]),
          ]),
          m(Button, {
            label: 'Clear',
            icon: 'close',
            compact: true,
            variant: ButtonVariant.Minimal,
            onclick: () => onSelectTimeline(undefined),
          }),
        ],
      );
    }

    const snapTitle =
      matched.active !== undefined
        ? snapshots !== undefined && snapshots.length === 1
          ? `Capture #1 (t=${secOf(matched.active.ts)})`
          : `Viewing Snapshot #${matched.active.index}`
        : 'Latest capture';

    return m('.pf-memcapture-strip', {key: 'aligned-capture-strip'}, [
      m('.pf-memcapture-strip__items', [
        m('span.pf-memcapture-strip__lead', [
          m(Icon, {icon: 'schedule'}),
          snapTitle,
        ]),
        selSmaps !== undefined &&
          m('span.pf-memcapture-strip__item', [
            m('span.pf-memscope-capture__dot.pf-memscope-capture__dot--smaps'),
            `Smaps ${secOf(selSmaps.ts)}`,
          ]),
        selJava !== undefined &&
          m('span.pf-memcapture-strip__item', [
            m('span.pf-memscope-capture__dot.pf-memscope-capture__dot--dump'),
            `Java ${secOf(selJava.ts)}`,
          ]),
        selNative !== undefined &&
          m('span.pf-memcapture-strip__item', [
            m('span.pf-memscope-capture__dot.pf-memscope-capture__dot--native'),
            `Native → ${secOf(selNative.ts)}`,
          ]),
      ]),
      selection !== undefined &&
        m(Button, {
          label: 'Latest',
          compact: true,
          variant: ButtonVariant.Minimal,
          tooltip: 'Reset to latest snapshot',
          onclick: () => onSelectTimeline(undefined),
        }),
    ]);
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
    readonly isSingleHeapDumpMode: boolean;
    readonly headerMeta?: ProcessHeaderMeta;
    readonly selection?: MemSelection;
    readonly timelineData?: HeroTimelineData;
    readonly snapshots?: ReadonlyArray<AlignedSnapshot>;
    readonly tabs: ReadonlyArray<MemoryTab>;
    readonly activeTab: MemoryTab | undefined;
    readonly selectDump?: (ts: time) => void;
    readonly openJavaHeap?: (ts: time, view: JavaHeapView) => void;
    readonly onSelectTimeline: (next: MemSelection | undefined) => void;
    readonly onCloseTab: (tab: MemoryTab) => void;
    readonly onCloseAllTabs: () => void;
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
      isSingleHeapDumpMode,
      headerMeta,
      selection,
      timelineData,
      snapshots,
      tabs,
      activeTab,
      selectDump,
      openJavaHeap,
      onSelectTimeline,
      onCloseTab,
      onCloseAllTabs,
    } = opts;

    const activePane = mainPaneForView(activeView);
    this.activatedPanes.add(activePane);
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
    }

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
              'main.pf-memtree-main.pf-memtree-main--scroll',
              m(
                '.pf-memtree-stack',
                this.renderOverviewSections({
                  trace,
                  upid,
                  smapsAvailable,
                  dumpsAvailable,
                  bitmapsAvailable,
                  nativeAvailable,
                  isSingleHeapDumpMode,
                  headerMeta,
                  selection,
                  timelineData,
                  snapshots,
                  procDumps,
                  selectDump,
                  openJavaHeap,
                  onSelectTimeline,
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
              'main.pf-memtree-main.pf-memtree-main--scroll',
              m(
                '.pf-memtree-stack',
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
                'main.pf-memtree-main.pf-memtree-main--scroll',
                m(
                  '.pf-memtree-empty',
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
            : m('main.pf-memtree-main.pf-memtree-main--fill', [
                !isSingleHeapDumpMode &&
                  this.renderJavaSubNav({
                    trace,
                    upid,
                    activeView,
                    hasFieldValues,
                    tabs,
                    activeTab,
                    procDumps,
                    activeDump,
                    timelineData,
                    snapshots,
                    onSelectDump: selectDump,
                    onCloseTab,
                    onCloseAllTabs,
                  }),
                m(
                  '.pf-memjava-stage',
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
                ),
              ])
          : undefined,
      ),

      m(
        Gate,
        {key: 'native', open: activePane === 'native'},
        this.activatedPanes.has('native')
          ? m(
              'main.pf-memtree-main.pf-memtree-main--fill',
              m(NativeFlamegraphView, {
                trace,
                upid,
                selTs: selectedNativeTs(selection),
                baseTs: selectedBaseTs(selection),
                displayMode: this.lastNativeDisplayMode,
                onDisplayModeChange: (mode) => {
                  this.lastNativeDisplayMode = mode;
                  navigateMemory(trace, upid, nativeViewForDisplayMode(mode));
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
    readonly isSingleHeapDumpMode: boolean;
    readonly headerMeta?: ProcessHeaderMeta;
    readonly selection?: MemSelection;
    readonly timelineData?: HeroTimelineData;
    readonly snapshots?: ReadonlyArray<AlignedSnapshot>;
    readonly procDumps: ReadonlyArray<HeapDump>;
    readonly selectDump?: (ts: time) => void;
    readonly openJavaHeap?: (ts: time, view: JavaHeapView) => void;
    readonly onSelectTimeline: (next: MemSelection | undefined) => void;
  }): m.Child[] {
    const {
      trace,
      upid,
      smapsAvailable,
      dumpsAvailable,
      bitmapsAvailable,
      nativeAvailable,
      isSingleHeapDumpMode,
      headerMeta,
      selection,
      timelineData,
      snapshots,
      procDumps,
      selectDump,
      openJavaHeap,
      onSelectTimeline,
    } = opts;

    const children: m.Child[] = [];

    // In Memscope mode, render the compact Aligned Capture Strip showing the
    // exact resolved Smaps / Java / Native timestamps for the active selection.
    if (!isSingleHeapDumpMode) {
      const strip = this.renderAlignedCaptureStrip({
        trace,
        timelineData,
        snapshots,
        procDumps,
        selection,
        onSelectTimeline,
      });
      if (strip !== undefined) {
        children.push(strip);
      }
    }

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

    // Only include the Smaps MemoryMap panel when smaps data is available
    // (never render an empty dashed "No smaps data" panel on heap-dump-only
    // traces).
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
