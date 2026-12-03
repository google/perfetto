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
import type {Policy} from '../../public/policy';
import {createFakeTraceInfo} from '../fake_trace_impl';
import {
  type AdvancedAnalyticsEvent,
  type TraceLoadId,
  initAnalytics,
} from './analytics_impl';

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

const TRACE_LOADED: AdvancedAnalyticsEvent = {
  kind: 'trace_loaded',
  traceLoadId: 'load-1' as TraceLoadId,
  traceFormat: 'json+proto',
  traceSizeBucket: '100MB-1GB',
  loadMs: 8420,
};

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
  describe('logAdvancedEvent', () => {
    beforeEach(() => {
      gtagGlobals.dataLayer = [];
    });

    test('should send trace_loaded with its fields when the policy allows it', () => {
      const policy = policyWithAdvancedAnalytics(true);
      const analytics = initAnalytics(
        false,
        false,
        true,
        'G-TEST',
        () => policy,
      );
      analytics.logAdvancedEvent(TRACE_LOADED);
      expect(gaEvents()).toContainEqual([
        'trace_loaded',
        {
          trace_load_id: 'load-1',
          trace_format: 'json+proto',
          trace_size_bucket: '100MB-1GB',
          load_ms: 8420,
        },
      ]);
    });

    test('should send plugin_loaded with its fields when the policy allows it', () => {
      const policy = policyWithAdvancedAnalytics(true);
      const analytics = initAnalytics(
        false,
        false,
        true,
        'G-TEST',
        () => policy,
      );
      analytics.logAdvancedEvent({
        kind: 'plugin_loaded',
        traceLoadId: 'load-1' as TraceLoadId,
        plugin: 'dev.perfetto.Sched',
        loadMs: 312,
        hasTracks: true,
      });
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
      const analytics = initAnalytics(
        false,
        false,
        true,
        'G-TEST',
        () => POLICY_OFF,
      );
      analytics.logAdvancedEvent(TRACE_LOADED);
      expect(gaEvents()).toEqual([]);
    });

    test('should check the policy each time an event is logged', () => {
      let policy = POLICY_OFF;
      const analytics = initAnalytics(
        false,
        false,
        true,
        'G-TEST',
        () => policy,
      );
      analytics.logAdvancedEvent(TRACE_LOADED);
      expect(gaEvents()).toEqual([]);

      policy = policyWithAdvancedAnalytics(true);
      analytics.logAdvancedEvent(TRACE_LOADED);
      expect(gaEvents().map(([name]) => name)).toEqual(['trace_loaded']);
    });
  });

  describe('traceLoaded', () => {
    beforeEach(() => {
      gtagGlobals.dataLayer = [];
    });

    test('should send trace_loaded for the trace', () => {
      const policy = policyWithAdvancedAnalytics(true);
      const analytics = initAnalytics(
        false,
        false,
        true,
        'G-TEST',
        () => policy,
      );
      analytics.traceLoaded(
        {
          ...createFakeTraceInfo(),
          traceLoadId: 'load-1' as TraceLoadId,
          traceTypes: ['proto', 'json'],
          fileSizeBytes: 200e6,
        },
        8420,
      );
      expect(gaEvents()).toContainEqual([
        'trace_loaded',
        {
          trace_load_id: 'load-1',
          trace_format: 'json+proto',
          trace_size_bucket: '100MB-1GB',
          load_ms: 8420,
        },
      ]);
    });
  });

  describe('initialize', () => {
    beforeEach(() => {
      gtagGlobals.dataLayer = [];
    });

    test('should send a visit_id with every event', async () => {
      const analytics = initAnalytics(
        false,
        false,
        true,
        'G-TEST',
        () => POLICY_OFF,
      );
      await analytics.initialize();
      expect(gaConfig()?.visit_id).toMatch(
        /^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/,
      );
    });

    test('should give each visit a different visit_id', async () => {
      const first = initAnalytics(
        false,
        false,
        true,
        'G-TEST',
        () => POLICY_OFF,
      );
      await first.initialize();
      const firstVisitId = gaConfig()?.visit_id;

      gtagGlobals.dataLayer = [];
      const second = initAnalytics(
        false,
        false,
        true,
        'G-TEST',
        () => POLICY_OFF,
      );
      await second.initialize();
      expect(gaConfig()?.visit_id).not.toBe(firstVisitId);
    });
  });

  describe('logEvent', () => {
    beforeEach(() => {
      gtagGlobals.dataLayer = [];
    });

    test('should send a page view as an event named after the page', () => {
      const analytics = initAnalytics(
        false,
        false,
        true,
        'G-TEST',
        () => POLICY_OFF,
      );
      analytics.logEvent({kind: 'page_view', page: '/viewer'});
      expect(gaEvents()).toContainEqual([
        '/viewer',
        {event_category: 'User Actions'},
      ]);
    });

    test('should send an action with its category', () => {
      const analytics = initAnalytics(
        false,
        false,
        true,
        'G-TEST',
        () => POLICY_OFF,
      );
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
      const analytics = initAnalytics(
        false,
        false,
        true,
        'G-TEST',
        () => POLICY_OFF,
      );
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
      const analytics = initAnalytics(
        false,
        false,
        true,
        'G-TEST',
        () => POLICY_OFF,
      );
      analytics.setIsInternalUser(Promise.resolve(true));
      await analytics.initialize();
      expect(gaConfig()?.perfetto_is_internal_user).toBe('1');
    });

    test("should set perfetto_is_internal_user to '0' for external users", async () => {
      const analytics = initAnalytics(
        false,
        false,
        true,
        'G-TEST',
        () => POLICY_OFF,
      );
      analytics.setIsInternalUser(Promise.resolve(false));
      await analytics.initialize();
      expect(gaConfig()?.perfetto_is_internal_user).toBe('0');
    });

    test('should not start GA until the answer arrives', async () => {
      const analytics = initAnalytics(
        false,
        false,
        true,
        'G-TEST',
        () => POLICY_OFF,
      );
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
});
