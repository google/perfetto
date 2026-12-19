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

import {DisposableStack} from '../../base/disposable_stack';
import {uuidv4} from '../../base/uuid';
import type {Command} from '../../public/commands';
import {
  type Attribution,
  attributionKey,
  getOwner,
  parseAttributionKey,
  UNATTRIBUTED,
} from '../ownership';
import {ScreenSnapshot} from '../screen_share/screen_snapshot';
import type {PluginUsageEvent, TraceLoadId} from './analytics_impl';
import {Clicks} from './plugin_usage/clicks';
import {IntervalController} from './plugin_usage/interval_controller';
import {MouseActivity} from './plugin_usage/mouse_activity';
import {
  extractStaticRoutePrefix,
  formatUnattributedHint,
  hintHasPfClass,
  sampleUnattributedScreenHint,
} from './plugin_usage/unattributed_hint';
import {type UsageCounts, UsageTotals} from './plugin_usage/usage_totals';

// How often the screen is measured while an interval runs.
export const SNAPSHOT_PERIOD_MS = 5000;

// The usage of each owner during one interval.
export interface UsageReport {
  // A random ID shared by all of the report's events.
  readonly reportId: string;
  // The trace that was open when the interval started, if any.
  readonly traceLoadId?: TraceLoadId;
  readonly intervalDurationMs: number;
  readonly counts: ReadonlyMap<string, UsageCounts>;
  // Static diagnostic hint (route prefix and/or `.pf-*` class) captured when
  // unattributed usage occurred in this interval.
  readonly unattributedHint?: string;
}

// What the next report holds so far, for the debug overlay.
export interface UsagePreview {
  // How long the running interval has run, or undefined if none is running.
  readonly elapsedMs?: number;
  // The trace that was open when the interval started, if any.
  readonly traceLoadId?: TraceLoadId;
  readonly counts: ReadonlyMap<string, UsageCounts>;
}

// Turns a report into its plugin_usage events: one per attributed owner or
// (owner, feature) pair with some usage, all sharing the report's ID.
export function toPluginUsageEvents(report: UsageReport): PluginUsageEvent[] {
  return Array.from(report.counts, ([key, counts]) => {
    const {owner, feature} = parseAttributionKey(key);
    return {
      kind: 'plugin_usage',
      reportId: report.reportId,
      traceLoadId: report.traceLoadId,
      intervalMs: report.intervalDurationMs,
      plugin: owner,
      ...(feature !== undefined && {feature}),
      ...(owner === UNATTRIBUTED &&
        report.unattributedHint !== undefined && {
          unattributedHint: report.unattributedHint,
        }),
      screenSamples: counts.screenSamples,
      mouseMs: counts.mouseMs,
      interactions: counts.interactions,
    };
  });
}

export interface ScreenMeasurement {
  readonly shares: ReadonlyMap<string, number>;
  readonly unattributedHint?: string;
}

type MeasureScreen = () => ScreenMeasurement;

function defaultMeasureScreen(): ScreenMeasurement {
  const snapshot = ScreenSnapshot.take();
  const shares = snapshot.computeShares();
  const unattributedHint =
    (shares.get(UNATTRIBUTED) ?? 0) > 0
      ? sampleUnattributedScreenHint(snapshot)
      : undefined;
  return {shares, unattributedHint};
}

// Measures how much each owner (plugin or core) is used and delivers a
// `UsageReport` to `onReport` whenever a reporting interval ends.
//
// Once constructed, the reporter runs continuously until `[Symbol.dispose]()`
// is called. While an interval is active, it samples screen share every
// SNAPSHOT_PERIOD_MS (each snapshot distributes 1000 samples in proportion to
// visible area), tracks mouse activity and clicks, and records user-triggered
// commands. Disposing stops all listeners and timers and drops the in-flight
// interval without calling `onReport`.
export class PluginUsageReporter implements Disposable {
  private readonly trash = new DisposableStack();
  private totals = new UsageTotals();
  private readonly intervals: IntervalController;
  private snapshotTimer?: ReturnType<typeof setTimeout>;
  // The trace that was open when the running interval started.
  private intervalTraceLoadId?: TraceLoadId;
  // Static hint captured for unattributed usage in the running interval.
  private unattributedHint?: string;

  constructor(
    private readonly onReport: (report: UsageReport) => void,
    // Reads the trace load ID of the currently active trace, if any.
    private readonly getTraceLoadId: () => TraceLoadId | undefined,
    // Optional seam for tests.
    private readonly measureScreen: MeasureScreen = defaultMeasureScreen,
  ) {
    // First, start the interval controller, which tells us when to start and
    // end intervals (created first so it sees input before the trackers).
    this.intervals = this.trash.use(
      new IntervalController({
        onIntervalStart: () => this.onIntervalStart(),
        onIntervalEnd: (durationMs) => this.onIntervalEnd(durationMs),
      }),
    );
    // Then start the usage trackers for each activity type.
    this.trash.use(
      new MouseActivity((attr, ms, hint) => {
        this.totals.addMouseMs(attributionKey(attr), ms);
        this.recordUnattributedHint(hint);
      }),
    );
    this.trash.use(
      new Clicks((attr, hint) => {
        this.totals.addInteraction(attributionKey(attr));
        this.recordUnattributedHint(hint);
      }),
    );
    this.trash.defer(() => clearTimeout(this.snapshotTimer));
  }

  // The active trace changed (opened or closed): end the running interval so
  // each report belongs to one trace.
  activeTraceChanged(): void {
    this.intervals.restart();
  }

  // The user ran a command with its hotkey or from the omnibox: one
  // interaction for the command's owner (and optional feature).
  userRanCommand(command: Command): void {
    const owner = getOwner(command);
    const attr: Attribution =
      owner !== undefined
        ? {owner, feature: command.feature}
        : {owner: UNATTRIBUTED};
    this.totals.addInteraction(attributionKey(attr));
    if (owner === undefined) {
      this.recordUnattributedHint(
        formatUnattributedHint(
          undefined,
          extractStaticRoutePrefix(window.location.hash),
        ),
      );
    }
  }

  // What the running interval's report holds so far.
  preview(): UsagePreview {
    return {
      elapsedMs: this.intervals.elapsedMs,
      traceLoadId: this.intervalTraceLoadId,
      counts: new Map(this.totals.counts),
    };
  }

  // Stops measuring. The running interval is dropped without a report.
  [Symbol.dispose](): void {
    this.trash.dispose();
  }

  private onIntervalStart(): void {
    this.intervalTraceLoadId = this.getTraceLoadId();
    this.totals = new UsageTotals();
    this.unattributedHint = undefined;
    // The first snapshot comes after a random part of the period, then one
    // every period. That way an interval of any length gets, on average,
    // exactly one snapshot per period. Starting with a snapshot would give
    // short intervals one too many, and dashboards add samples across
    // reports.
    this.scheduleSnapshot(Math.random() * SNAPSHOT_PERIOD_MS);
  }

  private onIntervalEnd(durationMs: number): void {
    clearTimeout(this.snapshotTimer);
    this.snapshotTimer = undefined;
    const completed = this.totals;
    const unattributedHint = this.unattributedHint;
    this.totals = new UsageTotals();
    this.unattributedHint = undefined;
    this.onReport({
      reportId: uuidv4(),
      traceLoadId: this.intervalTraceLoadId,
      intervalDurationMs: Math.round(durationMs),
      counts: completed.counts,
      ...(unattributedHint !== undefined && {unattributedHint}),
    });
  }

  private recordUnattributedHint(hint: string | undefined): void {
    if (hint === undefined) return;
    if (
      this.unattributedHint === undefined ||
      (!hintHasPfClass(this.unattributedHint) && hintHasPfClass(hint))
    ) {
      this.unattributedHint = hint;
    }
  }

  private scheduleSnapshot(delayMs: number): void {
    this.snapshotTimer = setTimeout(() => {
      const {shares, unattributedHint} = this.measureScreen();
      for (const [owner, samples] of shares) {
        this.totals.addScreenSamples(owner, samples);
      }
      this.recordUnattributedHint(unattributedHint);
      this.scheduleSnapshot(SNAPSHOT_PERIOD_MS);
    }, delayMs);
  }
}
