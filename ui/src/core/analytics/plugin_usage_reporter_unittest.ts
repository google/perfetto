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

import {afterEach, beforeEach, describe, expect, test, vi} from 'vitest';
import {featureName} from '../../base/feature_name';
import {OWNER_ATTRIBUTE} from '../../base/owner_attribute';
import {CommandManagerImpl} from '../command_manager';
import {OmniboxManagerImpl} from '../omnibox_manager';
import {attributionKey, setOwner, UNATTRIBUTED} from '../ownership';
import type {TraceLoadId} from './analytics_impl';
import {MAX_INTERVAL_MS} from './plugin_usage/interval_controller';
import {
  PluginUsageReporter,
  SNAPSHOT_PERIOD_MS,
  toPluginUsageEvents,
  type UsageReport,
} from './plugin_usage_reporter';

let reports: UsageReport[];
let reporter: PluginUsageReporter;
let currentTraceLoadId: TraceLoadId | undefined;
let timelineEl: HTMLElement;
// How many listeners have been added to the page (window and document) and
// not removed yet.
let pageListeners: number;

// Every snapshot shows 'timeline' on 70% of the screen and 'core' on 30%.
const measureScreen = () => ({
  shares: new Map([
    ['timeline', 700],
    ['core', 300],
  ]),
});

function createReporter(traceLoadId?: string) {
  currentTraceLoadId = traceLoadId as TraceLoadId | undefined;
  return new PluginUsageReporter(
    (report) => reports.push(report),
    () => currentTraceLoadId,
    measureScreen,
  );
}

function setActiveTrace(traceLoadId: string | undefined) {
  currentTraceLoadId = traceLoadId as TraceLoadId | undefined;
  reporter.activeTraceChanged();
}

function click(target: EventTarget = timelineEl) {
  for (const type of ['mousedown', 'mouseup', 'click']) {
    target.dispatchEvent(new MouseEvent(type, {bubbles: true}));
  }
}

beforeEach(() => {
  vi.useFakeTimers({toFake: ['setTimeout', 'clearTimeout', 'performance']});
  // The first snapshot of each interval comes halfway through a period.
  vi.spyOn(Math, 'random').mockReturnValue(0.5);
  vi.spyOn(document, 'visibilityState', 'get').mockReturnValue('visible');
  timelineEl = document.createElement('div');
  timelineEl.setAttribute(OWNER_ATTRIBUTE, 'timeline');
  document.body.appendChild(timelineEl);
  pageListeners = 0;
  // jsdom's selector engine adds its own listeners to the document on the
  // first query. Run one now so they aren't counted.
  document.querySelector('*');
  for (const target of [window, document]) {
    const add = target.addEventListener.bind(target);
    const remove = target.removeEventListener.bind(target);
    vi.spyOn(target, 'addEventListener').mockImplementation((...args) => {
      pageListeners++;
      add(...args);
    });
    vi.spyOn(target, 'removeEventListener').mockImplementation((...args) => {
      pageListeners--;
      remove(...args);
    });
  }
  reports = [];
  reporter = createReporter('load-1');
});

afterEach(() => {
  reporter[Symbol.dispose]();
  timelineEl.remove();
  vi.useRealTimers();
  vi.restoreAllMocks();
});

describe('PluginUsageReporter', () => {
  describe('report bookkeeping', () => {
    test('gives each report a unique ID', () => {
      vi.advanceTimersByTime(2 * MAX_INTERVAL_MS);
      expect(reports).toHaveLength(2);
      expect(reports[0]?.reportId).not.toBe(reports[1]?.reportId);
    });

    test('attaches the open trace load ID and restarts on trace change or close', () => {
      vi.advanceTimersByTime(10_000);
      setActiveTrace('load-2');
      expect(reports.map((r) => [r.traceLoadId, r.intervalDurationMs])).toEqual(
        [['load-1', 10_000]],
      );
      vi.advanceTimersByTime(MAX_INTERVAL_MS);
      expect(reports[1]?.traceLoadId).toBe('load-2');

      // Closing the trace ends its interval and clears traceLoadId for the next.
      vi.advanceTimersByTime(5_000);
      setActiveTrace(undefined);
      expect(reports[2]?.traceLoadId).toBe('load-2');
      vi.advanceTimersByTime(MAX_INTERVAL_MS);
      expect(reports[3]?.traceLoadId).toBeUndefined();
    });

    test('omits traceLoadId before any trace is loaded', () => {
      reporter[Symbol.dispose]();
      reporter = createReporter(undefined);
      vi.advanceTimersByTime(MAX_INTERVAL_MS);
      expect(reports.at(-1)?.traceLoadId).toBeUndefined();
    });

    test('previews the running interval', () => {
      timelineEl.dispatchEvent(new MouseEvent('mousemove', {bubbles: true}));
      vi.advanceTimersByTime(3000);
      const preview = reporter.preview();
      expect(preview.elapsedMs).toBe(3000);
      expect(preview.traceLoadId).toBe('load-1');
      expect(preview.counts.get('timeline')).toEqual({
        screenSamples: 700,
        mouseMs: 250,
        interactions: 0,
      });
    });
  });

  describe('usage measures', () => {
    test('accumulates screen samples across an interval', () => {
      vi.advanceTimersByTime(MAX_INTERVAL_MS);
      expect(reports).toHaveLength(1);
      const [report] = reports;
      expect(report?.intervalDurationMs).toBe(MAX_INTERVAL_MS);
      expect(report?.traceLoadId).toBe('load-1');
      // At 2.5 s, then every 5 s: 12 in all.
      const snapshots = MAX_INTERVAL_MS / SNAPSHOT_PERIOD_MS;
      expect(report?.counts.get('timeline')?.screenSamples).toBe(
        700 * snapshots,
      );
      expect(report?.counts.get('core')?.screenSamples).toBe(300 * snapshots);
    });

    test('delays the first snapshot by a random fraction of the period', () => {
      // With Math.random() at 0.5, the first snapshot is at 2.5 s, so an
      // interval cut short at 2 s has none and one cut at 3 s has one.
      vi.advanceTimersByTime(2000);
      setActiveTrace('load-2');
      vi.advanceTimersByTime(3000);
      setActiveTrace('load-3');
      expect(
        reports.map((r) => r.counts.get('timeline')?.screenSamples),
      ).toEqual([undefined, 700]);
    });

    test('records mouse activity and clicks', () => {
      timelineEl.dispatchEvent(new MouseEvent('mousemove', {bubbles: true}));
      click();
      vi.advanceTimersByTime(MAX_INTERVAL_MS);
      expect(reports[0]?.counts.get('timeline')).toMatchObject({
        mouseMs: 250,
        interactions: 1,
      });
    });

    test("records user-run commands for the command's owner and optional feature", () => {
      const plain = {id: 'cmd', name: 'Command', callback: () => {}};
      setOwner(plain, 'dev.perfetto.Sched');
      reporter.userRanCommand(plain);

      const featured = {
        id: 'cmd_feature',
        name: 'Featured command',
        feature: featureName('pin_tracks'),
        callback: () => {},
      };
      setOwner(featured, 'dev.perfetto.Sched');
      reporter.userRanCommand(featured);

      // An unowned command does not attach its feature to unattributed.
      reporter.userRanCommand({
        id: 'unowned',
        name: 'Unowned',
        feature: featureName('orphan'),
        callback: () => {},
      });

      vi.advanceTimersByTime(MAX_INTERVAL_MS);
      expect(reports[0]?.counts.get('dev.perfetto.Sched')?.interactions).toBe(
        1,
      );
      expect(
        reports[0]?.counts.get(
          attributionKey({
            owner: 'dev.perfetto.Sched',
            feature: featureName('pin_tracks'),
          }),
        )?.interactions,
      ).toBe(1);
      expect(reports[0]?.counts.get(UNATTRIBUTED)?.interactions).toBe(1);
    });

    test('counts a button that runs a command once, as a click', async () => {
      const commands = new CommandManagerImpl(new OmniboxManagerImpl(), (cmd) =>
        reporter.userRanCommand(cmd),
      );
      commands.registerCommand({
        id: 'cmd',
        name: 'Command',
        callback: () => {},
      });
      const button = document.createElement('button');
      button.onclick = () => commands.runCommand('cmd');
      document.body.appendChild(button);
      click(button);
      await Promise.resolve();
      vi.advanceTimersByTime(MAX_INTERVAL_MS);
      const interactions = [...(reports[0]?.counts.values() ?? [])].reduce(
        (sum, c) => sum + c.interactions,
        0,
      );
      expect(interactions).toBe(1);
      button.remove();
    });

    test('captures static pf-* hint on unattributed click and clears it next interval', () => {
      const orphan = document.createElement('div');
      orphan.className = 'user-class pf-unowned-banner';
      orphan.textContent = 'Sensitive user trace name';
      orphan.setAttribute('aria-label', 'Secret label');
      document.body.appendChild(orphan);
      try {
        click(orphan);
        vi.advanceTimersByTime(MAX_INTERVAL_MS);
        expect(reports[0]?.unattributedHint).toBe('/ .pf-unowned-banner');

        // Next interval with only attributed usage has no unattributedHint.
        vi.advanceTimersByTime(MAX_INTERVAL_MS);
        expect(reports[1]?.unattributedHint).toBeUndefined();
      } finally {
        orphan.remove();
      }
    });
  });

  describe('lifecycle', () => {
    test('removes all listeners and timers on dispose without reporting', () => {
      vi.advanceTimersByTime(10_000);
      expect(pageListeners).toBeGreaterThan(0);
      reporter[Symbol.dispose]();
      expect(pageListeners).toBe(0);
      expect(vi.getTimerCount()).toBe(0);
      vi.advanceTimersByTime(MAX_INTERVAL_MS);
      expect(reports).toEqual([]);
    });
  });
});

describe('toPluginUsageEvents', () => {
  test('makes one event per attributed entry, including feature only when present', () => {
    const feature = featureName('estimates_tab/cpu_chart');
    const report: UsageReport = {
      reportId: 'report-1',
      traceLoadId: 'load-1' as TraceLoadId,
      intervalDurationMs: 60000,
      counts: new Map([
        ['timeline', {screenSamples: 8400, mouseMs: 250, interactions: 1}],
        [
          attributionKey({owner: 'org.kernel.Wattson', feature}),
          {screenSamples: 3600, mouseMs: 500, interactions: 2},
        ],
      ]),
    };
    expect(toPluginUsageEvents(report)).toEqual([
      {
        kind: 'plugin_usage',
        reportId: 'report-1',
        traceLoadId: 'load-1',
        intervalMs: 60000,
        plugin: 'timeline',
        screenSamples: 8400,
        mouseMs: 250,
        interactions: 1,
      },
      {
        kind: 'plugin_usage',
        reportId: 'report-1',
        traceLoadId: 'load-1',
        intervalMs: 60000,
        plugin: 'org.kernel.Wattson',
        feature,
        screenSamples: 3600,
        mouseMs: 500,
        interactions: 2,
      },
    ]);
  });

  test('attaches unattributedHint only to the unattributed event', () => {
    const report: UsageReport = {
      reportId: 'report-2',
      intervalDurationMs: 10000,
      unattributedHint: '/viewer .pf-mystery-panel',
      counts: new Map([
        ['core', {screenSamples: 900, mouseMs: 0, interactions: 0}],
        [UNATTRIBUTED, {screenSamples: 100, mouseMs: 250, interactions: 1}],
      ]),
    };
    expect(toPluginUsageEvents(report)).toEqual([
      {
        kind: 'plugin_usage',
        reportId: 'report-2',
        traceLoadId: undefined,
        intervalMs: 10000,
        plugin: 'core',
        screenSamples: 900,
        mouseMs: 0,
        interactions: 0,
      },
      {
        kind: 'plugin_usage',
        reportId: 'report-2',
        traceLoadId: undefined,
        intervalMs: 10000,
        plugin: UNATTRIBUTED,
        unattributedHint: '/viewer .pf-mystery-panel',
        screenSamples: 100,
        mouseMs: 250,
        interactions: 1,
      },
    ]);
  });
});
