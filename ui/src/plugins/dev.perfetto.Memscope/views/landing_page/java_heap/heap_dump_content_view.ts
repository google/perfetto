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

import './styles.scss';
import m from 'mithril';
import {assertUnreachable} from '../../../../../base/assert';
import {AsyncMemo} from '../../../../../base/async_memo';
import {classNames} from '../../../../../base/classnames';
import type {Storage, Trace} from '../../../../../public/trace';
import {Spinner} from '../../../../../widgets/spinner';
import {SplitPanel} from '../../../../../widgets/split_panel';
import {Tabs, type TabsTab} from '../../../../../widgets/tabs';
import type {TreeExplorerDisplayMode} from '../../../../../widgets/tree_explorer';
import {
  clearMemoryFilters,
  type FlamegraphNavMode,
  type JavaHeapView,
  memoryHref,
  type MemoryTab,
  memoryTabEquals,
  memoryTabKey,
  type MemoryView,
  type MemscopeState,
  navigateMemory,
  tabForMemoryView,
  viewForMemoryTab,
  withAddedTab,
} from '../memory_route';
import {fmtHex} from './format';
import * as queries from './queries';
import type {HeapDump} from './types';
import {AllObjectsView} from './views/all_objects_view';
import {ArraysView} from './views/arrays_view';
import {BitmapGalleryView} from './views/bitmap_gallery_view';
import {CallstackView} from './views/callstack_view';
import {ClassesView} from './views/classes_view';
import {DominatorsView} from './views/dominators_view';
import {FlamegraphObjectsView} from './views/flamegraph_objects_view';
import {
  FlamegraphView,
  METRIC_DOMINATED_OBJECT_SIZE,
  METRIC_OBJECT_SIZE,
} from './views/flamegraph_view';
import {ObjectView} from './views/object_view';
import {OverviewView} from './views/overview_view';
import {StringsView} from './views/strings_view';

export type PrimaryJavaHeapView = Exclude<
  JavaHeapView,
  {readonly kind: 'java-object'} | {readonly kind: 'java-flamegraph-objects'}
>;

export type InspectionJavaHeapView = Extract<
  JavaHeapView,
  {readonly kind: 'java-object'} | {readonly kind: 'java-flamegraph-objects'}
>;

export function isInspectionJavaView(
  view: JavaHeapView,
): view is InspectionJavaHeapView {
  return view.kind === 'java-object' || view.kind === 'java-flamegraph-objects';
}

export interface HeapDumpContentViewAttrs {
  readonly trace: Trace;
  readonly storage: Storage<MemscopeState>;
  readonly upid: number;
  readonly activeDump: HeapDump | undefined;
  readonly hasFieldValues: boolean;
  readonly view: JavaHeapView;
  readonly primaryView: PrimaryJavaHeapView;
  readonly splitInspector: boolean;
}

function resolveInspectorTabKey(
  displayTabs: ReadonlyArray<MemoryTab>,
  view: JavaHeapView,
): string | undefined {
  const viewTab = tabForMemoryView(view);
  if (viewTab !== undefined) {
    return memoryTabKey(viewTab);
  }
  if (view.kind === 'java-flamegraph-objects') {
    for (let i = displayTabs.length - 1; i >= 0; i--) {
      const tab = displayTabs[i];
      if (tab !== undefined && tab.kind === 'flamegraph') {
        return memoryTabKey(tab);
      }
    }
  }
  return undefined;
}

function buildPrimaryTabs(opts: {
  readonly trace: Trace;
  readonly storage: Storage<MemscopeState>;
  readonly upid: number;
  readonly activeDump: HeapDump;
  readonly hasFieldValues: boolean;
  readonly view: JavaHeapView;
  readonly primaryView: PrimaryJavaHeapView;
  readonly flamegraphMode: FlamegraphNavMode;
  readonly onFlamegraphModeChange: (mode: TreeExplorerDisplayMode) => void;
  readonly classesRootFilter: string | undefined;
  readonly objectsClassFilter: string | undefined;
  readonly potentiallyMergedClasses: ReadonlySet<string>;
}): TabsTab[] {
  const {
    trace,
    storage,
    upid,
    activeDump,
    hasFieldValues,
    view,
    primaryView,
    flamegraphMode,
    onFlamegraphModeChange,
    classesRootFilter,
    objectsClassFilter,
    potentiallyMergedClasses,
  } = opts;

  const engine = trace.engine;
  const state = storage.get();
  const hrefFor = (target: MemoryView) => memoryHref(upid, target);
  const clearNavParams = (...keys: string[]) => {
    if (!isInspectionJavaView(view)) {
      clearMemoryFilters(trace, upid, view, keys);
    }
  };

  const tabs: TabsTab[] = [
    {
      key: 'java-flamegraph',
      title: 'Flamegraph',
      content: m(FlamegraphView, {
        trace,
        upid: activeDump.upid,
        ts: activeDump.ts,
        state: state.flamegraphPanelState,
        onStateChange: (next) =>
          storage.set({...storage.get(), flamegraphPanelState: next}),
        displayMode: flamegraphMode,
        hideDisplayModeTabs: false,
        onDisplayModeChange: onFlamegraphModeChange,
        onShowObjects: (pathHashes, isDominator) => {
          const tab: MemoryTab = {kind: 'flamegraph', pathHashes, isDominator};
          storage.set(withAddedTab(storage.get(), tab));
          navigateMemory(trace, upid, viewForMemoryTab(tab));
        },
      }),
    },
    {
      key: 'java-classes',
      title: 'Classes',
      content: m(ClassesView, {
        engine,
        activeDump,
        hrefFor,
        potentiallyMergedClasses,
        rootClassFilter: classesRootFilter,
        onRootClassFilterChange: (rootClass) =>
          navigateMemory(
            trace,
            upid,
            rootClass !== undefined
              ? {kind: 'java-classes', rootClass}
              : {kind: 'java-classes'},
            {replace: true},
          ),
      }),
    },
    {
      key: 'java-objects',
      title: 'Objects',
      content: m(AllObjectsView, {
        engine,
        activeDump,
        hrefFor,
        potentiallyMergedClasses,
        classFilter: objectsClassFilter,
        onClassFilterChange: (cls) =>
          navigateMemory(
            trace,
            upid,
            cls !== undefined
              ? {kind: 'java-objects', cls}
              : {kind: 'java-objects'},
            {replace: true},
          ),
      }),
    },
    {
      key: 'java-dominators',
      title: 'Dominators',
      content: m(DominatorsView, {
        engine,
        activeDump,
        hrefFor,
        potentiallyMergedClasses,
      }),
    },
    {
      key: 'java-bitmaps',
      title: 'Bitmaps',
      content: m(BitmapGalleryView, {
        engine,
        activeDump,
        hrefFor,
        clearNavParams,
        hasFieldValues,
        filterKey:
          primaryView.kind === 'java-bitmaps'
            ? primaryView.filterKey
            : undefined,
        filterDimensions:
          primaryView.kind === 'java-bitmaps'
            ? primaryView.dimensions
            : undefined,
      }),
    },
    {
      key: 'java-strings',
      title: 'Strings',
      content: m(StringsView, {
        engine,
        activeDump,
        hrefFor,
        clearNavParams,
        queryFilter:
          primaryView.kind === 'java-strings' ? primaryView.q : undefined,
        hasFieldValues,
      }),
    },
    {
      key: 'java-arrays',
      title: 'Arrays',
      content: m(ArraysView, {
        engine,
        activeDump,
        hrefFor,
        clearNavParams,
        arrayHashFilter:
          primaryView.kind === 'java-arrays'
            ? primaryView.arrayHash
            : undefined,
        hasFieldValues,
      }),
    },
    {
      key: 'java-callstack',
      title: 'Callstack',
      content: m(CallstackView, {
        trace,
        dump: activeDump,
        state: state.callstackPanelState,
        onStateChange: (next) =>
          storage.set({...storage.get(), callstackPanelState: next}),
      }),
    },
    ...(hasFieldValues
      ? [
          {
            key: 'java-duplicates',
            title: 'Duplicates',
            content: m(OverviewView, {
              engine,
              activeDump,
              hasFieldValues,
              hrefFor,
            }),
          },
        ]
      : []),
  ];

  // Lazy: a view only mounts (and runs its queries) once first visited, and
  // stays alive in the DOM behind Tabs' Gate when switching to another view.
  return tabs.map((t) => ({...t, lazy: true}));
}

function buildInspectorTabs(opts: {
  readonly trace: Trace;
  readonly storage: Storage<MemscopeState>;
  readonly upid: number;
  readonly activeDump: HeapDump;
  readonly displayTabs: ReadonlyArray<MemoryTab>;
  readonly potentiallyMergedClasses: ReadonlySet<string>;
}): TabsTab[] {
  const {
    trace,
    storage,
    upid,
    activeDump,
    displayTabs,
    potentiallyMergedClasses,
  } = opts;
  const engine = trace.engine;
  const hrefFor = (target: MemoryView) => memoryHref(upid, target);
  const tabs: TabsTab[] = [];

  for (const tab of displayTabs) {
    const key = memoryTabKey(tab);
    switch (tab.kind) {
      case 'flamegraph':
        tabs.push({
          key,
          title: 'Flamegraph objects',
          closeButton: true,
          lazy: true,
          content: m(FlamegraphObjectsView, {
            engine,
            hrefFor,
            potentiallyMergedClasses,
            pathHashes: tab.pathHashes,
            isDominator: tab.isDominator,
            backToTimelineHref: '#!/viewer',
          }),
        });
        break;
      case 'instance':
        tabs.push({
          key,
          title: `Object ${fmtHex(tab.objId)}`,
          closeButton: true,
          lazy: true,
          content: m(ObjectView, {
            engine,
            activeDump,
            hrefFor,
            openFlamegraphPivotedAt: (pathHash, label, isDominator) => {
              storage.set({
                ...storage.get(),
                flamegraphPanelState: {
                  selectedMetricId: isDominator
                    ? METRIC_DOMINATED_OBJECT_SIZE
                    : METRIC_OBJECT_SIZE,
                  addedMetricIds: [],
                  displayMode: 'flamegraph',
                  filters: [],
                  view: {
                    kind: 'PIVOT',
                    pivot: `/^${pathHash}$/`,
                    displayLabel: `${label} (this instance)`,
                  },
                },
              });
              navigateMemory(trace, upid, {kind: 'java-flamegraph'});
            },
            params: {id: tab.objId},
            potentiallyMergedClasses,
          }),
        });
        break;
      default:
        assertUnreachable(tab);
    }
  }

  return tabs;
}

const NO_CLASSES: ReadonlySet<string> = new Set();

// Renders the active Java heap primary tool alongside an optional resizable
// split-pane inspector (ObjectView / FlamegraphObjectsView). Both panes stay
// mounted inside a persistent SplitPanel behind Tabs' Gate so toggling split
// view or clicking between objects never resets scroll position, filters, or
// re-runs queries.
export class HeapDumpContentView implements m.ClassComponent<HeapDumpContentViewAttrs> {
  private readonly mergedClassesMemo = new AsyncMemo<ReadonlySet<string>>();
  private lastClassesRootFilter?: string;
  private lastObjectsClassFilter?: string;
  private lastFlamegraphMode: FlamegraphNavMode = 'flamegraph';
  private lastPropFlamegraphMode?: FlamegraphNavMode;
  private lastInspectorKey?: string;

  onremove() {
    this.mergedClassesMemo.dispose();
  }

  view({attrs}: m.Vnode<HeapDumpContentViewAttrs>) {
    const {
      trace,
      storage,
      upid,
      activeDump,
      hasFieldValues,
      view,
      primaryView,
      splitInspector,
    } = attrs;
    if (activeDump === undefined) {
      return m('.pf-hde-loading', m(Spinner, {easing: true}));
    }

    if (primaryView.kind === 'java-classes') {
      this.lastClassesRootFilter = primaryView.rootClass;
    }
    if (primaryView.kind === 'java-objects') {
      this.lastObjectsClassFilter = primaryView.cls;
    }
    if (view.kind === 'java-flamegraph') {
      const propMode: FlamegraphNavMode = view.mode ?? 'flamegraph';
      if (propMode !== this.lastPropFlamegraphMode) {
        this.lastFlamegraphMode = propMode;
        this.lastPropFlamegraphMode = propMode;
      }
    }

    const {data: potentiallyMergedClasses} = this.mergedClassesMemo.use({
      key: {upid: activeDump.upid, ts: activeDump.ts},
      compute: () =>
        queries.getPotentiallyMergedClasses(trace.engine, activeDump),
    });

    const storedTabs = storage.get().tabs ?? [];
    const viewTab = tabForMemoryView(view);
    const displayTabs =
      viewTab !== undefined &&
      !storedTabs.some((t) => memoryTabEquals(t, viewTab))
        ? [...storedTabs, viewTab]
        : storedTabs;

    const mergedClasses = potentiallyMergedClasses ?? NO_CLASSES;
    const tabsKey = `${activeDump.upid}:${activeDump.ts}`;

    const primaryTabs = buildPrimaryTabs({
      trace,
      storage,
      upid,
      activeDump,
      hasFieldValues,
      view,
      primaryView,
      flamegraphMode: this.lastFlamegraphMode,
      onFlamegraphModeChange: (mode) => {
        this.lastFlamegraphMode = mode;
        if (view.kind === 'java-flamegraph') {
          navigateMemory(
            trace,
            upid,
            mode === 'flamegraph'
              ? {kind: 'java-flamegraph'}
              : {kind: 'java-flamegraph', mode},
          );
        }
      },
      classesRootFilter: this.lastClassesRootFilter,
      objectsClassFilter: this.lastObjectsClassFilter,
      potentiallyMergedClasses: mergedClasses,
    });

    const inspectorTabs = buildInspectorTabs({
      trace,
      storage,
      upid,
      activeDump,
      displayTabs,
      potentiallyMergedClasses: mergedClasses,
    });

    const primaryActiveKey =
      primaryView.kind === 'java-duplicates' && !hasFieldValues
        ? 'java-flamegraph'
        : primaryView.kind;

    const activeInspectorKey = resolveInspectorTabKey(displayTabs, view);
    if (activeInspectorKey !== undefined) {
      this.lastInspectorKey = activeInspectorKey;
    }
    const validLastInspectorKey =
      this.lastInspectorKey !== undefined &&
      inspectorTabs.some((t) => t.key === this.lastInspectorKey)
        ? this.lastInspectorKey
        : inspectorTabs[inspectorTabs.length - 1]?.key;
    const resolvedInspectorKey = activeInspectorKey ?? validLastInspectorKey;

    const isInspectionActive =
      isInspectionJavaView(view) && activeInspectorKey !== undefined;
    const layoutMode: 'primary-only' | 'split' | 'inspector-only' =
      !isInspectionActive
        ? 'primary-only'
        : splitInspector
          ? 'split'
          : 'inspector-only';

    return m(
      '.pf-hde-page.pf-hde-page--embedded.pf-hde-page--frameless',
      m(
        'main.pf-hde-page__tabs',
        m(SplitPanel, {
          key: tabsKey,
          direction: 'horizontal',
          initialSplit: {percent: 55},
          minSize: 320,
          className: classNames(
            'pf-hde-split',
            layoutMode === 'primary-only' && 'pf-hde-split--primary-only',
            layoutMode === 'inspector-only' && 'pf-hde-split--inspector-only',
            layoutMode === 'split' && 'pf-hde-split--split',
          ),
          firstPanel: m(
            '.pf-hde-split__pane.pf-hde-split__pane--primary',
            m(Tabs, {
              key: `primary-${tabsKey}`,
              tabs: primaryTabs,
              activeTabKey: primaryActiveKey,
              hideTabBar: true,
            }),
          ),
          secondPanel: m(
            '.pf-hde-split__pane.pf-hde-split__pane--inspector',
            inspectorTabs.length > 0 &&
              m(Tabs, {
                key: `inspector-${tabsKey}`,
                tabs: inspectorTabs,
                activeTabKey: resolvedInspectorKey,
                hideTabBar: true,
              }),
          ),
        }),
      ),
    );
  }
}
