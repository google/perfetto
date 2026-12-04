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
import {
  HeapDumpContentView,
  isInspectionJavaView,
  type PrimaryJavaHeapView,
} from './java_heap/heap_dump_content_view';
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
import {MemoryTimelineHero} from './memory_timeline_hero';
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

interface JavaToolTabItem {
  readonly key: PrimaryJavaHeapView['kind'];
  readonly view: PrimaryJavaHeapView;
  readonly label: string;
  readonly icon: string;
}

const JAVA_TOOL_ITEMS: ReadonlyArray<JavaToolTabItem> = [
  {
    key: 'java-flamegraph',
    view: {kind: 'java-flamegraph'},
    label: 'Flamegraph',
    icon: 'local_fire_department',
  },
  {
    key: 'java-classes',
    view: {kind: 'java-classes'},
    label: 'Classes',
    icon: 'category',
  },
  {
    key: 'java-objects',
    view: {kind: 'java-objects'},
    label: 'Objects',
    icon: 'data_object',
  },
  {
    key: 'java-dominators',
    view: {kind: 'java-dominators'},
    label: 'Dominators',
    icon: 'account_tree',
  },
  {
    key: 'java-bitmaps',
    view: {kind: 'java-bitmaps'},
    label: 'Bitmaps',
    icon: 'photo_library',
  },
  {
    key: 'java-strings',
    view: {kind: 'java-strings'},
    label: 'Strings',
    icon: 'text_fields',
  },
  {
    key: 'java-arrays',
    view: {kind: 'java-arrays'},
    label: 'Arrays',
    icon: 'view_array',
  },
  {
    key: 'java-callstack',
    view: {kind: 'java-callstack'},
    label: 'Callstack',
    icon: 'format_list_numbered',
  },
];

const DUPLICATES_TOOL_ITEM: JavaToolTabItem = {
  key: 'java-duplicates',
  view: {kind: 'java-duplicates'},
  label: 'Duplicates',
  icon: 'content_copy',
};

function primaryJavaViewLabel(view: PrimaryJavaHeapView): string {
  switch (view.kind) {
    case 'java-flamegraph':
      return 'Flamegraph';
    case 'java-classes':
      return 'Classes';
    case 'java-objects':
      return 'Objects';
    case 'java-dominators':
      return 'Dominators';
    case 'java-bitmaps':
      return 'Bitmaps';
    case 'java-strings':
      return 'Strings';
    case 'java-arrays':
      return 'Arrays';
    case 'java-callstack':
      return 'Callstack';
    case 'java-duplicates':
      return 'Duplicates';
    default:
      assertUnreachable(view);
  }
}

function formatUptimeShort(ns: number): string {
  const secs = Math.max(0, ns) / 1e9;
  if (secs < 60) return `${secs.toFixed(0)}s`;
  const mins = secs / 60;
  if (mins < 60) return `${Math.floor(mins)}m ${Math.round(secs % 60)}s`;
  return `${Math.floor(mins / 60)}h ${Math.round(mins % 60)}m`;
}

function formatTraceSec(traceStart: time, ts: time): string {
  return `${(Number(ts - traceStart) / 1e9).toFixed(1)}s`;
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

const TAB_LABEL_MAX = 30;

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

interface DynamicInspectionChipAttrs {
  readonly engine: Engine;
  readonly tab: MemoryTab;
  readonly href: string;
  readonly active: boolean;
  readonly onClose: () => void;
}

class DynamicInspectionChip implements m.ClassComponent<DynamicInspectionChipAttrs> {
  private readonly labelMemo = new AsyncMemo<string>();

  onremove() {
    this.labelMemo.dispose();
  }

  view({attrs}: m.Vnode<DynamicInspectionChipAttrs>) {
    const {engine, tab, href, active, onClose} = attrs;
    const label =
      this.labelMemo.use({
        key: memoryTabKey(tab),
        compute: () => loadMemoryTabLabel(engine, tab),
      }).data ?? defaultMemoryTabLabel(tab);
    const icon = tab.kind === 'flamegraph' ? 'filter_list' : 'data_object';

    return m(
      '.pf-memsplit-insp-chip',
      {
        className: classNames(active && 'pf-memsplit-insp-chip--active'),
      },
      [
        m('a.pf-memsplit-insp-chip__link', {href, title: label}, [
          m(Icon, {icon, className: 'pf-memsplit-insp-chip__icon'}),
          m('span.pf-memsplit-insp-chip__label', label),
        ]),
        m(
          'button.pf-memsplit-insp-chip__close',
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
  private readonly activatedPanes = new Set<MainPaneKey>();
  private lastNativeDisplayMode: 'flamegraph' | 'tree' | 'flat' = 'flamegraph';
  private lastSmapsFilter?: string;
  private lastPrimaryJavaView: PrimaryJavaHeapView = {kind: 'java-flamegraph'};
  private lastJavaView: JavaHeapView = {kind: 'java-flamegraph'};
  private scrubberExpanded = true;
  private splitInspector = true;

  onremove() {
    this.procsSlot.dispose();
    this.heapMetaSlot.dispose();
    this.captureSlot.dispose();
    this.headerMetaSlot.dispose();
  }

  view({attrs}: m.Vnode<MemoryOverviewPageAttrs>) {
    const {trace, upid, activeView, storage} = attrs;

    const procs = this.procsSlot.use({
      key: trace.traceInfo.uuid,
      compute: () => loadProcessMemoryStats(trace.engine),
    }).data;

    if (procs === undefined) {
      return m(
        '.pf-memscope-page.pf-memsplit-page',
        m(
          '.pf-memsplit-page__empty',
          m(EmptyState, {icon: 'hourglass', title: 'Loading processes...'}),
        ),
      );
    }

    if (procs.length === 0) {
      return m(
        '.pf-memscope-page.pf-memsplit-page',
        m(
          '.pf-memsplit-page__empty',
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

    const smapsAvailable =
      capture !== undefined
        ? capture.smaps.samples > 0
        : (selectedProc?.smapsSnapshots ?? 0) > 0;
    const dumpsAvailable =
      procDumps.length > 0 ||
      (capture !== undefined && capture.dumps > 0) ||
      (selectedProc !== undefined && selectedProc.heapDumps > 0);
    const bitmapsAvailable = capture === undefined || capture.hasBitmaps;
    const nativeAvailable =
      capture !== undefined
        ? capture.native.samples > 0
        : (selectedProc?.nativeDumps ?? 0) > 0;

    const smapsCount =
      capture?.smaps.samples ?? selectedProc?.smapsSnapshots ?? 0;
    const javaCount = Math.max(
      selectedProc?.heapDumps ?? 0,
      procDumps.length,
      capture?.dumps ?? 0,
    );
    const nativeCount =
      capture?.native.samples ?? selectedProc?.nativeDumps ?? 0;
    const totalDumps = smapsCount + javaCount + nativeCount;
    const distinctCaptureCount = capture?.distinctCaptureTs ?? totalDumps;

    const isSingleHeapDumpMode =
      !smapsAvailable && !nativeAvailable && dumpsAvailable && javaCount <= 1;
    const hasTimeline =
      !isSingleHeapDumpMode &&
      validUpid !== undefined &&
      captureError === undefined &&
      distinctCaptureCount > 1;

    const activePane = mainPaneForView(activeView);
    if (isJavaHeapView(activeView)) {
      this.lastJavaView = activeView;
      if (!isInspectionJavaView(activeView)) {
        this.lastPrimaryJavaView = activeView;
      }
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
        isJavaHeapView(activeView) &&
        isInspectionJavaView(activeView)
      ) {
        navigateMemory(trace, validUpid, this.lastPrimaryJavaView, {
          replace: true,
        });
      }
    };

    const selectDumpTs = (ts: time) => {
      if (validUpid === undefined || activeDump?.ts === ts) return;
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
      if (isJavaHeapView(activeView) && isInspectionJavaView(activeView)) {
        navigateMemory(trace, validUpid, this.lastPrimaryJavaView, {
          replace: true,
        });
      }
    };

    const handleSwitchProcess = (proc: ProcMemStat) => {
      if (proc.upid === validUpid) return;
      storage.set(withClearedDumpState(storage.get()));
      this.lastPrimaryJavaView = {kind: 'java-flamegraph'};
      this.lastJavaView = {kind: 'java-flamegraph'};
      this.lastSmapsFilter = undefined;
      let nextView: MemoryView = activeView;
      if (nextView.kind === 'smaps') {
        nextView =
          proc.smapsSnapshots > 0 ? {kind: 'smaps'} : {kind: 'overview'};
      } else if (isJavaHeapView(nextView)) {
        if (proc.heapDumps === 0) {
          nextView = {kind: 'overview'};
        } else if (isInspectionJavaView(nextView)) {
          nextView = {kind: 'java-flamegraph'};
        }
      } else if (
        (nextView.kind === 'native-flamegraph' ||
          nextView.kind === 'native-tree' ||
          nextView.kind === 'native-allocators') &&
        proc.nativeDumps === 0
      ) {
        nextView = {kind: 'overview'};
      }
      navigateMemory(trace, proc.upid, nextView);
    };

    const storedTabs = state.tabs ?? [];
    const activeTab = tabForMemoryView(activeView);
    const displayTabs =
      activeTab !== undefined &&
      !storedTabs.some((t) => memoryTabEquals(t, activeTab))
        ? [...storedTabs, activeTab]
        : storedTabs;

    const showInspectionsDock =
      validUpid !== undefined &&
      captureError === undefined &&
      activePane === 'java' &&
      dumpsAvailable &&
      displayTabs.length > 0;

    return m('.pf-memscope-page.pf-memsplit-page', [
      // Top Command Chrome: Single-Dump HDE Bar OR Memscope Command Header +
      // Collapsible Scrubber Dock + Contextual Java Sub-Tool Bar + Inspections Dock
      m('.pf-memsplit-chrome', [
        isSingleHeapDumpMode && validUpid !== undefined
          ? this.renderSingleDumpHeader({
              trace,
              procs,
              selectedProc,
              validUpid,
              capture,
              headerMeta,
              activeView,
              hasFieldValues,
              onSelectProcess: handleSwitchProcess,
              onSelectDump: selectDumpTs,
            })
          : this.renderMemscopeHeader({
              trace,
              procs,
              selectedProc,
              validUpid,
              capture,
              headerMeta,
              activePane,
              smapsAvailable,
              dumpsAvailable,
              nativeAvailable,
              hasTimeline,
              selection: currentSelection,
              onSelectProcess: handleSwitchProcess,
              onSelectDump: selectDumpTs,
            }),

        // Row 2: Collapsible Full-Bleed Time-Lens Scrubber Dock
        hasTimeline &&
          validUpid !== undefined &&
          m(
            Gate,
            {key: 'scrubber-dock', open: this.scrubberExpanded},
            m(MemoryTimelineHero, {
              trace,
              upid: validUpid,
              procDumps,
              activeDump,
              selection: currentSelection,
              onSelect: handleSelectTimeline,
            }),
          ),

        // Row 3: Contextual Java Sub-Tool Bar (Memscope mode only)
        !isSingleHeapDumpMode &&
          validUpid !== undefined &&
          captureError === undefined &&
          activePane === 'java' &&
          dumpsAvailable &&
          this.renderJavaSubBar({
            trace,
            upid: validUpid,
            activeView,
            hasFieldValues,
            procDumps,
            activeDump,
            onSelectDump: selectDumpTs,
          }),

        // Inspections Dock Bar (both Single Heap Dump and Memscope modes)
        showInspectionsDock &&
          this.renderInspectionsDock({
            trace,
            upid: validUpid,
            storage,
            activeView,
            activeTab,
            displayTabs,
          }),

        captureError !== undefined && m('p.pf-error', `Error: ${captureError}`),
      ]),

      // Full-Width Main Workspace (zero secondary sidebar!)
      validUpid === undefined
        ? m(
            '.pf-memsplit-page__empty',
            m(EmptyState, {
              icon: 'error_outline',
              title: 'Unable to resolve process from URL',
            }),
          )
        : captureError === undefined &&
          m(
            '.pf-memsplit-workspace',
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
              selectDumpTs,
            }),
          ),
    ]);
  }

  private renderProcessIdentity(opts: {
    readonly procs: ProcWithMem;
    readonly selectedProc: ProcMemStat | undefined;
    readonly validUpid: number | undefined;
    readonly capture: CaptureInfo | undefined;
    readonly headerMeta: ProcessHeaderMeta | undefined;
    readonly onSelectProcess: (proc: ProcMemStat) => void;
    readonly onSelectDump: (ts: time) => void;
  }): m.Children {
    const {
      procs,
      selectedProc,
      validUpid,
      capture,
      headerMeta,
      onSelectProcess,
      onSelectDump,
    } = opts;

    const procName = selectedProc?.procName ?? capture?.processName ?? '…';
    const pid = selectedProc?.pid ?? capture?.pid;
    const oomBucket =
      headerMeta?.oomScoreAdj !== undefined
        ? oomScoreBucket(headerMeta.oomScoreAdj)
        : undefined;
    const hasMeta =
      headerMeta?.uptimeNs !== undefined ||
      oomBucket !== undefined ||
      headerMeta?.oome !== undefined;
    const canSwitchProc = procs.length > 1;

    const procControl = canSwitchProc
      ? m(
          PopupMenu,
          {
            position: PopupPosition.BottomStart,
            trigger: m(
              'button.pf-memsplit-proc-btn',
              {
                type: 'button',
                title: `${procName} (PID ${pid ?? '?'})`,
              },
              [
                m('span.pf-memsplit-proc-btn__name', procName),
                pid !== undefined &&
                  m('span.pf-memsplit-proc-btn__pid', `PID ${pid}`),
                m(Icon, {
                  icon: 'arrow_drop_down',
                  className: 'pf-memsplit-proc-btn__caret',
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
          '.pf-memsplit-proc-label',
          {title: `${procName} (PID ${pid ?? '?'})`},
          [
            m('span.pf-memsplit-proc-btn__name', procName),
            pid !== undefined &&
              m('span.pf-memsplit-proc-btn__pid', `PID ${pid}`),
          ],
        );

    const metaBadges =
      hasMeta &&
      m('.pf-memsplit-meta-badges', [
        headerMeta?.uptimeNs !== undefined &&
          m(
            'span.pf-memsplit-meta-badge',
            {title: 'Process uptime at heap dump'},
            `Uptime ${formatUptimeShort(headerMeta.uptimeNs)}`,
          ),
        headerMeta?.oomScoreAdj !== undefined &&
          oomBucket !== undefined &&
          m(
            'span.pf-memsplit-meta-badge',
            {title: `OOM adjustment score: ${headerMeta.oomScoreAdj}`},
            `OOM ${headerMeta.oomScoreAdj} (${oomBucketLabel(oomBucket)})`,
          ),
        headerMeta?.oome !== undefined &&
          validUpid !== undefined &&
          m(
            'a.pf-memsplit-oome-chip',
            {
              href: memoryHref(validUpid, {kind: 'java-callstack'}),
              title: 'OutOfMemoryError detected — inspect OOME callstack',
              onclick: () => {
                if (headerMeta.oomeDumpTs !== undefined) {
                  onSelectDump(headerMeta.oomeDumpTs);
                }
              },
            },
            [
              m(Icon, {
                icon: 'bug_report',
                className: 'pf-memsplit-oome-chip__icon',
              }),
              m('span', 'OOME'),
            ],
          ),
      ]);

    return m('.pf-memsplit-identity', [procControl, metaBadges]);
  }

  private renderSingleDumpHeader(opts: {
    readonly trace: Trace;
    readonly procs: ProcWithMem;
    readonly selectedProc: ProcMemStat | undefined;
    readonly validUpid: number;
    readonly capture: CaptureInfo | undefined;
    readonly headerMeta: ProcessHeaderMeta | undefined;
    readonly activeView: MemoryView;
    readonly hasFieldValues: boolean;
    readonly onSelectProcess: (proc: ProcMemStat) => void;
    readonly onSelectDump: (ts: time) => void;
  }): m.Children {
    const {
      procs,
      selectedProc,
      validUpid,
      capture,
      headerMeta,
      activeView,
      hasFieldValues,
      onSelectProcess,
      onSelectDump,
    } = opts;

    const isInspecting =
      isJavaHeapView(activeView) && isInspectionJavaView(activeView);
    const javaTools = hasFieldValues
      ? [...JAVA_TOOL_ITEMS, DUPLICATES_TOOL_ITEM]
      : JAVA_TOOL_ITEMS;

    return m('header.pf-memsplit-header.pf-memsplit-header--single', [
      this.renderProcessIdentity({
        procs,
        selectedProc,
        validUpid,
        capture,
        headerMeta,
        onSelectProcess,
        onSelectDump,
      }),

      m('nav.pf-memsplit-lens-tabs', {'aria-label': 'Heap dump views'}, [
        m(
          'a.pf-memsplit-lens-tab',
          {
            key: 'overview',
            href: memoryHref(validUpid, {kind: 'overview'}),
            className: classNames(
              activeView.kind === 'overview' && 'pf-memsplit-lens-tab--active',
            ),
          },
          [
            m(Icon, {
              icon: 'donut_large',
              className: 'pf-memsplit-lens-tab__icon',
            }),
            m('span', 'Overview'),
          ],
        ),
        javaTools.map((item) => {
          const isDirectActive = activeView.kind === item.key;
          const isSplitHost =
            isInspecting &&
            this.splitInspector &&
            this.lastPrimaryJavaView.kind === item.key;
          return m(
            'a.pf-memsplit-lens-tab',
            {
              key: item.key,
              href: memoryHref(validUpid, item.view),
              className: classNames(
                isDirectActive && 'pf-memsplit-lens-tab--active',
                isSplitHost && 'pf-memsplit-lens-tab--split-host',
              ),
            },
            [
              m(Icon, {
                icon: item.icon,
                className: 'pf-memsplit-lens-tab__icon',
              }),
              m('span', item.label),
            ],
          );
        }),
      ]),
    ]);
  }

  private renderMemscopeHeader(opts: {
    readonly trace: Trace;
    readonly procs: ProcWithMem;
    readonly selectedProc: ProcMemStat | undefined;
    readonly validUpid: number | undefined;
    readonly capture: CaptureInfo | undefined;
    readonly headerMeta: ProcessHeaderMeta | undefined;
    readonly activePane: MainPaneKey;
    readonly smapsAvailable: boolean;
    readonly dumpsAvailable: boolean;
    readonly nativeAvailable: boolean;
    readonly hasTimeline: boolean;
    readonly selection: MemSelection | undefined;
    readonly onSelectProcess: (proc: ProcMemStat) => void;
    readonly onSelectDump: (ts: time) => void;
  }): m.Children {
    const {
      trace,
      procs,
      selectedProc,
      validUpid,
      capture,
      headerMeta,
      activePane,
      smapsAvailable,
      dumpsAvailable,
      nativeAvailable,
      hasTimeline,
      selection,
      onSelectProcess,
      onSelectDump,
    } = opts;

    const traceStart = trace.traceInfo.start;
    const nativeTarget: MemoryView =
      this.lastNativeDisplayMode === 'tree'
        ? {kind: 'native-tree'}
        : this.lastNativeDisplayMode === 'flat'
          ? {kind: 'native-allocators'}
          : {kind: 'native-flamegraph'};
    const smapsTarget: MemoryView =
      this.lastSmapsFilter !== undefined
        ? {kind: 'smaps', filter: this.lastSmapsFilter}
        : {kind: 'smaps'};

    const domainPills: m.Children[] = [];
    if (validUpid !== undefined) {
      domainPills.push(
        m(
          'a.pf-memsplit-domain-pill',
          {
            key: 'overview',
            href: memoryHref(validUpid, {kind: 'overview'}),
            className: classNames(
              activePane === 'overview' && 'pf-memsplit-domain-pill--active',
            ),
          },
          [
            m(
              'span.pf-memsplit-domain-pill__dot.pf-memsplit-domain-pill__dot--overview',
            ),
            m('span', 'Overview'),
          ],
        ),
      );
      if (smapsAvailable || activePane === 'smaps') {
        domainPills.push(
          m(
            'a.pf-memsplit-domain-pill',
            {
              key: 'smaps',
              href: memoryHref(validUpid, smapsTarget),
              className: classNames(
                activePane === 'smaps' && 'pf-memsplit-domain-pill--active',
                !smapsAvailable && 'pf-memsplit-domain-pill--muted',
              ),
            },
            [
              m(
                'span.pf-memsplit-domain-pill__dot.pf-memsplit-domain-pill__dot--smaps',
              ),
              m('span', 'VMA (Smaps)'),
            ],
          ),
        );
      }
      if (dumpsAvailable || activePane === 'java') {
        domainPills.push(
          m(
            'a.pf-memsplit-domain-pill',
            {
              key: 'java',
              href: memoryHref(validUpid, this.lastJavaView),
              className: classNames(
                activePane === 'java' && 'pf-memsplit-domain-pill--active',
                !dumpsAvailable && 'pf-memsplit-domain-pill--muted',
              ),
            },
            [
              m(
                'span.pf-memsplit-domain-pill__dot.pf-memsplit-domain-pill__dot--java',
              ),
              m('span', 'Java Heap'),
            ],
          ),
        );
      }
      if (nativeAvailable || activePane === 'native') {
        domainPills.push(
          m(
            'a.pf-memsplit-domain-pill',
            {
              key: 'native',
              href: memoryHref(validUpid, nativeTarget),
              className: classNames(
                activePane === 'native' && 'pf-memsplit-domain-pill--active',
                !nativeAvailable && 'pf-memsplit-domain-pill--muted',
              ),
            },
            [
              m(
                'span.pf-memsplit-domain-pill__dot.pf-memsplit-domain-pill__dot--native',
              ),
              m('span', 'Native Heap'),
            ],
          ),
        );
      }
    }

    // Time-Lens status pill label
    let timeLensText = 'Latest';
    let timeLensMode: 'latest' | 'pinned' | 'compare' = 'latest';
    if (selection?.kind === 'range') {
      timeLensMode = 'compare';
      timeLensText = `Δ ${formatTraceSec(traceStart, selection.base)} → ${formatTraceSec(traceStart, selection.sel)}`;
    } else if (selection?.kind === 'single') {
      timeLensMode = 'pinned';
      const ts =
        selection.sel.smaps ?? selection.sel.java ?? selection.sel.native;
      timeLensText =
        ts !== undefined
          ? `Pinned · ${formatTraceSec(traceStart, ts)}`
          : 'Pinned';
    } else if (capture?.latestCaptureTs !== undefined) {
      timeLensText = `Latest · ${formatTraceSec(traceStart, capture.latestCaptureTs)}`;
    }

    return m('header.pf-memsplit-header.pf-memsplit-header--memscope', [
      m(
        '.pf-memsplit-header__left',
        this.renderProcessIdentity({
          procs,
          selectedProc,
          validUpid,
          capture,
          headerMeta,
          onSelectProcess,
          onSelectDump,
        }),
      ),

      m(
        'nav.pf-memsplit-domains',
        {'aria-label': 'Memory domains'},
        domainPills,
      ),

      hasTimeline &&
        m('.pf-memsplit-header__right', [
          m(
            'button.pf-memsplit-timelens-pill',
            {
              type: 'button',
              className: classNames(
                timeLensMode === 'compare' &&
                  'pf-memsplit-timelens-pill--compare',
                timeLensMode === 'pinned' &&
                  'pf-memsplit-timelens-pill--pinned',
              ),
              title: this.scrubberExpanded
                ? 'Click to collapse Time-Lens scrubber'
                : 'Click to expand Time-Lens scrubber',
              onclick: () => {
                this.scrubberExpanded = !this.scrubberExpanded;
              },
            },
            [
              m(Icon, {
                icon:
                  timeLensMode === 'compare'
                    ? 'compare_arrows'
                    : timeLensMode === 'pinned'
                      ? 'push_pin'
                      : 'schedule',
                className: 'pf-memsplit-timelens-pill__icon',
              }),
              m('span.pf-memsplit-timelens-pill__text', timeLensText),
            ],
          ),
          m(Button, {
            icon: this.scrubberExpanded ? 'expand_less' : 'expand_more',
            compact: true,
            variant: ButtonVariant.Outlined,
            tooltip: this.scrubberExpanded
              ? 'Collapse timeline scrubber'
              : 'Expand timeline scrubber',
            onclick: () => {
              this.scrubberExpanded = !this.scrubberExpanded;
            },
          }),
        ]),
    ]);
  }

  private renderJavaSubBar(opts: {
    readonly trace: Trace;
    readonly upid: number;
    readonly activeView: MemoryView;
    readonly hasFieldValues: boolean;
    readonly procDumps: ReadonlyArray<HeapDump>;
    readonly activeDump: HeapDump | undefined;
    readonly onSelectDump: (ts: time) => void;
  }): m.Children {
    const {
      trace,
      upid,
      activeView,
      hasFieldValues,
      procDumps,
      activeDump,
      onSelectDump,
    } = opts;

    const traceStart = trace.traceInfo.start;
    const isInspecting =
      isJavaHeapView(activeView) && isInspectionJavaView(activeView);
    const javaTools = hasFieldValues
      ? [...JAVA_TOOL_ITEMS, DUPLICATES_TOOL_ITEM]
      : JAVA_TOOL_ITEMS;
    const activeDumpIdx =
      activeDump !== undefined ? procDumps.indexOf(activeDump) : -1;

    return m('.pf-memsplit-subbar', [
      m(
        'nav.pf-memsplit-subbar__tabs',
        {'aria-label': 'Java heap tools'},
        javaTools.map((item) => {
          const isDirectActive = activeView.kind === item.key;
          const isSplitHost =
            isInspecting &&
            this.splitInspector &&
            this.lastPrimaryJavaView.kind === item.key;
          return m(
            'a.pf-memsplit-subpill',
            {
              key: item.key,
              href: memoryHref(upid, item.view),
              className: classNames(
                isDirectActive && 'pf-memsplit-subpill--active',
                isSplitHost && 'pf-memsplit-subpill--split-host',
              ),
            },
            [
              m(Icon, {
                icon: item.icon,
                className: 'pf-memsplit-subpill__icon',
              }),
              m('span', item.label),
            ],
          );
        }),
      ),

      procDumps.length > 1 &&
        activeDump !== undefined &&
        m(
          '.pf-memsplit-subbar__right',
          m(
            PopupMenu,
            {
              position: PopupPosition.BottomEnd,
              trigger: m(
                'button.pf-memsplit-dump-picker',
                {
                  type: 'button',
                  title: 'Switch active Java heap dump (synced with timeline)',
                },
                [
                  m('span.pf-memsplit-dump-picker__glyph'),
                  m(
                    'span.pf-memsplit-dump-picker__label',
                    `Java #${activeDumpIdx + 1} · t=${formatTraceSec(traceStart, activeDump.ts)}`,
                  ),
                  m(Icon, {
                    icon: 'arrow_drop_down',
                    className: 'pf-memsplit-dump-picker__caret',
                  }),
                ],
              ),
            },
            procDumps.map((d, i) =>
              m(MenuItem, {
                key: d.ts.toString(),
                label: `Java #${i + 1} · t=${formatTraceSec(traceStart, d.ts)}`,
                active: d.ts === activeDump.ts,
                onclick: () => onSelectDump(d.ts),
              }),
            ),
          ),
        ),
    ]);
  }

  private renderInspectionsDock(opts: {
    readonly trace: Trace;
    readonly upid: number;
    readonly storage: Storage<MemscopeState>;
    readonly activeView: MemoryView;
    readonly activeTab: MemoryTab | undefined;
    readonly displayTabs: ReadonlyArray<MemoryTab>;
  }): m.Children {
    const {trace, upid, storage, activeView, activeTab, displayTabs} = opts;
    const isInspecting =
      isJavaHeapView(activeView) && isInspectionJavaView(activeView);
    const backLabel = primaryJavaViewLabel(this.lastPrimaryJavaView);

    const closeTab = (tab: MemoryTab) => {
      const idx = displayTabs.findIndex((t) => memoryTabEquals(t, tab));
      const wasActive =
        activeTab !== undefined && memoryTabEquals(activeTab, tab);
      storage.set(withRemovedTab(storage.get(), tab));
      if (wasActive) {
        const remaining = displayTabs.filter((t) => !memoryTabEquals(t, tab));
        const neighbor =
          remaining.length > 0
            ? remaining[Math.min(Math.max(0, idx), remaining.length - 1)]
            : undefined;
        if (neighbor !== undefined) {
          navigateMemory(trace, upid, viewForMemoryTab(neighbor));
        } else {
          navigateMemory(trace, upid, this.lastPrimaryJavaView);
        }
      }
    };

    const closeAllTabs = () => {
      let nextState = storage.get();
      for (const tab of displayTabs) {
        nextState = withRemovedTab(nextState, tab);
      }
      storage.set(nextState);
      if (isInspecting) {
        navigateMemory(trace, upid, this.lastPrimaryJavaView);
      }
    };

    return m('.pf-memsplit-inspections', [
      isInspecting
        ? m(
            'a.pf-memsplit-inspections__back',
            {
              href: memoryHref(upid, this.lastPrimaryJavaView),
              title: `Return to ${backLabel} full-width`,
            },
            [
              m(Icon, {
                icon: 'arrow_back',
                className: 'pf-memsplit-inspections__back-icon',
              }),
              m('span', `Back to ${backLabel}`),
            ],
          )
        : m('.pf-memsplit-inspections__heading', [
            m(Icon, {
              icon: 'vertical_split',
              className: 'pf-memsplit-inspections__heading-icon',
            }),
            m('span', 'Inspections'),
          ]),

      m(
        '.pf-memsplit-inspections__chips',
        displayTabs.map((tab) =>
          m(DynamicInspectionChip, {
            key: memoryTabKey(tab),
            engine: trace.engine,
            tab,
            href: memoryHref(upid, viewForMemoryTab(tab)),
            active: activeTab !== undefined && memoryTabEquals(activeTab, tab),
            onClose: () => closeTab(tab),
          }),
        ),
      ),

      m('.pf-memsplit-inspections__actions', [
        m(Button, {
          icon: 'vertical_split',
          label: 'Split side-by-side',
          compact: true,
          variant: this.splitInspector
            ? ButtonVariant.Filled
            : ButtonVariant.Outlined,
          intent: this.splitInspector ? Intent.Primary : Intent.None,
          active: this.splitInspector,
          tooltip: this.splitInspector
            ? 'Show inspector full-width'
            : `Show ${backLabel} and inspector side-by-side`,
          onclick: () => {
            if (isInspecting) {
              this.splitInspector = !this.splitInspector;
            } else {
              this.splitInspector = true;
              const latestTab = displayTabs[displayTabs.length - 1];
              if (latestTab !== undefined) {
                navigateMemory(trace, upid, viewForMemoryTab(latestTab));
              }
            }
          },
        }),
        displayTabs.length > 1 &&
          m(Button, {
            icon: 'close',
            compact: true,
            variant: ButtonVariant.Minimal,
            tooltip: 'Close all open inspections',
            onclick: closeAllTabs,
          }),
      ]),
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
    readonly headerMeta?: ProcessHeaderMeta;
    readonly selection?: MemSelection;
    readonly selectDumpTs: (ts: time) => void;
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
      selectDumpTs,
    } = opts;

    const activePane = mainPaneForView(activeView);
    this.activatedPanes.add(activePane);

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
              'main.pf-memsplit-main.pf-memsplit-main--scroll',
              m(
                '.pf-memsplit-stack',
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
              'main.pf-memsplit-main.pf-memsplit-main--scroll',
              m(
                '.pf-memsplit-stack',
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
                'main.pf-memsplit-main.pf-memsplit-main--scroll',
                m(
                  '.pf-memsplit-empty',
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
                'main.pf-memsplit-main.pf-memsplit-main--fill',
                m(HeapDumpContentView, {
                  trace,
                  storage,
                  upid,
                  activeDump,
                  hasFieldValues,
                  view: isJavaHeapView(activeView)
                    ? activeView
                    : this.lastJavaView,
                  primaryView: this.lastPrimaryJavaView,
                  splitInspector: this.splitInspector,
                }),
              )
          : undefined,
      ),

      m(
        Gate,
        {key: 'native', open: activePane === 'native'},
        this.activatedPanes.has('native')
          ? m(
              'main.pf-memsplit-main.pf-memsplit-main--fill',
              m(NativeFlamegraphView, {
                trace,
                upid,
                selTs: selectedNativeTs(selection),
                baseTs: selectedBaseTs(selection),
                displayMode: this.lastNativeDisplayMode,
                onDisplayModeChange: (mode) => {
                  const target: MemoryView =
                    mode === 'tree'
                      ? {kind: 'native-tree'}
                      : mode === 'flat'
                        ? {kind: 'native-allocators'}
                        : {kind: 'native-flamegraph'};
                  navigateMemory(trace, upid, target);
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
      }),
    );

    // Keep sections with data at the top and omit MemoryMap completely when
    // smaps is absent so single-dump traces never show an empty dashed box.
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
      {key: 'oome', className: 'pf-memsplit-oome-panel'},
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
      m('span.pf-memsplit-proc-opt__tag', [
        m('span.pf-memscope-capture__dot.pf-memscope-capture__dot--smaps'),
        `${p.smapsSnapshots} smaps`,
      ]),
    );
  }
  if (p.heapDumps > 0) {
    tags.push(
      m('span.pf-memsplit-proc-opt__tag', [
        m('span.pf-memscope-capture__dot.pf-memscope-capture__dot--dump'),
        `${p.heapDumps} java`,
      ]),
    );
  }
  if (p.nativeDumps > 0) {
    tags.push(
      m('span.pf-memsplit-proc-opt__tag', [
        m('span.pf-memscope-capture__dot.pf-memscope-capture__dot--native'),
        `${p.nativeDumps} native`,
      ]),
    );
  }
  return m('.pf-memsplit-proc-opt', [
    m('.pf-memsplit-proc-opt__main', [
      m('span.pf-memsplit-proc-opt__name', p.procName),
      m('span.pf-memsplit-proc-opt__pid', `PID ${p.pid}`),
    ]),
    tags.length > 0 && m('.pf-memsplit-proc-opt__tags', tags),
  ]);
}
