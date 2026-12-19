// Copyright (C) 2020 The Android Open Source Project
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

import type {ErrorDetails} from '../../base/logging';
import {getCurrentChannel} from '../channels';
import {VERSION} from '../../virtual/version';
import {Router} from '../router';
import {assertUnreachable} from '../../base/assert';
import type {Brand} from '../../base/brand';
import type {FeatureName} from '../../base/feature_name';
import {uuidv4} from '../../base/uuid';
import type {Analytics, BasicAnalyticsEvent} from '../../public/analytics';
import type {Command} from '../../public/commands';
import type {Policy} from '../../public/policy';
import type {TraceInfoImpl} from '../trace_info_impl';
import type {TraceSource} from '../trace_source';
import {PluginLoadedReporter} from './plugin_loaded_reporter';
import {
  PluginUsageReporter,
  toPluginUsageEvents,
  type UsagePreview,
} from './plugin_usage_reporter';
import {
  buildTraceLoadedEvent,
  knownTraceSizeBytes,
  toSizeBucket,
  toTraceSourceKind,
} from './trace_loaded_reporter';

const PAGE_TITLE = 'no-page-title';

function isValidUrl(s: string) {
  let url;
  try {
    url = new URL(s);
  } catch {
    return false;
  }
  return url.protocol === 'http:' || url.protocol === 'https:';
}

function getReferrerOverride(): string | undefined {
  const route = Router.parseUrl(window.location.href);
  const referrer = route.args.referrer;
  if (referrer) {
    return referrer;
  } else {
    return undefined;
  }
}

// Get the referrer from either:
// - If present: the referrer argument if present
// - document.referrer
function getReferrer(): string {
  const referrer = getReferrerOverride();
  if (referrer) {
    if (isValidUrl(referrer)) {
      return referrer;
    } else {
      // Unclear if GA discards non-URL referrers. Lets try faking
      // a URL to test.
      const name = referrer.replaceAll('_', '-');
      return `https://${name}.example.com/converted_non_url_referrer`;
    }
  } else {
    return document.referrer.split('?')[0]!;
  }
}

// An event that only the analytics class sends, built by one reporter per kind
// of event from the facts the rest of core reports. These are only sent when
// Policy.useAdvancedAnalytics is on. Each kind of event has a unique `kind`,
// which is how code tells them apart.
export type AdvancedAnalyticsEvent =
  | TraceLoadedEvent
  | TraceLoadAbandonedEvent
  | PluginLoadedEvent
  | PluginUsageEvent;

// A random ID for one trace load, shared by all of its events.
export type TraceLoadId = Brand<string, 'TraceLoadId'>;

export function createTraceLoadId(): TraceLoadId {
  return uuidv4() as TraceLoadId;
}

// The size of a trace file, rounded to a coarse range. 'unknown' when the size
// isn't known in advance, e.g. for traces opened from a URL.
export type TraceSizeBucket =
  '<10MB' | '10-100MB' | '100MB-1GB' | '>1GB' | 'unknown';

// How a trace was supplied to the UI.
export type TraceSourceKind =
  'file' | 'url' | 'array_buffer' | 'http_rpc' | 'stream' | 'multiple_files';

// The coarse stage of an in-flight trace load, reported if the user closes the
// tab before the trace finishes loading.
export type TraceLoadStage = 'opening' | 'loading_trace' | 'loading_plugins';

// A trace finished loading.
export interface TraceLoadedEvent {
  readonly kind: 'trace_loaded';
  readonly traceLoadId: TraceLoadId;
  // The trace's types, sorted and joined with '+', e.g. 'json+proto'.
  readonly traceFormat: string;
  readonly traceSizeBucket: TraceSizeBucket;
  readonly traceSource: TraceSourceKind;
  readonly loadMs: number;
  // Wall-clock time spent waiting on the trace input stream (0 when no stream
  // was read, e.g. HTTP+RPC).
  readonly streamReadMs: number;
}

// The user closed or navigated away from the tab while a trace was still
// loading.
export interface TraceLoadAbandonedEvent {
  readonly kind: 'trace_load_abandoned';
  readonly traceLoadId: TraceLoadId;
  readonly stage: TraceLoadStage;
  readonly traceSource: TraceSourceKind;
  readonly traceSizeBucket: TraceSizeBucket;
  readonly elapsedMs: number;
}

// One plugin's part in a trace load.
export interface PluginLoadedEvent {
  readonly kind: 'plugin_loaded';
  readonly traceLoadId: TraceLoadId;
  readonly plugin: string;
  readonly loadMs: number;
  // Whether the plugin had registered at least one track at trace load time.
  readonly hasTracks: boolean;
}

// One owner's usage during one interval. The events of one interval share a
// report ID.
export interface PluginUsageEvent {
  readonly kind: 'plugin_usage';
  readonly reportId: string;
  // The trace that was open, if any.
  readonly traceLoadId?: TraceLoadId;
  readonly intervalMs: number;
  // A plugin ID, or 'core' or 'unattributed'.
  readonly plugin: string;
  // Optional sub-feature within the plugin, omitted when unlabeled.
  readonly feature?: FeatureName;
  // Static diagnostic hint (route prefix and/or `.pf-*` class), only set when
  // `plugin === 'unattributed'`.
  readonly unattributedHint?: string;
  // Usage statistics.
  readonly screenSamples: number;
  readonly mouseMs: number;
  readonly interactions: number;
}

// Interface exposed only to core (for the initialize method).
export interface AnalyticsInternal extends Analytics {
  addDimension(
    arg: {key: string; value: string} | Promise<{key: string; value: string}>,
  ): void;
  // Records whether the user is internal on every event. Must be called before
  // initialize(), which waits for the answer before it starts sending.
  setIsInternalUser(isInternalUser: Promise<boolean>): void;
  /**
   * Sets a GA4 user property that GA attaches to all subsequent events.
   * Safe to call before or after initialize().
   *
   * GA4 user properties are meant for a small set (max 25) of global user
   * preferences that are sticky across sessions (theme, keyboard layout, etc).
   * They're used to slice every event without needing JOINs. Do not add
   * plugin-specific settings or per-visit state here.
   */
  setUserProperty(name: string, value: string): void;
  initialize(): Promise<void>;

  // Facts about what happens in the UI. Core reports them here and analytics
  // decides what, if anything, to send: code outside core/analytics/ never
  // builds or sends an advanced event itself. Plugins can't reach these.

  // The active trace changed (a new trace became active, or the open trace was
  // closed). Ends the running usage interval so each report belongs to one
  // trace.
  activeTraceChanged(): void;

  // A trace load started. Tracked until traceLoaded() or traceLoadEnded() so
  // that closing the tab mid-load emits trace_load_abandoned.
  traceLoadStarted(traceLoadId: TraceLoadId, source: TraceSource): void;
  // The in-flight trace load advanced to a new stage. `sizeBytes`, when
  // provided, updates the trace size once it becomes known (for example, after
  // streaming a URL trace).
  traceLoadStageChanged(
    traceLoadId: TraceLoadId,
    stage: TraceLoadStage,
    sizeBytes?: number,
  ): void;
  // The in-flight trace load ended (completed or failed) and is no longer
  // tracked for abandonment.
  traceLoadEnded(traceLoadId: TraceLoadId): void;

  // A trace finished loading, `loadMs` after it started: every plugin's
  // onTraceLoad() is done. `streamReadMs` is how much of `loadMs` was spent
  // waiting on the trace input stream (0 when no stream was read, e.g.
  // HTTP+RPC). `pluginLoadTimesMs` is how long each plugin took, by plugin ID.
  // `pluginsWithTracks` are the plugins that registered at least one track.
  traceLoaded(
    traceInfo: TraceInfoImpl,
    loadMs: number,
    streamReadMs: number,
    pluginLoadTimesMs: ReadonlyMap<string, number>,
    pluginsWithTracks: ReadonlySet<string>,
  ): void;
  // A plugin registered a track for the trace with this ID.
  trackRegistered(traceLoadId: TraceLoadId, pluginId: string): void;
  // The user ran a command directly: with its hotkey or from the omnibox.
  // Commands run by other code (startup commands, macros, clicks) aren't
  // reported.
  userRanCommand(command: Command): void;

  // What the next usage report holds so far, for the debug overlay. Undefined
  // when usage isn't measured (the policy is off).
  usagePreview(): UsagePreview | undefined;
}

export function initAnalytics(
  testingMode: boolean,
  embeddedMode: boolean,
  enable: boolean,
  analyticsId: string | undefined,
  getPolicy: () => Policy,
  getCurrentTraceLoadId: () => TraceLoadId | undefined,
): AnalyticsInternal {
  // Skip analytics if the fragment has "testing=1", this is used by UI tests.
  // Skip analytics in embeddedMode since iFrames do not have the same access to
  // local storage.
  // Skip analytics if the user has disabled analytics.
  // Skip analytics if the embedder does not provide an analytics ID.
  if (analyticsId !== undefined && !testingMode && !embeddedMode && enable) {
    return new AnalyticsImpl(analyticsId, getPolicy, getCurrentTraceLoadId);
  }
  return new NullAnalytics();
}

const gtagGlobals = window as {} as {
  // eslint-disable-next-line @typescript-eslint/no-explicit-any
  dataLayer: any[];
  gtag: (command: string, event: string | Date, args?: {}) => void;
};

class NullAnalytics implements AnalyticsInternal {
  addDimension(
    _arg: {key: string; value: string} | Promise<{key: string; value: string}>,
  ) {}
  setIsInternalUser(_isInternalUser: Promise<boolean>) {}
  setUserProperty(_name: string, _value: string) {}
  async initialize() {}
  activeTraceChanged() {}
  traceLoadStarted(_traceLoadId: TraceLoadId, _source: TraceSource) {}
  traceLoadStageChanged(
    _traceLoadId: TraceLoadId,
    _stage: TraceLoadStage,
    _sizeBytes?: number,
  ) {}
  traceLoadEnded(_traceLoadId: TraceLoadId) {}
  traceLoaded(
    _traceInfo: TraceInfoImpl,
    _loadMs: number,
    _streamReadMs: number,
    _pluginLoadTimesMs: ReadonlyMap<string, number>,
    _pluginsWithTracks: ReadonlySet<string>,
  ) {}
  trackRegistered(_traceLoadId: TraceLoadId, _pluginId: string) {}
  userRanCommand(_command: Command) {}
  usagePreview() {
    return undefined;
  }
  logEvent(_event: BasicAnalyticsEvent) {}
  logError(_err: ErrorDetails) {}
  isEnabled(): boolean {
    return false;
  }
}

class AnalyticsImpl implements AnalyticsInternal {
  private initialized_ = false;
  private readonly analyticsId: string;
  private readonly getPolicy: () => Policy;
  private readonly getCurrentTraceLoadId: () => TraceLoadId | undefined;
  // A random ID for this visit: it's created when the UI loads and lasts until
  // the tab is closed or reloaded. Why not use GA's session ID? GA puts all of
  // a browser's tabs on the same site into one session, but we want to report
  // analytics per visit to one tab, that's why.
  private readonly visitId = uuidv4();
  private readonly dimensions: Array<Promise<{key: string; value: string}>> =
    [];
  // Sends the plugin_loaded events for the most recently loaded trace. Only
  // that trace's reporter is kept, so late tracks of a trace that has been
  // replaced by a newer one aren't reported.
  private pluginLoadedReporter?: PluginLoadedReporter;
  // Measures plugin usage, only while the policy allows advanced analytics.
  private usageReporter?: PluginUsageReporter;
  // Tracks the active in-flight trace load so pagehide can emit
  // trace_load_abandoned if the user leaves before loading finishes.
  private inFlightTraceLoad?: {
    readonly traceLoadId: TraceLoadId;
    readonly startMs: number;
    readonly traceSource: TraceSourceKind;
    stage: TraceLoadStage;
    sizeBytes?: number;
  };
  private readonly onPageHide = () => this.onTraceLoadAbandoned();

  constructor(
    analyticsId: string,
    getPolicy: () => Policy,
    getCurrentTraceLoadId: () => TraceLoadId | undefined,
  ) {
    this.analyticsId = analyticsId;
    this.getPolicy = getPolicy;
    this.getCurrentTraceLoadId = getCurrentTraceLoadId;
    // The code below is taken from the official Google Analytics docs [1] and
    // adapted to TypeScript. We have it here rather than as an inline script
    // in index.html (as suggested by GA's docs) because inline scripts don't
    // play nicely with the CSP policy, at least in Firefox (Firefox doesn't
    // support all CSP 3 features we use).
    // [1] https://developers.google.com/analytics/devguides/collection/gtagjs .
    // eslint-disable-next-line @typescript-eslint/strict-boolean-expressions
    gtagGlobals.dataLayer = gtagGlobals.dataLayer || [];

    // eslint-disable-next-line @typescript-eslint/no-explicit-any
    function gtagFunction(..._: any[]) {
      // This needs to be a function and not a lambda. |arguments| behaves
      // slightly differently in a lambda and breaks GA.
      gtagGlobals.dataLayer.push(arguments);
    }
    gtagGlobals.gtag = gtagFunction;
    gtagGlobals.gtag('js', new Date());
  }

  addDimension(
    arg: {key: string; value: string} | Promise<{key: string; value: string}>,
  ) {
    if (this.initialized_) {
      throw new Error('Cannot add analytics dimensions after initialization');
    }
    this.dimensions.push(Promise.resolve(arg));
  }

  // `isInternalUser` resolves once the policy has been updated with this
  // visit's answer, so usage measuring can follow the new policy.
  setIsInternalUser(isInternalUser: Promise<boolean>) {
    this.addDimension(
      isInternalUser.then((v) => ({
        key: 'perfetto_is_internal_user',
        value: v ? '1' : '0',
      })),
    );
    isInternalUser.then(
      () => this.updateUsageReporter(),
      // Without an answer, the policy doesn't change.
      () => {},
    );
  }

  setUserProperty(name: string, value: string) {
    gtagGlobals.gtag('set', 'user_properties', {[name]: value});
  }

  // It is fine to call updatePath() and log*() functions before initialize().
  // The gtag() function internally enqueues all requests into |dataLayer|.
  async initialize() {
    if (this.initialized_) return;
    this.initialized_ = true;
    // Until this visit's answer arrives, the policy follows the previous
    // visit's.
    this.updateUsageReporter();
    const script = document.createElement('script');
    script.src =
      'https://www.googletagmanager.com/gtag/js?id=' + this.analyticsId;
    script.defer = true;
    document.head.appendChild(script);
    const route = window.location.href;

    // Await all dimension promises and build a map of extra dimensions.
    const resolvedDimensions = await Promise.all(this.dimensions);
    const extraDimensions: Record<string, string> = {};
    for (const {key, value} of resolvedDimensions) {
      extraDimensions[key] = value;
    }

    console.log(`GA initialized. route=${route}`);
    // GA's recommendation for SPAs is to disable automatic page views and
    // manually send page_view events. See:
    // https://developers.google.com/analytics/devguides/collection/gtagjs/pages#manual_pageviews
    gtagGlobals.gtag('config', this.analyticsId, {
      allow_google_signals: false,
      anonymize_ip: true,
      page_location: route,
      // Referrer as a URL including query string override.
      page_referrer: getReferrer(),
      send_page_view: false,
      page_title: PAGE_TITLE,
      perfetto_version: VERSION,
      // Release channel (canary, stable, autopush)
      perfetto_channel: getCurrentChannel(),
      // Referrer *if overridden* via the query string else empty string.
      perfetto_referrer_override: getReferrerOverride() ?? '',
      visit_id: this.visitId,
      ...extraDimensions,
    });

    gtagGlobals.gtag('event', 'page_view', {
      page_path: route,
      page_title: PAGE_TITLE,
    });
  }

  logEvent(event: BasicAnalyticsEvent) {
    switch (event.kind) {
      case 'page_view':
        // Page views are sent as an event named after the page, rather than
        // as GA's own page_view event, so that existing reports keep working.
        gtagGlobals.gtag('event', event.page, {event_category: 'User Actions'});
        break;
      case 'action':
        gtagGlobals.gtag('event', event.action, {
          event_category: event.category ?? null,
        });
        break;
      default:
        assertUnreachable(event);
    }
  }

  activeTraceChanged() {
    this.usageReporter?.activeTraceChanged();
  }

  traceLoadStarted(traceLoadId: TraceLoadId, source: TraceSource) {
    this.clearInFlightTraceLoad();
    if (!this.getPolicy().useAdvancedAnalytics) return;
    this.inFlightTraceLoad = {
      traceLoadId,
      startMs: performance.now(),
      traceSource: toTraceSourceKind(source.type),
      stage: 'opening',
      sizeBytes: knownTraceSizeBytes(source),
    };
    window.addEventListener('pagehide', this.onPageHide);
  }

  traceLoadStageChanged(
    traceLoadId: TraceLoadId,
    stage: TraceLoadStage,
    sizeBytes?: number,
  ) {
    if (this.inFlightTraceLoad?.traceLoadId !== traceLoadId) return;
    this.inFlightTraceLoad.stage = stage;
    if (sizeBytes !== undefined) {
      this.inFlightTraceLoad.sizeBytes = sizeBytes;
    }
  }

  traceLoadEnded(traceLoadId: TraceLoadId) {
    if (this.inFlightTraceLoad?.traceLoadId !== traceLoadId) return;
    this.clearInFlightTraceLoad();
  }

  traceLoaded(
    traceInfo: TraceInfoImpl,
    loadMs: number,
    streamReadMs: number,
    pluginLoadTimesMs: ReadonlyMap<string, number>,
    pluginsWithTracks: ReadonlySet<string>,
  ) {
    this.traceLoadEnded(traceInfo.traceLoadId);
    this.logAdvancedEvent(
      buildTraceLoadedEvent(traceInfo, loadMs, streamReadMs),
    );
    this.pluginLoadedReporter = new PluginLoadedReporter(
      traceInfo.traceLoadId,
      (e) => this.logAdvancedEvent(e),
    );
    this.pluginLoadedReporter.reportLoad(pluginLoadTimesMs, pluginsWithTracks);
  }

  trackRegistered(traceLoadId: TraceLoadId, pluginId: string) {
    // Only the latest trace's reporter is kept: a track that a plugin of an
    // earlier, replaced trace registers now is dropped.
    if (this.pluginLoadedReporter?.traceLoadId !== traceLoadId) return;
    this.pluginLoadedReporter.onTrackRegistered(pluginId);
  }

  userRanCommand(command: Command) {
    this.usageReporter?.userRanCommand(command);
  }

  usagePreview(): UsagePreview | undefined {
    return this.usageReporter?.preview();
  }

  // Measures plugin usage while the policy allows advanced analytics, and
  // only then: with the policy off, nothing is listened for or measured. One
  // of the two places that check the policy (the other is logAdvancedEvent).
  private updateUsageReporter() {
    if (!this.initialized_) return;
    const allowed = this.getPolicy().useAdvancedAnalytics;
    if (allowed && this.usageReporter === undefined) {
      this.usageReporter = new PluginUsageReporter((report) => {
        for (const event of toPluginUsageEvents(report)) {
          this.logAdvancedEvent(event);
        }
      }, this.getCurrentTraceLoadId);
    } else if (!allowed) {
      if (this.usageReporter !== undefined) {
        this.usageReporter[Symbol.dispose]();
        this.usageReporter = undefined;
      }
      this.clearInFlightTraceLoad();
    }
  }

  private clearInFlightTraceLoad() {
    if (this.inFlightTraceLoad === undefined) return;
    this.inFlightTraceLoad = undefined;
    window.removeEventListener('pagehide', this.onPageHide);
  }

  private onTraceLoadAbandoned() {
    const inFlight = this.inFlightTraceLoad;
    if (inFlight === undefined) return;
    this.clearInFlightTraceLoad();
    this.logAdvancedEvent({
      kind: 'trace_load_abandoned',
      traceLoadId: inFlight.traceLoadId,
      stage: inFlight.stage,
      traceSource: inFlight.traceSource,
      traceSizeBucket: toSizeBucket(inFlight.sizeBytes),
      elapsedMs: Math.max(0, Math.round(performance.now() - inFlight.startMs)),
    });
  }

  // Sends an advanced event, but only if the policy allows advanced analytics
  // at the time of the call. Only this class sends advanced events.
  private logAdvancedEvent(event: AdvancedAnalyticsEvent) {
    // Only send advanced events if the policy allows them. The policy only
    // allows them for internal users (Googlers). See RFC 0053.
    // The policy is read on every call, as it can change when this visit's
    // internal-user answer arrives.
    if (!this.getPolicy().useAdvancedAnalytics) return;
    gtagGlobals.gtag('event', event.kind, toGoogleAnalyticsParams(event));
  }

  logError(err: ErrorDetails) {
    let stack = '';
    for (const entry of err.stack) {
      const shortLocation = entry.location.replace('frontend_bundle.js', '$');
      stack += `${entry.name}(${shortLocation}),`;
    }
    // Strip trailing ',' (works also for empty strings without extra checks).
    stack = stack.substring(0, stack.length - 1);

    gtagGlobals.gtag('event', 'exception', {
      description: err.message,
      error_type: err.errType,

      // As per GA4 all field are restrictred to 100 chars.
      // page_title is the only one restricted to 1000 chars and we use that for
      // the full crash report.
      page_location: `http://crash?/${encodeURI(stack)}`,
    });
  }

  isEnabled(): boolean {
    return true;
  }
}

// Converts an advanced event to GA parameters, in GA's snake_case naming.
function toGoogleAnalyticsParams(
  event: AdvancedAnalyticsEvent,
): Record<string, string | number> {
  switch (event.kind) {
    case 'trace_loaded':
      return {
        trace_load_id: event.traceLoadId,
        trace_format: event.traceFormat,
        trace_size_bucket: event.traceSizeBucket,
        trace_source: event.traceSource,
        load_ms: event.loadMs,
        stream_read_ms: event.streamReadMs,
      };
    case 'trace_load_abandoned':
      return {
        trace_load_id: event.traceLoadId,
        stage: event.stage,
        trace_source: event.traceSource,
        trace_size_bucket: event.traceSizeBucket,
        elapsed_ms: event.elapsedMs,
        transport_type: 'beacon',
      };
    case 'plugin_loaded':
      return {
        trace_load_id: event.traceLoadId,
        plugin: event.plugin,
        load_ms: event.loadMs,
        has_tracks: event.hasTracks ? 1 : 0,
      };
    case 'plugin_usage':
      return {
        report_id: event.reportId,
        // Left out before any trace is loaded.
        ...(event.traceLoadId !== undefined && {
          trace_load_id: event.traceLoadId,
        }),
        interval_ms: event.intervalMs,
        plugin: event.plugin,
        // Left out when no sub-feature label applies.
        ...(event.feature !== undefined && {
          feature: event.feature,
        }),
        // Left out unless plugin is 'unattributed' and a hint was captured.
        ...(event.unattributedHint !== undefined && {
          unattributed_hint: event.unattributedHint,
        }),
        screen_samples: event.screenSamples,
        mouse_ms: event.mouseMs,
        interactions: event.interactions,
      };
    default:
      assertUnreachable(event);
  }
}
