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
import type {PerfettoPlugin, PluginStatus} from '../../public/plugin';
import type {Trace} from '../../public/trace';
import HeapProfilePlugin, {
  traceHasTimelineData,
} from '../dev.perfetto.HeapProfile';
import IntellettoPlugin from '../dev.perfetto.Intelletto';
import LlmPlugin from '../dev.perfetto.Llm';
import MemscopePlugin from '../dev.perfetto.Memscope';
import {loadDumpsList} from '../dev.perfetto.Memscope/heap_dump_explorer/queries';
import {loadProcessMemoryStats} from '../dev.perfetto.Memscope/views/landing_page/proc_mem_stats';
import {SnapshotClusterStore} from '../dev.perfetto.Memscope/views/landing_page/snapshot_clusters';
import {DrilldownAssistant} from './assistant';
import {DrilldownPage} from './drilldown_page';
import {DrilldownSession} from './session';
import {DRILLDOWN_ROUTE, drilldownHref} from './trail';

// Memscope suggests the Memory Explorer with priority 100, for the same traces.
// Whoever turned this plugin on wants to see this page instead.
const INITIAL_PAGE_PRIORITY = 110;

export default class MemscopeDrilldownPlugin implements PerfettoPlugin {
  static readonly id = 'dev.perfetto.MemscopeDrilldown';
  static readonly description =
    'Memscope as a guided drilldown. Starts from one card that says how much ' +
    'memory a process uses, and adds a card for each thing you click, down to ' +
    'the code that is responsible. An LLM can do the clicking.';
  static readonly status: PluginStatus = 'experimental';
  static readonly dependencies = [
    MemscopePlugin,
    HeapProfilePlugin,
    LlmPlugin,
    IntellettoPlugin,
  ];

  async onTraceLoad(trace: Trace): Promise<void> {
    const procs = await loadProcessMemoryStats(trace.engine);
    if (procs.length === 0) return;

    const hasSmaps = procs.some((p) => p.smapsSnapshots > 0);
    const dumps = await loadDumpsList(trace.engine);
    const clusters = new SnapshotClusterStore();
    await clusters.load(trace.engine, dumps, {
      hasSmaps,
      hasNative: procs.some((p) => p.nativeDumps > 0),
    });

    const session = new DrilldownSession(trace, procs, clusters);
    const assistant = new DrilldownAssistant(session, LlmPlugin.gateway);
    const onHashChange = () => assistant.onNavigation();
    window.addEventListener('hashchange', onHashChange);
    trace.trash.defer(() => {
      window.removeEventListener('hashchange', onHashChange);
      assistant.stop();
    });

    trace.pages.registerPage({
      route: DRILLDOWN_ROUTE,
      render: (subpage) =>
        m(DrilldownPage, {trace, session, assistant, subpage}),
    });
    trace.sidebar.addMenuItem({
      section: 'current_trace',
      sortOrder: 26, // Right after the Memory Explorer.
      text: 'Memory Drilldown',
      href: () => drilldownHref(session.lastState),
      icon: 'account_tree',
      badge: 'preview',
    });
    const {page, subpage, args} = trace.getCurrentRoute();
    const isReload = args.local_cache_key === trace.traceInfo.uuid;
    if (isReload && page === DRILLDOWN_ROUTE) {
      // Go back to where we were, rather than to the start.
      trace.initialPage.suggest(`${page}${subpage}`, INITIAL_PAGE_PRIORITY);
    } else if (
      HeapProfilePlugin.openMemoryExplorerByDefaultSetting.get() &&
      (hasSmaps || (dumps.length > 0 && !(await traceHasTimelineData(trace))))
    ) {
      trace.initialPage.suggest(DRILLDOWN_ROUTE, INITIAL_PAGE_PRIORITY);
    }
  }
}
