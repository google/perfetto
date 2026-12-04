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
import type {Storage, Trace} from '../../../../../public/trace';
import {Spinner} from '../../../../../widgets/spinner';
import {Tabs, type TabsTab} from '../../../../../widgets/tabs';
import {
  clearMemoryFilters,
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

export interface HeapDumpContentViewAttrs {
  readonly trace: Trace;
  readonly storage: Storage<MemscopeState>;
  readonly upid: number;
  readonly activeDump: HeapDump | undefined;
  readonly hasFieldValues: boolean;
  readonly view: JavaHeapView;
}

function activeTabKey(
  displayTabs: ReadonlyArray<MemoryTab>,
  view: JavaHeapView,
  hasDuplicatesTab: boolean,
): string {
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
    return 'java-flamegraph';
  }
  if (view.kind === 'java-duplicates' && !hasDuplicatesTab) {
    return 'java-flamegraph';
  }
  return view.kind;
}

function buildTabs(
  trace: Trace,
  storage: Storage<MemscopeState>,
  upid: number,
  activeDump: HeapDump,
  hasFieldValues: boolean,
  view: JavaHeapView,
  classesRootFilter: string | undefined,
  objectsClassFilter: string | undefined,
  displayTabs: ReadonlyArray<MemoryTab>,
  potentiallyMergedClasses: ReadonlySet<string>,
): TabsTab[] {
  const engine = trace.engine;
  const state = storage.get();
  const hrefFor = (target: MemoryView) => memoryHref(upid, target);
  const clearNavParams = (...keys: string[]) =>
    clearMemoryFilters(trace, upid, view, keys);

  const tabs: TabsTab[] = [
    {
      key: 'java-flamegraph',
      title: 'Flamegraph',
      content: m(FlamegraphView, {
        trace,
        upid: activeDump.upid,
        ts: activeDump.ts,
        state: state.flamegraphPanelState,
        onStateChange: (next) => {
          storage.set({...storage.get(), flamegraphPanelState: next});
          if (view.kind === 'java-flamegraph') {
            const currentMode = view.mode ?? 'flamegraph';
            if (next.displayMode !== currentMode) {
              navigateMemory(
                trace,
                upid,
                next.displayMode === 'flamegraph'
                  ? {kind: 'java-flamegraph'}
                  : {kind: 'java-flamegraph', mode: next.displayMode},
                {replace: true},
              );
            }
          }
        },
        displayMode:
          view.kind === 'java-flamegraph'
            ? (view.mode ?? 'flamegraph')
            : undefined,
        hideDisplayModeTabs: false,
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
        filterKey: view.kind === 'java-bitmaps' ? view.filterKey : undefined,
        filterDimensions:
          view.kind === 'java-bitmaps' ? view.dimensions : undefined,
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
        queryFilter: view.kind === 'java-strings' ? view.q : undefined,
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
          view.kind === 'java-arrays' ? view.arrayHash : undefined,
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

  for (const tab of displayTabs) {
    const key = memoryTabKey(tab);
    switch (tab.kind) {
      case 'flamegraph':
        tabs.push({
          key,
          title: 'Flamegraph objects',
          closeButton: true,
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

  // Lazy: a view only mounts (and runs its queries) once first visited, and
  // stays alive in the DOM behind Tabs' Gate when switching to another view.
  return tabs.map((t) => ({...t, lazy: true}));
}

const NO_CLASSES: ReadonlySet<string> = new Set();

// Renders the active Java heap inspection view full-height with lazy mounting
// and Gate-based state preservation across view switches. Navigation is driven
// externally by MemoryOverviewPage's horizontal ribbon and the URL hash.
export class HeapDumpContentView implements m.ClassComponent<HeapDumpContentViewAttrs> {
  private readonly mergedClassesMemo = new AsyncMemo<ReadonlySet<string>>();
  private lastClassesRootFilter?: string;
  private lastObjectsClassFilter?: string;

  onremove() {
    this.mergedClassesMemo.dispose();
  }

  view({attrs}: m.Vnode<HeapDumpContentViewAttrs>) {
    const {trace, storage, upid, activeDump, hasFieldValues, view} = attrs;
    if (activeDump === undefined) {
      return m('.pf-hde-loading', m(Spinner, {easing: true}));
    }

    if (view.kind === 'java-classes') {
      this.lastClassesRootFilter = view.rootClass;
    }
    if (view.kind === 'java-objects') {
      this.lastObjectsClassFilter = view.cls;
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

    const tabsKey = `${activeDump.upid}:${activeDump.ts}`;
    const tabs = buildTabs(
      trace,
      storage,
      upid,
      activeDump,
      hasFieldValues,
      view,
      this.lastClassesRootFilter,
      this.lastObjectsClassFilter,
      displayTabs,
      potentiallyMergedClasses ?? NO_CLASSES,
    );
    const activeKey = activeTabKey(displayTabs, view, hasFieldValues);

    return m(
      '.pf-hde-page.pf-hde-page--embedded.pf-hde-page--frameless',
      m(
        'main',
        {class: 'pf-hde-page__tabs'},
        m(Tabs, {
          key: tabsKey,
          tabs,
          activeTabKey: activeKey,
          hideTabBar: true,
        }),
      ),
    );
  }
}
