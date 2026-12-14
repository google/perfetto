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
import {classNames} from '../../../../base/classnames';
import {Icons} from '../../../../base/semantic_icons';
import {Time} from '../../../../base/time';
import {formatDuration} from '../../../../components/time_utils';
import type {Setting} from '../../../../public/settings';
import type {Trace} from '../../../../public/trace';
import {Anchor} from '../../../../widgets/anchor';
import {Button, ButtonVariant} from '../../../../widgets/button';
import {Callout} from '../../../../widgets/callout';
import {Intent} from '../../../../widgets/common';
import {EmptyState} from '../../../../widgets/empty_state';
import {Icon} from '../../../../widgets/icon';
import {MenuItem, PopupMenu} from '../../../../widgets/menu';
import {PopupPosition} from '../../../../widgets/popup';
import {
  Router,
  type RouteHandler,
  type RouterContext,
  type Routes,
} from '../../../../widgets/router';
import {Tooltip} from '../../../../widgets/tooltip';
import type {TreeExplorerDisplayMode} from '../../../../widgets/tree_explorer';
import '../../components/page.scss';
import './memory_overview_page.scss';
import {SubPage} from '../../components/page';
import {fmtHex} from '../../heap_dump_explorer/format';
import {createHeapViews} from '../../heap_dump_explorer/heap_dump_page';
import {
  normalizePathHashes,
  parseDominatorFlag,
  parseHexOrDecId,
} from '../../heap_dump_explorer/nav_state';
import type {
  FlamegraphTabView,
  HeapDumpExplorerSession,
} from '../../heap_dump_explorer/session';
import {MemoryOverviewHeader} from './memory_overview_header';
import {
  DEFAULT_PAGE_CALLOUT_PARAM,
  extractHeapDynamicTab,
  extractViewSubpage,
  isJavaRoute,
  javaFlamegraphObjectsViewPath,
  javaObjectViewPath,
  matchMemoryOverviewSubpage,
  MEMORY_OVERVIEW_PARAMS_DELIMITER,
  MEMORY_VIEW_ROUTES,
  memoryOverviewHref,
  type NativeViewPath,
  parseLeadingSnap,
  retargetSubpageForSnapshot,
  type SmapsViewPath,
} from './memory_overview_route';
import {ProcessMemDetails} from './proc_mem_overview';
import {
  pickBestProc,
  type ProcMemStat,
  type ProcWithMem,
} from './proc_mem_stats';
import type {MemSelection} from './selection';
import {SmapsDataCache, SmapsDetail, type SmapsGroup} from './smaps_detail';
import type {
  SnapshotCluster,
  SnapshotClusterStore,
  SnapshotSelection,
} from './snapshot_clusters';
import {
  NativeFlamegraphView,
  NativeHeapState,
} from './summary/native_flamegraph';

export interface MemoryOverviewPageAttrs {
  readonly trace: Trace;
  readonly procs: ProcWithMem;
  readonly upid: number | undefined;
  readonly subpage: string;
  readonly clusters: SnapshotClusterStore;
  readonly hdeSession: HeapDumpExplorerSession;
  readonly openByDefault: Setting<boolean>;
  readonly defaultFlamegraph: Setting<boolean>;
  readonly onUpidChange: (upid: number) => void;
}

interface StaticMappingsTreeItem {
  readonly viewPattern: string;
  readonly viewPath?: SmapsViewPath;
  readonly label: string;
  readonly icon: string;
}

const MAPPINGS_TREE_ITEMS: ReadonlyArray<StaticMappingsTreeItem> = [
  {
    viewPattern: MEMORY_VIEW_ROUTES.smaps,
    label: 'All',
    icon: 'table_rows',
  },
  {
    viewPattern: MEMORY_VIEW_ROUTES.smapsFiles,
    viewPath: 'files',
    label: 'Files',
    icon: 'folder',
  },
  {
    viewPattern: MEMORY_VIEW_ROUTES.smapsAnon,
    viewPath: 'anon',
    label: 'Anon',
    icon: 'memory',
  },
  {
    viewPattern: MEMORY_VIEW_ROUTES.smapsGraphics,
    viewPath: 'graphics',
    label: 'Graphics/Shared',
    icon: 'layers',
  },
];

interface StaticJavaTreeItem {
  readonly viewPattern: string;
  readonly viewPath: string;
  readonly label: string;
  readonly icon: string;
}

const JAVA_TREE_ITEMS: ReadonlyArray<StaticJavaTreeItem> = [
  {
    viewPattern: MEMORY_VIEW_ROUTES.javaOverview,
    viewPath: 'overview',
    label: 'Overview',
    icon: 'donut_large',
  },
  {
    viewPattern: MEMORY_VIEW_ROUTES.javaFlamegraph,
    viewPath: 'flamegraph',
    label: 'Flamegraph',
    icon: 'local_fire_department',
  },
  {
    viewPattern: MEMORY_VIEW_ROUTES.javaClasses,
    viewPath: 'classes',
    label: 'Classes',
    icon: 'category',
  },
  {
    viewPattern: MEMORY_VIEW_ROUTES.javaObjects,
    viewPath: 'objects',
    label: 'Objects',
    icon: 'data_object',
  },
  {
    viewPattern: MEMORY_VIEW_ROUTES.javaDominators,
    viewPath: 'dominators',
    label: 'Dominators',
    icon: 'account_tree',
  },
  {
    viewPattern: MEMORY_VIEW_ROUTES.javaBitmaps,
    viewPath: 'bitmaps',
    label: 'Bitmaps',
    icon: 'photo_library',
  },
  {
    viewPattern: MEMORY_VIEW_ROUTES.javaStrings,
    viewPath: 'strings',
    label: 'Strings',
    icon: 'text_fields',
  },
  {
    viewPattern: MEMORY_VIEW_ROUTES.javaArrays,
    viewPath: 'arrays',
    label: 'Arrays',
    icon: 'view_array',
  },
  {
    viewPattern: MEMORY_VIEW_ROUTES.javaCallstack,
    viewPath: 'callstack',
    label: 'OOM Callstack',
    icon: 'format_list_numbered',
  },
];

interface StaticNativeTreeItem {
  readonly viewPattern: string;
  readonly viewPath: NativeViewPath;
  readonly label: string;
  readonly icon: string;
  readonly displayMode: TreeExplorerDisplayMode;
}

const NATIVE_TREE_ITEMS: ReadonlyArray<StaticNativeTreeItem> = [
  {
    viewPattern: MEMORY_VIEW_ROUTES.nativeFlamegraph,
    viewPath: 'flamegraph',
    label: 'Flamegraph',
    icon: 'local_fire_department',
    displayMode: 'flamegraph',
  },
  {
    viewPattern: MEMORY_VIEW_ROUTES.nativeTree,
    viewPath: 'tree',
    label: 'Allocation Tree',
    icon: 'account_tree',
    displayMode: 'tree',
  },
  {
    viewPattern: MEMORY_VIEW_ROUTES.nativeAllocators,
    viewPath: 'allocators',
    label: 'Top Allocators',
    icon: 'leaderboard',
    displayMode: 'flat',
  },
];

export class MemoryOverviewPage implements m.ClassComponent<MemoryOverviewPageAttrs> {
  private mappingsExpanded = true;
  private javaExpanded = true;
  private nativeExpanded = true;
  private readonly smapsDataCache = new SmapsDataCache();
  private readonly nativeState = new NativeHeapState();

  onremove() {
    this.smapsDataCache.dispose();
    this.nativeState.dispose();
  }

  view({attrs}: m.CVnode<MemoryOverviewPageAttrs>) {
    const {
      trace,
      procs,
      upid,
      subpage,
      clusters,
      hdeSession,
      openByDefault,
      defaultFlamegraph,
      onUpidChange,
    } = attrs;

    if (procs.length === 0) {
      return m(
        '.pf-memscope-page.pf-memscope-workspace-page',
        m(EmptyState, 'No processes with memory in this trace'),
      );
    }

    const selectedProc =
      upid !== undefined ? procs.find((p) => p.upid === upid) : undefined;
    const procClusters =
      selectedProc !== undefined
        ? clusters.clustersForUpid(selectedProc.upid)
        : [];
    const routeMatch = matchMemoryOverviewSubpage(subpage);
    const snapSelection = parseLeadingSnap(subpage);
    const resolved =
      selectedProc !== undefined
        ? clusters.resolve(selectedProc.upid, snapSelection)
        : undefined;

    const hrefForSnapshot =
      selectedProc !== undefined
        ? (nextSnap: SnapshotSelection, preserveDynamicTab: boolean): string =>
            memoryOverviewHref.subpage(
              retargetSubpageForSnapshot({
                match: routeMatch,
                upid: selectedProc.upid,
                nextSnap,
                preserveDynamicTab,
                defaultHeapView: hdeSession.defaultView,
              }),
            )
        : undefined;

    const header = m(MemoryOverviewHeader, {
      key: 'header',
      procs,
      selectedUpid: selectedProc?.upid,
      onUpidChange,
      clusters: procClusters,
      activeCluster: resolved?.active,
      baseCluster: resolved?.base,
      formatTimestamp: (ts) =>
        formatDuration(trace, Time.diff(ts, trace.traceInfo.start)),
      hrefForSnapshot,
      onSnapshotSelect:
        hrefForSnapshot !== undefined
          ? (nextSnap, preserveDynamicTab) =>
              trace.navigate(hrefForSnapshot(nextSnap, preserveDynamicTab))
          : undefined,
    });

    const renderNotFound = () =>
      this.renderNotFoundPage({
        trace,
        procs,
        selectedProc,
        clusters,
        hdeSession,
      });

    if (
      upid === undefined ||
      selectedProc === undefined ||
      resolved === undefined
    ) {
      return m('.pf-memscope-page.pf-memscope-workspace-page', [
        header,
        renderNotFound(),
      ]);
    }

    const {selection, active: activeCluster, base: baseCluster} = resolved;
    const activeDump = activeCluster.javaDump;

    // Include any directly-opened dynamic tab in the tab list on frame 1
    // (before hashchange syncs session state) so both the sidebar and Router's
    // literal dynamic routes see the exact same open tabs.
    const dynamicTab =
      activeDump !== undefined &&
      routeMatch !== undefined &&
      isJavaRoute(routeMatch.pattern)
        ? extractHeapDynamicTab(routeMatch)
        : undefined;

    const storedFgTabs =
      activeDump !== undefined
        ? hdeSession.flamegraphTabsForDump(upid, activeDump.ts)
        : [];
    const flamegraphTabs: ReadonlyArray<FlamegraphTabView> =
      dynamicTab?.kind === 'flamegraph-objects' &&
      !storedFgTabs.some(
        (t) =>
          t.pathHashes === dynamicTab.pathHashes &&
          t.isDominator === dynamicTab.isDominator,
      )
        ? [
            ...storedFgTabs,
            {
              pathHashes: dynamicTab.pathHashes,
              isDominator: dynamicTab.isDominator,
              count: null,
            },
          ]
        : storedFgTabs;

    const storedInstTabs =
      activeDump !== undefined
        ? hdeSession.instanceTabsForDump(upid, activeDump.ts)
        : [];
    const instanceTabs =
      dynamicTab?.kind === 'object' &&
      !storedInstTabs.some((t) => t.objId === dynamicTab.id)
        ? [
            ...storedInstTabs,
            {objId: dynamicTab.id, label: `Object ${fmtHex(dynamicTab.id)}`},
          ]
        : storedInstTabs;

    const onSelectTimeRange = (sel: MemSelection) => {
      const targetCluster = clusters.nearestClusterForTs(upid, sel.sel);
      if (targetCluster === undefined) return;
      const baseTarget =
        sel.base !== undefined
          ? clusters.nearestClusterForTs(upid, sel.base)
          : undefined;
      const nextSnap: SnapshotSelection =
        baseTarget !== undefined && baseTarget.id !== targetCluster.id
          ? {id: targetCluster.id, baseId: baseTarget.id}
          : {id: targetCluster.id};
      trace.navigate(memoryOverviewHref.summary(upid, nextSnap));
    };

    let flamegraphHref: string | undefined;
    if (activeDump !== undefined) {
      flamegraphHref = memoryOverviewHref.javaView(
        upid,
        selection,
        'flamegraph',
      );
    } else {
      const firstDump = hdeSession.dumps[0];
      const firstCluster =
        firstDump !== undefined
          ? clusters.clusterForJavaDump(firstDump.upid, firstDump.ts)
          : undefined;
      if (firstDump !== undefined && firstCluster !== undefined) {
        flamegraphHref = memoryOverviewHref.javaView(
          firstDump.upid,
          {id: firstCluster.id},
          'flamegraph',
        );
      }
    }

    const renderSummaryRoute: RouteHandler = (ctx) =>
      m(
        'main.pf-memscope-main.pf-memscope-main--scroll',
        m('.pf-memscope-page__content', [
          ctx.query[DEFAULT_PAGE_CALLOUT_PARAM] === '1' &&
            this.renderDefaultPageCallout({
              message:
                'This page is now the default for traces with smaps ' +
                'snapshots or multiple heap dumps.',
              openByDefault,
              defaultFlamegraph,
              flamegraphHref,
            }),
          m(ProcessMemDetails, {
            trace,
            upid,
            snapSelection: selection,
            activeCluster,
            baseCluster,
            hasFieldValues: hdeSession.hasFieldValues,
            onSelectTimeRange,
          }),
        ]),
      );

    const renderMappingsRoute =
      (groupFilter?: SmapsGroup): RouteHandler =>
      () =>
        m(
          'main.pf-memscope-main.pf-memscope-main--scroll',
          m(
            '.pf-memscope-page__content',
            m(
              SubPage,
              activeCluster.smapsTs === undefined
                ? m(EmptyState, {
                    icon: 'table_rows',
                    title: 'No smaps snapshots for this process',
                  })
                : m(SmapsDetail, {
                    trace,
                    upid,
                    activeCluster,
                    baseCluster,
                    groupFilter,
                    dataCache: this.smapsDataCache,
                  }),
            ),
          ),
        );

    const heapViews = createHeapViews({
      session: hdeSession,
      upid,
      snapSelection: selection,
      activeCluster,
      baseCluster,
      overviewCallout: this.renderDefaultPageCallout({
        message:
          'This page is now the default for single Java heap dump traces.',
        openByDefault,
        defaultFlamegraph,
        flamegraphHref,
      }),
      wrap: (content) =>
        m('main.pf-memscope-main.pf-memscope-main--fill', content),
    });

    // Concrete routes for currently open dynamic tabs so closing a tab removes
    // its pattern and Router automatically evicts its cached Gate.
    const openDynamicRoutes: Record<string, RouteHandler> = {};
    if (activeDump !== undefined) {
      for (const fg of flamegraphTabs) {
        openDynamicRoutes[
          javaFlamegraphObjectsViewPath(fg.pathHashes, fg.isDominator)
        ] = heapViews.flamegraphObjectsFor(fg.pathHashes, fg.isDominator);
      }
      for (const obj of instanceTabs) {
        openDynamicRoutes[javaObjectViewPath(obj.objId)] = heapViews.objectFor(
          obj.objId,
        );
      }
    }

    const renderNativeRoute =
      (displayMode: TreeExplorerDisplayMode): RouteHandler =>
      () =>
        m(
          'main.pf-memscope-main.pf-memscope-main--fill',
          m(NativeFlamegraphView, {
            trace,
            upid,
            selTs: activeCluster.ts,
            baseTs: baseCluster?.ts,
            displayMode,
            nativeState: this.nativeState,
          }),
        );

    const routes: Routes = {
      [MEMORY_VIEW_ROUTES.summary]: renderSummaryRoute,
      [MEMORY_VIEW_ROUTES.smaps]: renderMappingsRoute(),
      [MEMORY_VIEW_ROUTES.smapsFiles]: renderMappingsRoute('file'),
      [MEMORY_VIEW_ROUTES.smapsAnon]: renderMappingsRoute('anon'),
      [MEMORY_VIEW_ROUTES.smapsGraphics]: renderMappingsRoute('gfx'),
      [MEMORY_VIEW_ROUTES.javaOverview]: heapViews.overview,
      [MEMORY_VIEW_ROUTES.javaFlamegraph]: heapViews.flamegraph,
      [MEMORY_VIEW_ROUTES.javaClasses]: heapViews.classes,
      [MEMORY_VIEW_ROUTES.javaObjects]: heapViews.objects,
      [MEMORY_VIEW_ROUTES.javaDominators]: heapViews.dominators,
      [MEMORY_VIEW_ROUTES.javaBitmaps]: heapViews.bitmaps,
      [MEMORY_VIEW_ROUTES.javaStrings]: heapViews.strings,
      [MEMORY_VIEW_ROUTES.javaArrays]: heapViews.arrays,
      [MEMORY_VIEW_ROUTES.javaCallstack]: heapViews.callstack,
      ...openDynamicRoutes,
      [MEMORY_VIEW_ROUTES.javaFlamegraphObjects]: heapViews.flamegraphObjects,
      [MEMORY_VIEW_ROUTES.javaObject]: heapViews.object,
      [MEMORY_VIEW_ROUTES.nativeFlamegraph]: renderNativeRoute('flamegraph'),
      [MEMORY_VIEW_ROUTES.nativeTree]: renderNativeRoute('tree'),
      [MEMORY_VIEW_ROUTES.nativeAllocators]: renderNativeRoute('flat'),
    };

    const layout = (ctx: RouterContext, outlet: m.Children): m.Children =>
      m('.pf-memscope-workspace', [
        this.renderSidebar({
          upid,
          selection,
          activeDumpTs: activeDump?.ts,
          ctx,
          hdeSession,
          flamegraphTabs,
          instanceTabs,
          smapsAvailable: activeCluster.smapsTs !== undefined,
          dumpsAvailable: activeDump !== undefined,
          nativeAvailable: selectedProc.nativeDumps > 0,
        }),
        outlet,
      ]);

    return m('.pf-memscope-page.pf-memscope-workspace-page', [
      header,
      m(Router, {
        key: `router-${upid}`,
        path: extractViewSubpage(subpage),
        paramsDelimiter: MEMORY_OVERVIEW_PARAMS_DELIMITER,
        cached: true,
        routes,
        layout,
        fallback: renderNotFound,
      }),
    ]);
  }

  private renderNotFoundPage(opts: {
    readonly trace: Trace;
    readonly procs: ProcWithMem;
    readonly selectedProc: ProcMemStat | undefined;
    readonly clusters: SnapshotClusterStore;
    readonly hdeSession: HeapDumpExplorerSession;
  }): m.Children {
    const {trace, procs, selectedProc, clusters, hdeSession} = opts;
    const targetProc =
      selectedProc !== undefined &&
      clusters.defaultSelectionForUpid(selectedProc.upid) !== undefined
        ? selectedProc
        : pickBestProc(procs);
    const targetSnap =
      targetProc !== undefined
        ? clusters.defaultSelectionForUpid(targetProc.upid)
        : undefined;
    const homeHref =
      targetProc !== undefined && targetSnap !== undefined
        ? targetProc.smapsSnapshots === 0 && targetProc.heapDumps === 1
          ? memoryOverviewHref.javaView(
              targetProc.upid,
              targetSnap,
              hdeSession.defaultView,
            )
          : memoryOverviewHref.summary(targetProc.upid, targetSnap)
        : undefined;

    return m(
      'main.pf-memscope-main.pf-memscope-main--fill',
      {key: 'not-found'},
      m(
        EmptyState,
        {
          icon: 'search_off',
          title: 'Page not found',
          fillHeight: true,
          className: 'pf-memscope-not-found',
        },
        m(
          'p.pf-memscope-not-found__desc',
          'The requested page cannot be found.',
        ),
        homeHref !== undefined &&
          m(Button, {
            label: 'Back to Memory Explorer',
            icon: 'undo',
            variant: ButtonVariant.Filled,
            intent: Intent.Primary,
            onclick: () => trace.navigate(homeHref),
          }),
      ),
    );
  }

  private renderDefaultPageCallout(opts: {
    readonly message: string;
    readonly openByDefault: Setting<boolean>;
    readonly defaultFlamegraph: Setting<boolean>;
    readonly flamegraphHref: string | undefined;
  }): m.Children {
    const {message, openByDefault, defaultFlamegraph, flamegraphHref} = opts;
    const selectedDefault: 'memory' | 'flamegraph' | 'timeline' =
      !openByDefault.get()
        ? 'timeline'
        : defaultFlamegraph.get() && flamegraphHref !== undefined
          ? 'flamegraph'
          : 'memory';

    return m(
      Callout,
      {
        className: 'pf-memscope-default-page-callout',
        icon: 'info',
        intent: Intent.Primary,
      },
      m('.pf-memscope-default-page-callout__body', [
        m('span.pf-memscope-default-page-callout__message', message),
        m('.pf-memscope-default-page-callout__actions', [
          flamegraphHref !== undefined &&
            m(
              Anchor,
              {
                href: flamegraphHref,
                startIcon: 'local_fire_department',
              },
              'Open Flamegraph',
            ),
          m(
            Anchor,
            {
              href: '#!/viewer',
              startIcon: 'arrow_back',
            },
            'Back to Timeline',
          ),
          m(
            PopupMenu,
            {
              trigger: m(Button, {
                label: 'Default Page',
                rightIcon: 'keyboard_arrow_down',
                variant: ButtonVariant.Filled,
              }),
              position: PopupPosition.BottomEnd,
            },
            [
              m(MenuItem, {
                label: 'Memory Explorer',
                icon:
                  selectedDefault === 'memory'
                    ? Icons.RadioChecked
                    : Icons.RadioUnchecked,
                onclick: () => {
                  openByDefault.set(true);
                  defaultFlamegraph.set(false);
                },
              }),
              flamegraphHref !== undefined &&
                m(MenuItem, {
                  label: 'Flamegraph',
                  icon:
                    selectedDefault === 'flamegraph'
                      ? Icons.RadioChecked
                      : Icons.RadioUnchecked,
                  onclick: () => {
                    openByDefault.set(true);
                    defaultFlamegraph.set(true);
                  },
                }),
              m(MenuItem, {
                label: 'Timeline',
                icon:
                  selectedDefault === 'timeline'
                    ? Icons.RadioChecked
                    : Icons.RadioUnchecked,
                onclick: () => {
                  openByDefault.set(false);
                  defaultFlamegraph.set(false);
                },
              }),
            ],
          ),
        ]),
      ]),
    );
  }

  private renderSidebar(opts: {
    readonly upid: number;
    readonly selection: SnapshotSelection;
    readonly activeDumpTs: SnapshotCluster['ts'] | undefined;
    readonly ctx: RouterContext;
    readonly hdeSession: HeapDumpExplorerSession;
    readonly flamegraphTabs: ReadonlyArray<FlamegraphTabView>;
    readonly instanceTabs: ReadonlyArray<{
      readonly objId: number;
      readonly label: string;
    }>;
    readonly smapsAvailable: boolean;
    readonly dumpsAvailable: boolean;
    readonly nativeAvailable: boolean;
  }): m.Children {
    const {
      upid,
      selection,
      activeDumpTs,
      ctx,
      hdeSession,
      flamegraphTabs,
      instanceTabs,
      smapsAvailable,
      dumpsAvailable,
      nativeAvailable,
    } = opts;

    const hasDynamicTabs =
      activeDumpTs !== undefined &&
      (flamegraphTabs.length > 0 || instanceTabs.length > 0);

    const sidebarItem = (item: {
      readonly key?: string;
      readonly label: string;
      readonly tooltip?: string;
      readonly icon: string;
      readonly active: boolean;
      readonly muted?: boolean;
      readonly href: string;
      readonly onClose?: () => void;
    }) => {
      const link = m(
        'a.pf-memscope-sidebar__link',
        {
          href: item.href,
          title: item.tooltip === undefined ? item.label : undefined,
        },
        [
          m(Icon, {
            icon: item.icon,
            className: 'pf-memscope-sidebar__icon',
          }),
          m('span.pf-memscope-sidebar__label', item.label),
        ],
      );
      return m(
        'li.pf-memscope-sidebar__item',
        {
          ...(item.key !== undefined ? {key: item.key} : {}),
          className: classNames(
            item.active && 'pf-active',
            item.muted && 'pf-memscope-sidebar__item--muted',
          ),
        },
        [
          item.tooltip !== undefined
            ? m(
                Tooltip,
                {position: PopupPosition.Right, trigger: link},
                item.tooltip,
              )
            : link,
          item.onClose !== undefined &&
            m(Button, {
              className: 'pf-memscope-sidebar__close',
              icon: Icons.Close,
              title: 'Close tab',
              onclick: (e: Event) => {
                e.preventDefault();
                e.stopPropagation();
                item.onClose?.();
              },
            }),
        ],
      );
    };

    return m(
      'aside.pf-memscope-sidebar',
      {'aria-label': 'Memory navigation'},
      m('ul.pf-memscope-sidebar__list', [
        sidebarItem({
          label: 'Summary',
          icon: 'description',
          active: ctx.pattern === MEMORY_VIEW_ROUTES.summary,
          href: memoryOverviewHref.summary(upid, selection),
        }),
      ]),
      m('section.pf-memscope-sidebar__section', [
        m(
          'button.pf-memscope-sidebar__section-header',
          {
            type: 'button',
            className: classNames(
              !smapsAvailable && 'pf-memscope-sidebar__section-header--muted',
            ),
            onclick: () => {
              this.mappingsExpanded = !this.mappingsExpanded;
            },
          },
          [
            m('span', 'Memory Mappings'),
            m(Icon, {
              icon: this.mappingsExpanded ? 'expand_less' : 'expand_more',
              className: 'pf-memscope-sidebar__section-chevron',
            }),
          ],
        ),
        this.mappingsExpanded &&
          m('ul.pf-memscope-sidebar__list', [
            MAPPINGS_TREE_ITEMS.map((item) =>
              sidebarItem({
                key: item.viewPattern,
                label: item.label,
                icon: item.icon,
                active: ctx.pattern === item.viewPattern,
                muted: !smapsAvailable,
                href: memoryOverviewHref.smaps(upid, selection, item.viewPath),
              }),
            ),
          ]),
      ]),
      m('section.pf-memscope-sidebar__section', [
        m(
          'button.pf-memscope-sidebar__section-header',
          {
            type: 'button',
            className: classNames(
              !dumpsAvailable && 'pf-memscope-sidebar__section-header--muted',
            ),
            onclick: () => {
              this.javaExpanded = !this.javaExpanded;
            },
          },
          [
            m('span', 'Java Heap'),
            m(Icon, {
              icon: this.javaExpanded ? 'expand_less' : 'expand_more',
              className: 'pf-memscope-sidebar__section-chevron',
            }),
          ],
        ),
        this.javaExpanded &&
          m('ul.pf-memscope-sidebar__list', [
            JAVA_TREE_ITEMS.map((item) =>
              sidebarItem({
                key: item.viewPattern,
                label: item.label,
                icon: item.icon,
                active: ctx.pattern === item.viewPattern,
                muted: !dumpsAvailable,
                href: memoryOverviewHref.javaView(
                  upid,
                  selection,
                  item.viewPath,
                ),
              }),
            ),
            hasDynamicTabs && m('li.pf-memscope-sidebar__divider'),
            activeDumpTs !== undefined &&
              flamegraphTabs.map((fg) => {
                const label =
                  fg.count !== null
                    ? `Flamegraph objects (${fg.count.toLocaleString()})`
                    : 'Flamegraph objects';
                const routePath = javaFlamegraphObjectsViewPath(
                  fg.pathHashes,
                  fg.isDominator,
                );
                const isActive =
                  ctx.pattern === routePath ||
                  (ctx.pattern === MEMORY_VIEW_ROUTES.javaFlamegraphObjects &&
                    normalizePathHashes(ctx.params.hashes) === fg.pathHashes &&
                    parseDominatorFlag(ctx.params.dom) === fg.isDominator);
                return sidebarItem({
                  key: `fg-${fg.isDominator ? 'd' : 'n'}:${fg.pathHashes}`,
                  label,
                  tooltip: label,
                  icon: 'filter_list',
                  active: isActive,
                  href: memoryOverviewHref.javaFlamegraphObjects(
                    upid,
                    selection,
                    fg.pathHashes,
                    fg.isDominator,
                  ),
                  onClose: () =>
                    hdeSession.closeFlamegraph(
                      upid,
                      activeDumpTs,
                      selection,
                      isActive,
                      fg.pathHashes,
                      fg.isDominator,
                    ),
                });
              }),
            activeDumpTs !== undefined &&
              instanceTabs.map((obj) => {
                const routePath = javaObjectViewPath(obj.objId);
                const isActive =
                  ctx.pattern === routePath ||
                  (ctx.pattern === MEMORY_VIEW_ROUTES.javaObject &&
                    parseHexOrDecId(ctx.params.id) === obj.objId);
                return sidebarItem({
                  key: `inst-${obj.objId}`,
                  label: obj.label,
                  tooltip: obj.label,
                  icon: 'data_object',
                  active: isActive,
                  href: memoryOverviewHref.javaObject(
                    upid,
                    selection,
                    obj.objId,
                  ),
                  onClose: () =>
                    hdeSession.closeInstanceTab(
                      upid,
                      activeDumpTs,
                      selection,
                      isActive,
                      obj.objId,
                    ),
                });
              }),
          ]),
      ]),
      m('section.pf-memscope-sidebar__section', [
        m(
          'button.pf-memscope-sidebar__section-header',
          {
            type: 'button',
            className: classNames(
              !nativeAvailable && 'pf-memscope-sidebar__section-header--muted',
            ),
            onclick: () => {
              this.nativeExpanded = !this.nativeExpanded;
            },
          },
          [
            m('span', 'Native Heap'),
            m(Icon, {
              icon: this.nativeExpanded ? 'expand_less' : 'expand_more',
              className: 'pf-memscope-sidebar__section-chevron',
            }),
          ],
        ),
        this.nativeExpanded &&
          m('ul.pf-memscope-sidebar__list', [
            NATIVE_TREE_ITEMS.map((item) =>
              sidebarItem({
                key: item.viewPattern,
                label: item.label,
                icon: item.icon,
                active: ctx.pattern === item.viewPattern,
                muted: !nativeAvailable,
                href: memoryOverviewHref.nativeView(
                  upid,
                  selection,
                  item.viewPath,
                ),
              }),
            ),
          ]),
      ]),
    );
  }
}
