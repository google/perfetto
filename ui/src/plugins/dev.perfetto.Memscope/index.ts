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
import {z} from 'zod';
import type {App} from '../../public/app';
import type {PerfettoPlugin} from '../../public/plugin';
import type {Setting} from '../../public/settings';
import type {Storage, Trace} from '../../public/trace';
import {NUM} from '../../trace_processor/query_result';
import {EmptyState} from '../../widgets/empty_state';
import HeapProfilePlugin, {
  traceHasTimelineData,
} from '../dev.perfetto.HeapProfile';
import RecordPageV2 from '../dev.perfetto.RecordTraceV2';
import {LiveSession} from './sessions/live_session';
import {ConnectionPage} from './views/connection';
import {Dashboard} from './views/dashboard';
import {MemoryOverviewPage} from './views/landing_page/memory_overview_page';
import {
  DEFAULT_MEMSCOPE_STATE,
  formatMemorySubpage,
  getStoredSelection,
  MEMORY_PAGE_ROOT,
  memoryHref,
  type MemoryRoute,
  type MemoryTab,
  MEMSCOPE_STATE_SCHEMA,
  type MemscopeState,
  navigateMemory,
  parseJavaHeapSubpage,
  parseMemorySubpage,
  tabForMemoryView,
  viewForMemoryTab,
  withAddedTab,
  withClearedDumpState,
  withStoredSelection,
} from './views/landing_page/memory_route';
import {
  loadProcessMemoryStats,
  pickBestProc,
} from './views/landing_page/proc_mem_stats';
import {
  selectedJavaTs,
  withSelectedJavaTs,
} from './views/landing_page/selection';

export default class MemscopePlugin implements PerfettoPlugin {
  static readonly id = 'dev.perfetto.Memscope';
  static readonly description =
    'Live memory profiler and unified Memory Explorer (smaps, Java heap, native heap)';
  static readonly dependencies = [RecordPageV2, HeapProfilePlugin];
  private static openByDefaultSetting: Setting<boolean>;
  private readonly storage: Storage<MemscopeState>;

  constructor(trace: Trace) {
    // Registered in constructor so core restores persisted permalink state
    // before onTraceLoad runs.
    this.storage = trace.registerStorage({
      id: MemscopePlugin.id,
      schema: MEMSCOPE_STATE_SCHEMA,
      defaultValue: DEFAULT_MEMSCOPE_STATE,
    });
  }

  static onActivate(app: App) {
    MemscopePlugin.openByDefaultSetting = app.settings.register({
      id: 'dev.perfetto.OpenMemoryOverviewByDefault',
      name: 'Open Memory by default',
      description:
        'Open traces containing smaps snapshots in Memory instead of the ' +
        'timeline.',
      schema: z.boolean(),
      defaultValue: true,
    });

    let liveSession: LiveSession | undefined;

    app.sidebar.addMenuItem({
      section: 'trace_files',
      text: 'Live Memory',
      href: '#!/memscope',
      icon: 'memory',
      sortOrder: 2.5,
      badge: 'preview',
    });

    app.pages.registerPage({
      route: '/memscope',
      render: () => {
        if (liveSession) {
          return m(Dashboard, {
            app,
            session: liveSession,
            onStopped: () => {
              liveSession?.dispose();
              liveSession = undefined;
            },
          });
        } else {
          return m(ConnectionPage, {
            app,
            onConnected: (result) => {
              liveSession = new LiveSession(app, result);
              liveSession.onSnapshot(() => m.redraw());
            },
          });
        }
      },
    });
  }

  async onTraceLoad(trace: Trace): Promise<void> {
    const openByDefault = MemscopePlugin.openByDefaultSetting;
    const availability = await this.getMemoryAvailability(trace);
    const hasAnyMemory =
      availability.hasSmapsSnapshots ||
      availability.hasHeapDumps ||
      availability.hasNativeProfiles;

    if (availability.hasHeapDumps) {
      trace.plugins
        .getPlugin(HeapProfilePlugin)
        .registerOnNodeSelectedListener((sel) => {
          const tab: MemoryTab = {
            kind: 'flamegraph',
            pathHashes: sel.pathHashes,
            isDominator: sel.isDominator,
          };
          let state = this.storage.get();
          const prevSelection = getStoredSelection(state, sel.upid);
          if (selectedJavaTs(prevSelection) !== sel.ts) {
            state = withClearedDumpState(
              withStoredSelection(
                state,
                sel.upid,
                withSelectedJavaTs(prevSelection, sel.ts),
              ),
            );
          }
          this.storage.set(withAddedTab(state, tab));
          navigateMemory(trace, sel.upid, viewForMemoryTab(tab));
        });
    }

    // Keep the persisted dynamic tab list in sync when navigating directly to
    // instance or flamegraph-objects URLs (links, Back/Forward, deep links)
    // without mutating storage during Mithril view().
    const syncTabFromHash = () => {
      const match = location.hash.match(/^#!\/memory(\/[^?]*)?/);
      if (match === null) return;
      const parsed = parseMemorySubpage(match[1]);
      const tab = tabForMemoryView(parsed.view);
      if (tab === undefined) return;
      const cur = this.storage.get();
      const next = withAddedTab(cur, tab);
      if (next !== cur) {
        this.storage.set(next);
        m.redraw();
      }
    };
    window.addEventListener('hashchange', syncTabFromHash);
    trace.trash.defer(() =>
      window.removeEventListener('hashchange', syncTabFromHash),
    );
    syncTabFromHash();

    const procs = hasAnyMemory
      ? await loadProcessMemoryStats(trace.engine)
      : [];
    const bestUpid = pickBestProc(procs)?.upid;
    const defaultHeapUpid =
      procs.find((p) => p.heapDumps > 0)?.upid ?? bestUpid;

    if (openByDefault.get() && availability.hasSmapsSnapshots) {
      trace.initialPage.suggest(MEMORY_PAGE_ROOT, 500);
    } else if (
      availability.hasHeapDumps &&
      HeapProfilePlugin.openHeapDumpExplorerByDefaultFlag.get() &&
      !(await traceHasTimelineData(trace))
    ) {
      const route =
        defaultHeapUpid !== undefined
          ? `${MEMORY_PAGE_ROOT}/${formatMemorySubpage(defaultHeapUpid, {kind: 'overview'})}`
          : MEMORY_PAGE_ROOT;
      trace.initialPage.suggest(route, 250);
    }

    const renderPage = (parsed: MemoryRoute): m.Children =>
      m(MemoryOverviewPage, {
        trace,
        upid: parsed.upid,
        activeView: parsed.view,
        storage: this.storage,
      });

    trace.pages.registerPage({
      route: MEMORY_PAGE_ROOT,
      render: (subpage) => {
        const parsed = parseMemorySubpage(subpage);
        if (parsed.upid === undefined) {
          if (bestUpid !== undefined) {
            location.replace(memoryHref(bestUpid, parsed.view));
            return m(EmptyState, {
              icon: 'hourglass',
              title: 'Loading process...',
            });
          }
          return m(EmptyState, {
            icon: 'memory',
            title: 'No processes with memory data in this trace',
          });
        }
        return renderPage(parsed);
      },
    });

    // Legacy /memoryoverview alias: canonicalize into /memory via replace so
    // there is only one URL scheme and one mounted MemoryOverviewPage.
    trace.pages.registerPage({
      route: '/memoryoverview',
      render: (subpage) => {
        const parsed = parseMemorySubpage(subpage);
        const targetUpid = parsed.upid ?? bestUpid;
        if (targetUpid === undefined || Number.isNaN(targetUpid)) {
          return m(EmptyState, {
            icon: 'memory',
            title: 'No processes with memory data in this trace',
          });
        }
        location.replace(memoryHref(targetUpid, parsed.view));
        return m(EmptyState, {
          icon: 'hourglass',
          title: 'Redirecting to Memory Explorer...',
        });
      },
    });

    // Legacy /heapdump alias: canonicalize into /memory/<upid>/heap/...
    trace.pages.registerPage({
      route: '/heapdump',
      render: (subpage) => {
        if (defaultHeapUpid === undefined) {
          return m(EmptyState, {
            icon: 'memory',
            title: 'No processes with memory data in this trace',
          });
        }
        const view = parseJavaHeapSubpage(subpage);
        location.replace(memoryHref(defaultHeapUpid, view));
        return m(EmptyState, {
          icon: 'hourglass',
          title: 'Redirecting to Memory Explorer...',
        });
      },
    });

    if (hasAnyMemory) {
      trace.sidebar.addMenuItem({
        section: 'current_trace',
        sortOrder: 25,
        text: 'Memory Explorer',
        href: `#!${MEMORY_PAGE_ROOT}`,
        icon: 'memory',
        badge: 'preview',
      });
    }
  }

  private async getMemoryAvailability(trace: Trace): Promise<{
    readonly hasSmapsSnapshots: boolean;
    readonly hasHeapDumps: boolean;
    readonly hasNativeProfiles: boolean;
  }> {
    const result = await trace.engine.query(`
      SELECT
        EXISTS(SELECT 1 FROM profiler_smaps) AS hasSmapsSnapshots,
        EXISTS(SELECT 1 FROM heap_graph) AS hasHeapDumps,
        EXISTS(SELECT 1 FROM heap_profile_allocation) AS hasNativeProfiles
    `);
    const row = result.firstRow({
      hasSmapsSnapshots: NUM,
      hasHeapDumps: NUM,
      hasNativeProfiles: NUM,
    });
    return {
      hasSmapsSnapshots: row.hasSmapsSnapshots !== 0,
      hasHeapDumps: row.hasHeapDumps !== 0,
      hasNativeProfiles: row.hasNativeProfiles !== 0,
    };
  }
}
