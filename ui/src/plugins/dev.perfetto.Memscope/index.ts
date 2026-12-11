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
import './heap_dump_explorer/styles.scss';
import m from 'mithril';
import {z} from 'zod';
import type {App} from '../../public/app';
import type {PerfettoPlugin} from '../../public/plugin';
import type {Setting} from '../../public/settings';
import type {Trace} from '../../public/trace';
import {NUM} from '../../trace_processor/query_result';
import {Router} from '../../widgets/router';
import HeapProfilePlugin, {
  traceHasTimelineData,
} from '../dev.perfetto.HeapProfile';
import RecordPageV2 from '../dev.perfetto.RecordTraceV2';
import {
  DEFAULT_HDE_STATE,
  HDE_STATE_SCHEMA,
} from './heap_dump_explorer/persisted_state';
import {HeapDumpExplorerSession} from './heap_dump_explorer/session';
import {LiveSession} from './sessions/live_session';
import {ConnectionPage} from './views/connection';
import {Dashboard} from './views/dashboard';
import {MemoryOverviewPage} from './views/landing_page/memory_overview_page';
import {
  DEFAULT_PAGE_CALLOUT_PARAM,
  extractHeapDynamicTab,
  isJavaRoute,
  matchMemoryOverviewSubpage,
  MEMORY_OVERVIEW_PARAMS_DELIMITER,
  MEMORY_OVERVIEW_ROUTE,
  MEMORY_ROUTES,
  memoryOverviewHref,
  parseLeadingUpid,
  parseSnapshotSelection,
  parseUpid,
  retargetSubpageForProcess,
  snapshotSubpage,
  upidSubpage,
} from './views/landing_page/memory_overview_route';
import {
  loadProcessMemoryStats,
  pickBestProc,
  type ProcWithMem,
} from './views/landing_page/proc_mem_stats';
import {SnapshotClusterStore} from './views/landing_page/snapshot_clusters';

export default class MemscopePlugin implements PerfettoPlugin {
  static readonly id = 'dev.perfetto.Memscope';
  static readonly description =
    'Live memory profiler for Android/Linux devices';
  static readonly dependencies = [RecordPageV2, HeapProfilePlugin];
  private static defaultFlamegraphSetting: Setting<boolean>;

  static onActivate(app: App) {
    MemscopePlugin.defaultFlamegraphSetting = app.settings.register({
      id: 'com.android.HeapDumpExplorerDefaultFlamegraph',
      name: 'Memory Explorer: Default to Flamegraph',
      description:
        'Make the flamegraph the first selected tab rather than the overview page in Memory Explorer',
      schema: z.boolean(),
      defaultValue: false,
    });

    let session: LiveSession | undefined;

    app.sidebar.addMenuItem({
      section: 'trace_files',
      text: 'Memscope',
      href: '#!/memscope',
      icon: 'memory',
      sortOrder: 2.5,
      badge: 'preview',
    });

    app.pages.registerPage({
      route: '/memscope',
      render: () => {
        if (session) {
          return m(Dashboard, {
            app,
            session,
            onStopped: () => {
              session?.dispose();
              session = undefined;
            },
          });
        } else {
          return m(ConnectionPage, {
            app,
            onConnected: (result) => {
              session = new LiveSession(app, result);
              session.onSnapshot(() => m.redraw());
            },
          });
        }
      },
    });
  }

  async onTraceLoad(trace: Trace): Promise<void> {
    const availability = await this.getMemoryOverviewAvailability(trace);
    if (!availability.hasSmapsSnapshots && !availability.hasHeapDumps) {
      return;
    }

    const openByDefault = HeapProfilePlugin.openMemoryExplorerByDefaultSetting;
    const defaultFlamegraph = MemscopePlugin.defaultFlamegraphSetting;
    const storage = trace.registerStorage({
      id: MemscopePlugin.id,
      schema: MEMSCOPE_STATE_SCHEMA,
      defaultValue: DEFAULT_MEMSCOPE_STATE,
    });
    const hdeStorage = trace.registerStorage({
      id: 'com.android.HeapDumpExplorer',
      schema: HDE_STATE_SCHEMA,
      defaultValue: DEFAULT_HDE_STATE,
    });
    const hdeSession = new HeapDumpExplorerSession(
      trace,
      trace.engine,
      defaultFlamegraph,
      hdeStorage,
    );
    if (availability.hasHeapDumps) {
      await hdeSession.loadDumps();
    }
    const procs = await loadProcessMemoryStats(trace.engine);
    const bestUpid = pickBestProc(procs)?.upid;

    const clusters = new SnapshotClusterStore();
    await clusters.load(trace.engine, hdeSession.dumps, {
      hasSmaps: availability.hasSmapsSnapshots,
      hasNative: procs.some(
        (p) => p.nativeDumps > 0 && p.smapsSnapshots === 0 && p.heapDumps === 0,
      ),
    });

    if (availability.hasHeapDumps) {
      trace.plugins
        .getPlugin(HeapProfilePlugin)
        .registerOnNodeSelectedListener(
          ({pathHashes, isDominator, upid, ts}) => {
            const cluster = clusters.clusterForJavaDump(upid, ts);
            if (cluster === undefined) return;
            hdeSession.openFlamegraph({
              pathHashes,
              isDominator,
              upid,
              ts,
              snapSelection: {id: cluster.id},
            });
          },
        );
    }

    // Read any permalink-restored subpage before attaching the hash listener
    // (location.hash is still '#!/?s=...' during onTraceLoad).
    const restoredRoute = resolveRestoredRoute(
      storage.get().subpage,
      procs,
      clusters,
      hdeSession,
    );
    if (restoredRoute === undefined && storage.get().subpage !== undefined) {
      storage.set({});
    }

    // Keep remembered snapshot cluster selections, HDE dynamic tabs, and
    // Memscope's permalink subpage in sync with URL navigation without
    // mutating state in view().
    const routeHashPrefix = memoryOverviewHref.root();
    let lastSubpage: string | undefined;

    const optimalSubpageForUpid = (
      targetUpid: number | undefined,
    ): string | undefined => {
      if (targetUpid === undefined) return undefined;
      const defaultSnap = clusters.defaultSelectionForUpid(targetUpid);
      if (defaultSnap === undefined) return undefined;
      const proc = procs.find((p) => p.upid === targetUpid);
      if (
        proc !== undefined &&
        proc.smapsSnapshots === 0 &&
        proc.heapDumps === 1 &&
        clusters.resolve(targetUpid, defaultSnap)?.active.javaDump !== undefined
      ) {
        return `${snapshotSubpage(targetUpid, defaultSnap)}/java/${hdeSession.defaultView}`;
      }
      return snapshotSubpage(targetUpid, defaultSnap);
    };

    const optimalSubpage = (): string | undefined =>
      optimalSubpageForUpid(bestUpid) ??
      (bestUpid !== undefined ? upidSubpage(bestUpid) : undefined);

    const syncFromSubpage = (subpage: string) => {
      const effectiveSubpage =
        subpage === '' ? (optimalSubpage() ?? '') : subpage;
      const match = matchMemoryOverviewSubpage(effectiveSubpage);
      if (match === undefined) return;
      if (!procs.some((p) => p.upid === match.upid)) return;

      let persistedSubpage = effectiveSubpage;
      let sessionChanged = false;
      if (match.pattern === MEMORY_ROUTES.upidOnly) {
        persistedSubpage =
          optimalSubpageForUpid(match.upid) ?? effectiveSubpage;
      } else {
        const resolved = clusters.resolve(match.upid, match.snap);
        if (resolved === undefined) return;
        if (match.pattern === MEMORY_ROUTES.javaDefault) {
          persistedSubpage = `${snapshotSubpage(match.upid, resolved.selection)}/java/${hdeSession.defaultView}`;
        }
        if (clusters.syncFromRoute(match.upid, resolved.selection)) {
          sessionChanged = true;
        }
        if (
          isJavaRoute(match.pattern) &&
          hdeSession.syncFromRoute(
            match.upid,
            resolved.active.javaDump?.ts,
            extractHeapDynamicTab(match),
          )
        ) {
          sessionChanged = true;
        }
      }

      lastSubpage = persistedSubpage;
      if (storage.get().subpage !== persistedSubpage) {
        storage.set({subpage: persistedSubpage});
      }
      if (sessionChanged) {
        m.redraw();
      }
    };

    const syncFromHash = () => {
      const hash = location.hash;
      const onPage =
        hash.startsWith(routeHashPrefix) &&
        (hash.length === routeHashPrefix.length ||
          hash[routeHashPrefix.length] === '/' ||
          hash[routeHashPrefix.length] === '?' ||
          hash[routeHashPrefix.length] === '#');
      if (!onPage) {
        if (storage.get().subpage !== undefined) {
          storage.set({});
        }
        return;
      }
      const rest = hash.slice(routeHashPrefix.length);
      const endIdx = rest.search(/[?#]/);
      const subpage = (endIdx === -1 ? rest : rest.slice(0, endIdx)).replace(
        /^\/+|\/+$/g,
        '',
      );
      syncFromSubpage(subpage);
    };
    window.addEventListener('hashchange', syncFromHash);
    trace.trash.defer(() =>
      window.removeEventListener('hashchange', syncFromHash),
    );
    trace.onTraceReady.addListener(syncFromHash);

    const renderMemoryPage = (resolvedSubpage: string): m.Children => {
      const trimmed = resolvedSubpage.replace(/^\/+|\/+$/g, '');
      const upid = parseLeadingUpid(trimmed);
      const match = matchMemoryOverviewSubpage(trimmed);
      return m(MemoryOverviewPage, {
        key: 'memory-overview-page',
        trace,
        procs,
        upid,
        subpage: trimmed,
        clusters,
        hdeSession,
        openByDefault,
        defaultFlamegraph,
        onUpidChange: (newUpid) => {
          const targetProc = procs.find((p) => p.upid === newUpid);
          const targetSubpage = retargetSubpageForProcess({
            match,
            newUpid,
            targetSnap: clusters.defaultSelectionForUpid(newUpid),
            targetHasSmaps: (targetProc?.smapsSnapshots ?? 0) > 0,
            targetHasJava: (targetProc?.heapDumps ?? 0) > 0,
            defaultHeapView: hdeSession.defaultView,
          });
          trace.navigate(memoryOverviewHref.subpage(targetSubpage));
        },
      });
    };

    trace.pages.registerPage({
      route: MEMORY_OVERVIEW_ROUTE,
      render: (subpage) =>
        m(Router, {
          path: subpage?.replace(/^\/+|\/+$/g, '') ?? '',
          paramsDelimiter: MEMORY_OVERVIEW_PARAMS_DELIMITER,
          routes: {
            '': {
              redirect: () => optimalSubpage(),
            },
            'upid/:upid': {
              redirect: ({params}) =>
                optimalSubpageForUpid(parseUpid(params.upid)),
            },
            'upid/:upid/snapshot/:snap/java': {
              redirect: ({params}) => {
                const targetUpid = parseUpid(params.upid);
                const snap = parseSnapshotSelection(params.snap);
                if (
                  targetUpid === undefined ||
                  snap === undefined ||
                  clusters.resolve(targetUpid, snap) === undefined
                ) {
                  return undefined;
                }
                return `${snapshotSubpage(targetUpid, snap)}/java/${hdeSession.defaultView}`;
              },
            },
          },
          fallback: ({path}) => renderMemoryPage(path),
        }),
    });

    trace.sidebar.addMenuItem({
      section: 'current_trace',
      sortOrder: 25,
      text: 'Memory Explorer',
      href: () => {
        const target = lastSubpage ?? optimalSubpage();
        return target !== undefined
          ? memoryOverviewHref.subpage(target)
          : memoryOverviewHref.root();
      },
      icon: 'memory',
    });

    // Beats the timeline.
    const SUGGESTED_PAGE_PRIO = 100;
    const calloutSuffix = `${MEMORY_OVERVIEW_PARAMS_DELIMITER}${DEFAULT_PAGE_CALLOUT_PARAM}=1`;

    const defaultSummaryRoute = (): string => {
      if (bestUpid === undefined) return MEMORY_OVERVIEW_ROUTE;
      const defaultSnap = clusters.defaultSelectionForUpid(bestUpid);
      if (defaultSnap === undefined) {
        return `${MEMORY_OVERVIEW_ROUTE}/${upidSubpage(bestUpid)}`;
      }
      return `${MEMORY_OVERVIEW_ROUTE}/${snapshotSubpage(bestUpid, defaultSnap)}${calloutSuffix}`;
    };

    if (restoredRoute !== undefined) {
      // Restored from a shared permalink: land on the saved subpage (beats
      // default-open hints below).
      trace.initialPage.suggest(restoredRoute, SUGGESTED_PAGE_PRIO);
    } else if (openByDefault.get()) {
      const initialFlamegraphRoute =
        defaultFlamegraph.get() && hdeSession.dumps.length > 0
          ? findInitialFlamegraphRoute(bestUpid, clusters, hdeSession)
          : undefined;

      if (availability.hasSmapsSnapshots) {
        trace.initialPage.suggest(
          initialFlamegraphRoute ?? defaultSummaryRoute(),
          SUGGESTED_PAGE_PRIO,
        );
      } else if (
        availability.hasHeapDumps &&
        !(await traceHasTimelineData(trace))
      ) {
        let route: string;
        if (initialFlamegraphRoute !== undefined) {
          route = initialFlamegraphRoute;
        } else if (hdeSession.dumps.length > 1) {
          route = defaultSummaryRoute();
        } else {
          const firstDump = hdeSession.dumps[0];
          const firstCluster =
            firstDump !== undefined
              ? clusters.clusterForJavaDump(firstDump.upid, firstDump.ts)
              : undefined;
          route =
            firstDump !== undefined && firstCluster !== undefined
              ? `${MEMORY_OVERVIEW_ROUTE}/${snapshotSubpage(firstDump.upid, {id: firstCluster.id})}/java/overview${calloutSuffix}`
              : defaultSummaryRoute();
        }
        trace.initialPage.suggest(route, SUGGESTED_PAGE_PRIO);
      }
    }
  }

  private async getMemoryOverviewAvailability(trace: Trace): Promise<{
    readonly hasSmapsSnapshots: boolean;
    readonly hasHeapDumps: boolean;
  }> {
    const result = await trace.engine.query(`
      SELECT
        EXISTS(SELECT 1 FROM profiler_smaps) AS hasSmapsSnapshots,
        EXISTS(SELECT 1 FROM heap_graph) AS hasHeapDumps
    `);
    const row = result.firstRow({
      hasSmapsSnapshots: NUM,
      hasHeapDumps: NUM,
    });
    return {
      hasSmapsSnapshots: row.hasSmapsSnapshots !== 0,
      hasHeapDumps: row.hasHeapDumps !== 0,
    };
  }
}

const MEMSCOPE_STATE_SCHEMA = z
  .object({
    // Active /memory/<subpage> path (no leading slash or '?' args),
    // written on navigation so shared permalinks reopen on the same view.
    subpage: z.string().optional(),
  })
  .readonly();

type MemscopeState = z.infer<typeof MEMSCOPE_STATE_SCHEMA>;

const DEFAULT_MEMSCOPE_STATE: MemscopeState = {};

function resolveRestoredRoute(
  subpage: string | undefined,
  procs: ProcWithMem,
  clusters: SnapshotClusterStore,
  hdeSession: HeapDumpExplorerSession,
): string | undefined {
  if (subpage === undefined) return undefined;
  const trimmed = subpage.replace(/^\/+|\/+$/g, '');
  const match = matchMemoryOverviewSubpage(trimmed);
  if (match === undefined) return undefined;
  if (!procs.some((p) => p.upid === match.upid)) return undefined;
  if (match.pattern === MEMORY_ROUTES.upidOnly) {
    const snap = clusters.defaultSelectionForUpid(match.upid);
    const normalized =
      snap !== undefined ? snapshotSubpage(match.upid, snap) : trimmed;
    return `${MEMORY_OVERVIEW_ROUTE}/${normalized}`;
  }
  const resolved = clusters.resolve(match.upid, match.snap);
  if (resolved === undefined) return undefined;
  if (match.pattern === MEMORY_ROUTES.javaDefault) {
    return `${MEMORY_OVERVIEW_ROUTE}/${snapshotSubpage(match.upid, resolved.selection)}/java/${hdeSession.defaultView}`;
  }
  return `${MEMORY_OVERVIEW_ROUTE}/${trimmed}`;
}

function findInitialFlamegraphRoute(
  preferredUpid: number | undefined,
  clusters: SnapshotClusterStore,
  hdeSession: HeapDumpExplorerSession,
): string | undefined {
  if (preferredUpid !== undefined) {
    const defaultSnap = clusters.defaultSelectionForUpid(preferredUpid);
    const resolved =
      defaultSnap !== undefined
        ? clusters.resolve(preferredUpid, defaultSnap)
        : undefined;
    if (resolved?.active.javaDump !== undefined) {
      return `${MEMORY_OVERVIEW_ROUTE}/${snapshotSubpage(preferredUpid, resolved.selection)}/java/flamegraph`;
    }
  }
  const firstDump = hdeSession.dumps[0];
  const firstCluster =
    firstDump !== undefined
      ? clusters.clusterForJavaDump(firstDump.upid, firstDump.ts)
      : undefined;
  if (firstDump !== undefined && firstCluster !== undefined) {
    return `${MEMORY_OVERVIEW_ROUTE}/${snapshotSubpage(firstDump.upid, {id: firstCluster.id})}/java/flamegraph`;
  }
  return undefined;
}
