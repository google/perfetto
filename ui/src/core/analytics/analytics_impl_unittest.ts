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

import {defer} from '../../base/deferred';
import {featureName} from '../../base/feature_name';
import type {Policy} from '../../public/policy';
import {createFakeTraceInfo} from '../fake_trace_impl';
import {setOwner} from '../ownership';
import type {TraceInfoImpl} from '../trace_info_impl';
import type {TraceSource} from '../trace_source';
import {type TraceLoadId, initAnalytics} from './analytics_impl';

const gtagGlobals = window as {} as {dataLayer: IArguments[]};

function policyWithAdvancedAnalytics(on: boolean): Policy {
  return {
    enableTraceSharing: false,
    enableTraceUploadForBugReports: false,
    bugReportUrl: 'https://github.com/google/perfetto/issues/new',
    googlerOnlyFeatures: false,
    defaultPlugins: [],
    useAdvancedAnalytics: on,
  };
}

const POLICY_OFF = policyWithAdvancedAnalytics(false);

// Creates the real analytics class (not the no-op one), as for a normal
// visit: not in testing or embedded mode, enabled, and with a GA ID.
function createAnalytics(
  getPolicy: () => Policy,
  getCurrentTraceLoadId: () => TraceLoadId | undefined = () => undefined,
) {
  return initAnalytics(
    /* testingMode= */ false,
    /* embeddedMode= */ false,
    /* enable= */ true,
    /* analyticsId= */ 'G-TEST',
    getPolicy,
    getCurrentTraceLoadId,
  );
}

// A loaded trace's details, with a fixed trace load ID.
function traceInfo(traceLoadId: string): TraceInfoImpl {
  return {
    ...createFakeTraceInfo(),
    traceLoadId: traceLoadId as TraceLoadId,
    traceTypes: ['proto', 'json'],
    fileSizeBytes: 200e6,
  };
}

// Reports a trace load that took 8420 ms (5100 ms reading the stream), in which
// 'dev.perfetto.Sched' took 312 ms and registered tracks.
function loadTrace(
  analytics: ReturnType<typeof initAnalytics>,
  traceLoadId = 'load-1',
) {
  analytics.traceLoaded(
    traceInfo(traceLoadId),
    8420,
    5100,
    new Map([['dev.perfetto.Sched', 312]]),
    new Set(['dev.perfetto.Sched']),
  );
}

// Returns the fields passed to gtag('config', ...), or undefined if GA hasn't
// been configured yet.
function gaConfig(): Record<string, unknown> | undefined {
  for (const entry of gtagGlobals.dataLayer) {
    const [command, , fields] = Array.from(entry);
    if (command === 'config') return fields as Record<string, unknown>;
  }
  return undefined;
}

// Returns the [name, fields] of every gtag('event', ...) call so far.
function gaEvents(): Array<[unknown, unknown]> {
  return gtagGlobals.dataLayer
    .map((entry) => Array.from(entry))
    .filter(([command]) => command === 'event')
    .map(([, name, fields]) => [name, fields]);
}

describe('AnalyticsImpl', () => {
  describe('traceLoaded', () => {
    beforeEach(() => {
      gtagGlobals.dataLayer = [];
    });

    test('should send trace_loaded with its fields when the policy allows it', () => {
      const policy = policyWithAdvancedAnalytics(true);
      const analytics = createAnalytics(() => policy);
      loadTrace(analytics);
      expect(gaEvents()).toContainEqual([
        'trace_loaded',
        {
          trace_load_id: 'load-1',
          trace_format: 'json+proto',
          trace_size_bucket: '100MB-1GB',
          trace_source: 'url',
          load_ms: 8420,
          stream_read_ms: 5100,
        },
      ]);
    });

    test('should send plugin_loaded with its fields when the policy allows it', () => {
      const policy = policyWithAdvancedAnalytics(true);
      const analytics = createAnalytics(() => policy);
      loadTrace(analytics);
      expect(gaEvents()).toContainEqual([
        'plugin_loaded',
        {
          trace_load_id: 'load-1',
          plugin: 'dev.perfetto.Sched',
          load_ms: 312,
          has_tracks: 1,
        },
      ]);
    });

    test('should not send anything when the policy turns advanced analytics off', () => {
      const analytics = createAnalytics(() => POLICY_OFF);
      loadTrace(analytics);
      expect(gaEvents()).toEqual([]);
    });

    test('should check the policy each time an event is sent', () => {
      let policy = POLICY_OFF;
      const analytics = createAnalytics(() => policy);
      loadTrace(analytics, 'load-1');
      expect(gaEvents()).toEqual([]);

      policy = policyWithAdvancedAnalytics(true);
      loadTrace(analytics, 'load-2');
      expect(gaEvents().map(([name]) => name)).toEqual([
        'trace_loaded',
        'plugin_loaded',
      ]);
    });
  });

  describe('traceLoadAbandoned', () => {
    let pageHideListeners: number;

    beforeEach(() => {
      gtagGlobals.dataLayer = [];
      vi.useFakeTimers({
        toFake: ['setTimeout', 'clearTimeout', 'performance'],
      });
      pageHideListeners = 0;
      const add = window.addEventListener.bind(window);
      const remove = window.removeEventListener.bind(window);
      vi.spyOn(window, 'addEventListener').mockImplementation((...args) => {
        if (args[0] === 'pagehide') pageHideListeners++;
        add(...args);
      });
      vi.spyOn(window, 'removeEventListener').mockImplementation((...args) => {
        if (args[0] === 'pagehide') pageHideListeners--;
        remove(...args);
      });
    });

    afterEach(() => {
      vi.useRealTimers();
      vi.restoreAllMocks();
    });

    function abandonedEvents(): Array<Record<string, unknown>> {
      return gaEvents()
        .filter(([name]) => name === 'trace_load_abandoned')
        .map(([, fields]) => fields as Record<string, unknown>);
    }

    const URL_SOURCE: TraceSource = {
      type: 'URL',
      url: 'https://example.com/trace.pftrace',
    };

    test('should fire trace_load_abandoned once on pagehide mid-load with stage, elapsed time, and beacon transport', () => {
      const policy = policyWithAdvancedAnalytics(true);
      const analytics = createAnalytics(() => policy);
      const fileSource: TraceSource = {
        type: 'FILE',
        file: new File([new Uint8Array(20 * 1e6)], 'trace.pftrace'),
      };

      analytics.traceLoadStarted('load-1' as TraceLoadId, fileSource);
      expect(pageHideListeners).toBe(1);
      vi.advanceTimersByTime(1250);
      analytics.traceLoadStageChanged('load-1' as TraceLoadId, 'loading_trace');
      vi.advanceTimersByTime(3400);

      window.dispatchEvent(new Event('pagehide'));
      window.dispatchEvent(new Event('pagehide'));

      expect(pageHideListeners).toBe(0);
      expect(abandonedEvents()).toEqual([
        {
          trace_load_id: 'load-1',
          stage: 'loading_trace',
          trace_source: 'file',
          trace_size_bucket: '10-100MB',
          elapsed_ms: 4650,
          transport_type: 'beacon',
        },
      ]);
    });

    test('should update size bucket when size becomes known at loading_plugins', () => {
      const policy = policyWithAdvancedAnalytics(true);
      const analytics = createAnalytics(() => policy);

      analytics.traceLoadStarted('load-1' as TraceLoadId, URL_SOURCE);
      analytics.traceLoadStageChanged(
        'load-1' as TraceLoadId,
        'loading_plugins',
        250 * 1e6,
      );
      vi.advanceTimersByTime(800);
      window.dispatchEvent(new Event('pagehide'));

      expect(abandonedEvents()).toEqual([
        {
          trace_load_id: 'load-1',
          stage: 'loading_plugins',
          trace_source: 'url',
          trace_size_bucket: '100MB-1GB',
          elapsed_ms: 800,
          transport_type: 'beacon',
        },
      ]);
    });

    test('should not fire on pagehide after normal traceLoaded completion', () => {
      const policy = policyWithAdvancedAnalytics(true);
      const analytics = createAnalytics(() => policy);

      analytics.traceLoadStarted('load-1' as TraceLoadId, URL_SOURCE);
      expect(pageHideListeners).toBe(1);
      loadTrace(analytics, 'load-1');
      expect(pageHideListeners).toBe(0);

      window.dispatchEvent(new Event('pagehide'));
      expect(abandonedEvents()).toEqual([]);
    });

    test('should not fire on pagehide after traceLoadEnded (error path)', () => {
      const policy = policyWithAdvancedAnalytics(true);
      const analytics = createAnalytics(() => policy);

      analytics.traceLoadStarted('load-1' as TraceLoadId, URL_SOURCE);
      expect(pageHideListeners).toBe(1);
      analytics.traceLoadEnded('load-1' as TraceLoadId);
      expect(pageHideListeners).toBe(0);

      window.dispatchEvent(new Event('pagehide'));
      expect(abandonedEvents()).toEqual([]);
    });

    test('should track only the newest load when replaced and ignore stale updates', () => {
      const policy = policyWithAdvancedAnalytics(true);
      const analytics = createAnalytics(() => policy);

      analytics.traceLoadStarted('load-1' as TraceLoadId, URL_SOURCE);
      vi.advanceTimersByTime(1000);
      analytics.traceLoadStarted('load-2' as TraceLoadId, {
        type: 'ARRAY_BUFFER',
        buffer: new ArrayBuffer(5 * 1e6),
        title: 'second',
      });
      expect(pageHideListeners).toBe(1);

      // Stale updates for load-1 must not affect load-2.
      analytics.traceLoadStageChanged(
        'load-1' as TraceLoadId,
        'loading_plugins',
      );
      analytics.traceLoadEnded('load-1' as TraceLoadId);
      expect(pageHideListeners).toBe(1);

      vi.advanceTimersByTime(500);
      window.dispatchEvent(new Event('pagehide'));

      expect(pageHideListeners).toBe(0);
      expect(abandonedEvents()).toEqual([
        {
          trace_load_id: 'load-2',
          stage: 'opening',
          trace_source: 'array_buffer',
          trace_size_bucket: '<10MB',
          elapsed_ms: 500,
          transport_type: 'beacon',
        },
      ]);
    });

    test('should not attach listeners or fire when policy is off', () => {
      const analytics = createAnalytics(() => POLICY_OFF);

      analytics.traceLoadStarted('load-1' as TraceLoadId, URL_SOURCE);
      expect(pageHideListeners).toBe(0);
      window.dispatchEvent(new Event('pagehide'));
      expect(abandonedEvents()).toEqual([]);
    });

    test('should clear listener and not fire if policy turns off mid-load', async () => {
      let policy = policyWithAdvancedAnalytics(true);
      const analytics = createAnalytics(() => policy);
      const answer = defer<boolean>();
      analytics.setIsInternalUser(answer);
      const initialized = analytics.initialize();

      analytics.traceLoadStarted('load-1' as TraceLoadId, URL_SOURCE);
      expect(pageHideListeners).toBeGreaterThan(0);

      policy = POLICY_OFF;
      answer.resolve(false);
      await initialized;
      expect(pageHideListeners).toBe(0);

      window.dispatchEvent(new Event('pagehide'));
      expect(abandonedEvents()).toEqual([]);
    });

    test('should not attach listeners or fire when analytics is disabled', () => {
      const analytics = initAnalytics(
        /* testingMode= */ false,
        /* embeddedMode= */ false,
        /* enable= */ false,
        /* analyticsId= */ 'G-TEST',
        () => policyWithAdvancedAnalytics(true),
        () => undefined,
      );

      analytics.traceLoadStarted('load-1' as TraceLoadId, URL_SOURCE);
      expect(pageHideListeners).toBe(0);
      window.dispatchEvent(new Event('pagehide'));
      expect(gtagGlobals.dataLayer).toEqual([]);
    });
  });

  describe('trackRegistered', () => {
    beforeEach(() => {
      gtagGlobals.dataLayer = [];
    });

    // Load times for 10 slow plugins, so that a faster plugin without tracks
    // gets no plugin_loaded event when the trace loads.
    const SLOW_PLUGINS = new Map(
      Array.from({length: 10}, (_, i) => [`slow${i}`, 100 + i]),
    );

    function loadTraceWithLatePlugin(
      analytics: ReturnType<typeof initAnalytics>,
      traceLoadId: string,
    ) {
      analytics.traceLoaded(
        traceInfo(traceLoadId),
        1000,
        0,
        new Map([...SLOW_PLUGINS, ['late', 20]]),
        new Set(),
      );
    }

    // The [plugin, trace_load_id] of every plugin_loaded event for 'late'.
    function lateEvents(): unknown[] {
      return gaEvents()
        .filter(([name]) => name === 'plugin_loaded')
        .map(([, fields]) => fields as Record<string, unknown>)
        .filter((fields) => fields.plugin === 'late')
        .map((fields) => fields.trace_load_id);
    }

    test('should send plugin_loaded for a plugin that registers a track late', () => {
      const policy = policyWithAdvancedAnalytics(true);
      const analytics = createAnalytics(() => policy);
      loadTraceWithLatePlugin(analytics, 'load-1');
      expect(lateEvents()).toEqual([]);
      analytics.trackRegistered('load-1' as TraceLoadId, 'late');
      expect(lateEvents()).toEqual(['load-1']);
    });

    test('should drop late tracks of a trace replaced by a newer one', () => {
      const policy = policyWithAdvancedAnalytics(true);
      const analytics = createAnalytics(() => policy);
      loadTraceWithLatePlugin(analytics, 'load-1');
      loadTraceWithLatePlugin(analytics, 'load-2');
      // A plugin of the first trace registers a track after the second one
      // loaded.
      analytics.trackRegistered('load-1' as TraceLoadId, 'late');
      expect(lateEvents()).toEqual([]);
    });
  });

  describe('usage measuring', () => {
    // How many listeners have been added to the page (window and document)
    // and not removed yet.
    let pageListeners: number;

    beforeEach(() => {
      gtagGlobals.dataLayer = [];
      vi.useFakeTimers({
        toFake: ['setTimeout', 'clearTimeout', 'performance'],
      });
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
        vi.spyOn(target, 'removeEventListener').mockImplementation(
          (...args) => {
            pageListeners--;
            remove(...args);
          },
        );
      }
    });

    afterEach(() => {
      vi.useRealTimers();
      vi.restoreAllMocks();
    });

    test('should listen for nothing and set no timers when the policy is off', async () => {
      const analytics = createAnalytics(() => POLICY_OFF);
      await analytics.initialize();
      expect(pageListeners).toBe(0);
      expect(vi.getTimerCount()).toBe(0);
      expect(analytics.usagePreview()).toBeUndefined();
    });

    test('should follow the policy: on from the start, off once the answer says so', async () => {
      let policy = policyWithAdvancedAnalytics(true);
      const analytics = createAnalytics(() => policy);
      const answer = defer<boolean>();
      analytics.setIsInternalUser(answer);
      // Measuring starts with the saved policy, before this visit's answer.
      const initialized = analytics.initialize();
      expect(pageListeners).toBeGreaterThan(0);
      expect(vi.getTimerCount()).toBeGreaterThan(0);
      expect(analytics.usagePreview()).toBeDefined();

      // Once the answer turns the policy off, nothing is left behind.
      policy = POLICY_OFF;
      answer.resolve(false);
      await initialized;
      expect(pageListeners).toBe(0);
      expect(vi.getTimerCount()).toBe(0);
      expect(analytics.usagePreview()).toBeUndefined();
    });

    test('should read the active trace load ID from its getter on trace change and close', async () => {
      let traceLoadId: TraceLoadId | undefined;
      const policy = policyWithAdvancedAnalytics(true);
      const analytics = createAnalytics(
        () => policy,
        () => traceLoadId,
      );
      await analytics.initialize();
      expect(analytics.usagePreview()?.traceLoadId).toBeUndefined();

      traceLoadId = 'load-1' as TraceLoadId;
      analytics.activeTraceChanged();
      expect(analytics.usagePreview()?.traceLoadId).toBe('load-1');

      traceLoadId = undefined;
      analytics.activeTraceChanged();
      expect(analytics.usagePreview()?.traceLoadId).toBeUndefined();
    });
  });

  describe('plugin_usage', () => {
    beforeEach(() => {
      gtagGlobals.dataLayer = [];
      vi.useFakeTimers({
        toFake: ['setTimeout', 'clearTimeout', 'performance'],
      });
      vi.spyOn(document, 'visibilityState', 'get').mockReturnValue('visible');
      // The first screen snapshot of each interval comes halfway through the
      // 5 s period.
      vi.spyOn(Math, 'random').mockReturnValue(0.5);
    });

    afterEach(() => {
      vi.useRealTimers();
      vi.restoreAllMocks();
    });

    // The fields of every plugin_usage event sent so far.
    function usageEvents(): Array<Record<string, unknown>> {
      return gaEvents()
        .filter(([name]) => name === 'plugin_usage')
        .map(([, fields]) => fields as Record<string, unknown>);
    }

    test('should send the report when the page is closed', async () => {
      const policy = policyWithAdvancedAnalytics(true);
      const analytics = createAnalytics(() => policy);
      await analytics.initialize();
      vi.advanceTimersByTime(5000);
      window.dispatchEvent(new Event('pagehide'));
      // jsdom has no layout, so the whole screen is unattributed.
      expect(usageEvents()).toEqual([
        {
          report_id: expect.any(String),
          interval_ms: 5000,
          plugin: 'unattributed',
          unattributed_hint: '/',
          // One snapshot, at 2.5 s.
          screen_samples: 1000,
          mouse_ms: 0,
          interactions: 0,
        },
      ]);
    });

    test('should send the trace load ID if a trace is loaded', async () => {
      const policy = policyWithAdvancedAnalytics(true);
      let traceLoadId: TraceLoadId | undefined = undefined;
      const analytics = createAnalytics(
        () => policy,
        () => traceLoadId,
      );
      await analytics.initialize();
      // The new trace ends the interval that ran before it, which has no
      // trace load ID. Each interval runs long enough for one snapshot.
      vi.advanceTimersByTime(3000);
      traceLoadId = 'load-1' as TraceLoadId;
      analytics.activeTraceChanged();
      vi.advanceTimersByTime(3000);
      window.dispatchEvent(new Event('pagehide'));
      expect(usageEvents().map((e) => e.trace_load_id)).toEqual([
        undefined,
        'load-1',
      ]);
    });

    test('should send feature when present and omit it when absent', async () => {
      const policy = policyWithAdvancedAnalytics(true);
      const analytics = createAnalytics(() => policy);
      await analytics.initialize();

      const plainCmd = {id: 'plain', name: 'Plain', callback: () => {}};
      setOwner(plainCmd, 'org.kernel.Wattson');
      analytics.userRanCommand(plainCmd);

      const featureCmd = {
        id: 'featured',
        name: 'Featured',
        feature: featureName('estimates_tab'),
        callback: () => {},
      };
      setOwner(featureCmd, 'org.kernel.Wattson');
      analytics.userRanCommand(featureCmd);

      vi.advanceTimersByTime(1000);
      window.dispatchEvent(new Event('pagehide'));

      const events = usageEvents();
      expect(events).toContainEqual({
        report_id: expect.any(String),
        interval_ms: 1000,
        plugin: 'org.kernel.Wattson',
        screen_samples: 0,
        mouse_ms: 0,
        interactions: 1,
      });
      expect(events).toContainEqual({
        report_id: expect.any(String),
        interval_ms: 1000,
        plugin: 'org.kernel.Wattson',
        feature: 'estimates_tab',
        screen_samples: 0,
        mouse_ms: 0,
        interactions: 1,
      });
    });

    test('should send unattributed_hint with static pf-* class and strip PII', async () => {
      const policy = policyWithAdvancedAnalytics(true);
      const analytics = createAnalytics(() => policy);
      await analytics.initialize();

      const orphan = document.createElement('div');
      orphan.id = 'secret-id-999';
      orphan.className = 'arbitrary-class pf-unowned-overlay';
      orphan.setAttribute('aria-label', 'Confidential Label');
      orphan.textContent = 'Secret Trace Name';
      document.body.appendChild(orphan);
      window.location.hash =
        '#!/viewer?local_cache_key=secret-uuid&url=https://corp/secret.pb';
      try {
        for (const type of ['mousedown', 'mouseup']) {
          orphan.dispatchEvent(new MouseEvent(type, {bubbles: true}));
        }
        vi.advanceTimersByTime(1000);
        window.dispatchEvent(new Event('pagehide'));
      } finally {
        orphan.remove();
        window.location.hash = '';
      }

      expect(usageEvents()).toContainEqual({
        report_id: expect.any(String),
        interval_ms: 1000,
        plugin: 'unattributed',
        unattributed_hint: '/viewer .pf-unowned-overlay',
        screen_samples: 0,
        mouse_ms: 0,
        interactions: 1,
      });
    });

    test('should send nothing when the policy is off', async () => {
      const analytics = createAnalytics(() => POLICY_OFF);
      await analytics.initialize();
      vi.advanceTimersByTime(60_000);
      window.dispatchEvent(new Event('pagehide'));
      expect(usageEvents()).toEqual([]);
    });
  });

  describe('initialize', () => {
    beforeEach(() => {
      gtagGlobals.dataLayer = [];
    });

    test('should send a visit_id with every event', async () => {
      const analytics = createAnalytics(() => POLICY_OFF);
      await analytics.initialize();
      expect(gaConfig()?.visit_id).toMatch(
        /^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/,
      );
    });

    test('should give each visit a different visit_id', async () => {
      const first = createAnalytics(() => POLICY_OFF);
      await first.initialize();
      const firstVisitId = gaConfig()?.visit_id;

      gtagGlobals.dataLayer = [];
      const second = createAnalytics(() => POLICY_OFF);
      await second.initialize();
      expect(gaConfig()?.visit_id).not.toBe(firstVisitId);
    });
  });

  describe('logEvent', () => {
    beforeEach(() => {
      gtagGlobals.dataLayer = [];
    });

    test('should send a page view as an event named after the page', () => {
      const analytics = createAnalytics(() => POLICY_OFF);
      analytics.logEvent({kind: 'page_view', page: '/viewer'});
      expect(gaEvents()).toContainEqual([
        '/viewer',
        {event_category: 'User Actions'},
      ]);
    });

    test('should send an action with its category', () => {
      const analytics = createAnalytics(() => POLICY_OFF);
      analytics.logEvent({
        kind: 'action',
        category: 'Trace Actions',
        action: 'Download trace',
      });
      expect(gaEvents()).toContainEqual([
        'Download trace',
        {event_category: 'Trace Actions'},
      ]);
    });

    test('should send an action without a category', () => {
      const analytics = createAnalytics(() => POLICY_OFF);
      analytics.logEvent({kind: 'action', action: 'MyPlugin:Activated'});
      expect(gaEvents()).toContainEqual([
        'MyPlugin:Activated',
        {event_category: null},
      ]);
    });
  });

  describe('setIsInternalUser', () => {
    beforeEach(() => {
      gtagGlobals.dataLayer = [];
    });

    test("should set perfetto_is_internal_user to '1' for internal users", async () => {
      const analytics = createAnalytics(() => POLICY_OFF);
      analytics.setIsInternalUser(Promise.resolve(true));
      await analytics.initialize();
      expect(gaConfig()?.perfetto_is_internal_user).toBe('1');
    });

    test("should set perfetto_is_internal_user to '0' for external users", async () => {
      const analytics = createAnalytics(() => POLICY_OFF);
      analytics.setIsInternalUser(Promise.resolve(false));
      await analytics.initialize();
      expect(gaConfig()?.perfetto_is_internal_user).toBe('0');
    });

    test('should not start GA until the answer arrives', async () => {
      const analytics = createAnalytics(() => POLICY_OFF);
      const answer = defer<boolean>();
      analytics.setIsInternalUser(answer);
      const initialized = analytics.initialize();
      await Promise.resolve();
      expect(gaConfig()).toBeUndefined();

      answer.resolve(true);
      await initialized;
      expect(gaConfig()?.perfetto_is_internal_user).toBe('1');
    });
  });

  describe('setUserProperty', () => {
    beforeEach(() => {
      gtagGlobals.dataLayer = [];
    });

    function gaUserPropertyCalls(): Array<Record<string, unknown>> {
      return gtagGlobals.dataLayer
        .map((entry) => Array.from(entry))
        .filter(([command, target]) => {
          return command === 'set' && target === 'user_properties';
        })
        .map(([, , fields]) => fields as Record<string, unknown>);
    }

    test('enqueues user_properties before config and page_view when called before initialize()', async () => {
      const analytics = createAnalytics(() => POLICY_OFF);
      analytics.setUserProperty('perfetto_theme', 'dark');
      await analytics.initialize();

      const commands = gtagGlobals.dataLayer.map((entry) => {
        const [command, target] = Array.from(entry);
        return `${command}:${String(target)}`;
      });
      const setIdx = commands.indexOf('set:user_properties');
      const configIdx = commands.indexOf('config:G-TEST');
      const pageViewIdx = commands.indexOf('event:page_view');

      expect(setIdx).toBeGreaterThanOrEqual(0);
      expect(setIdx).toBeLessThan(configIdx);
      expect(configIdx).toBeLessThan(pageViewIdx);
      expect(gaUserPropertyCalls()).toEqual([{perfetto_theme: 'dark'}]);
    });

    test('updates user_properties after initialize() without sending an event', async () => {
      const analytics = createAnalytics(() => POLICY_OFF);
      analytics.setUserProperty('perfetto_theme', 'light');
      await analytics.initialize();
      const eventsBefore = gaEvents().length;

      analytics.setUserProperty('perfetto_theme', 'dark');

      expect(gaUserPropertyCalls()).toEqual([
        {perfetto_theme: 'light'},
        {perfetto_theme: 'dark'},
      ]);
      expect(gaEvents().length).toBe(eventsBefore);
    });

    test('is a no-op when analytics is disabled', () => {
      const analytics = initAnalytics(
        /* testingMode= */ false,
        /* embeddedMode= */ false,
        /* enable= */ false,
        /* analyticsId= */ 'G-TEST',
        () => POLICY_OFF,
        () => undefined,
      );
      analytics.setUserProperty('perfetto_theme', 'dark');
      expect(gtagGlobals.dataLayer).toEqual([]);
    });
  });
});
