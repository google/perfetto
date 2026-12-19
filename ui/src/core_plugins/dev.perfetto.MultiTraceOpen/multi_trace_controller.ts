// Copyright (C) 2023 The Android Open Source Project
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

import type {
  ClockName,
  FileAnalysis,
  FileMergeConfig,
  TraceFile,
  TraceFileAnalyzed,
  TraceTimeConfig,
} from './multi_trace_types';
import {
  BUILTIN_CLOCKS,
  CLOCK_REALTIME_ID,
  defaultFileMergeConfig,
  parseOffsetNs,
} from './multi_trace_types';
import {Duration} from '../../base/time';
import {uuidv4} from '../../base/uuid';
import {getErrorMessage as toErrorMessage} from '../../base/errors';
import type {AlignmentVerdict, TraceAnalyzer} from './trace_analyzer';
import type {MergeFile} from './merge_manifest';
import {
  buildManifestFile,
  isTrivialManifest,
  manifestToJson,
} from './merge_manifest';

function getErrorMessage(e: unknown): string {
  const err = toErrorMessage(e);
  if (err.includes('(ERR:fmt)')) {
    return `The file opened doesn't look like a Perfetto trace or any other supported trace format.`;
  }
  return err;
}

// A trace's single real (builtin) clock, if it has exactly one; undefined for a
// clockless trace or one exposing several clocks. Used as the default reference
// clock when a manual offset targets this trace.
function soleRealClock(trace: TraceFile): ClockName | undefined {
  if (trace.status !== 'analyzed') return undefined;
  const ids = trace.analysis.builtinClockIds ?? [];
  if (ids.length !== 1) return undefined;
  return BUILTIN_CLOCKS.find((c) => c.id === ids[0])?.name;
}

// The builtin clock a trace's timeline (and its startTs) is in; undefined for
// a clockless trace.
function timelineClock(trace: TraceFile): ClockName | undefined {
  if (trace.status !== 'analyzed') return undefined;
  const id = trace.analysis.traceTimeClockId;
  if (id === undefined) return soleRealClock(trace);
  return BUILTIN_CLOCKS.find((c) => c.id === id)?.name;
}

// `merge` combines traces captured during the same run on one timeline;
// `overlay` places traces from separate runs on one timeline aligned by start.
export type OpenMode = 'merge' | 'overlay';

// Non-blocking warning surfaced when the analyzed traces look mismatched with
// the active tab (e.g. non-overlapping runs in `merge`, or overlapping runs in
// `overlay`) or likely belong on different machines.
export interface AlignmentWarning {
  readonly kind:
    'different-boot-or-device' | 'non-overlapping' | 'overlapping-in-overlay';
  readonly message: string;
  readonly suggestedMode?: OpenMode;
}

interface TimeRange {
  readonly start: bigint;
  readonly end: bigint;
}

// Allow generous NTP drift when comparing (REALTIME - BOOTTIME) across traces
// assigned to the same machine.
const BOOT_EPOCH_TOLERANCE_NS = 10_000_000_000n;
// Ignore tiny gaps between traces when checking whether a `merge` set overlaps.
const NON_OVERLAP_GAP_NS = 1_000_000_000n;

function absBigInt(n: bigint): bigint {
  return n < 0n ? -n : n;
}

function realtimeBounds(trace: TraceFileAnalyzed): TimeRange | undefined {
  const {startTs, endTs, realtimeOffsetNs, traceTimeClockId} = trace.analysis;
  if (startTs === undefined || endTs === undefined || endTs < startTs) {
    return undefined;
  }
  if (realtimeOffsetNs !== undefined) {
    return {start: startTs + realtimeOffsetNs, end: endTs + realtimeOffsetNs};
  }
  if (traceTimeClockId === CLOCK_REALTIME_ID) {
    return {start: startTs, end: endTs};
  }
  return undefined;
}

function rangeGapNs(a: TimeRange, b: TimeRange): bigint {
  if (a.end < b.start) return b.start - a.end;
  if (b.end < a.start) return a.start - b.end;
  return 0n;
}

// perfetto_manifest_reader.cc parses offset_ns as int64_t and rejects INT64_MIN.
const MIN_OFFSET_NS = -(1n << 63n) + 1n;
const MAX_OFFSET_NS = (1n << 63n) - 1n;

function isOffsetOutOfRange(offset: bigint): boolean {
  return offset < MIN_OFFSET_NS || offset > MAX_OFFSET_NS;
}

function sortRanges(ranges: ReadonlyArray<TimeRange>): TimeRange[] {
  return [...ranges].sort((a, b) =>
    a.start < b.start ? -1 : a.start > b.start ? 1 : 0,
  );
}

// Largest gap between consecutive connected components of `ranges`, or 0n when
// all intervals form a single overlapping span (or fewer than 2 ranges exist).
function maxDisconnectedGapNs(ranges: ReadonlyArray<TimeRange>): bigint {
  if (ranges.length < 2) return 0n;
  const sorted = sortRanges(ranges);
  let maxEnd = sorted[0]!.end;
  let maxGap = 0n;
  for (let i = 1; i < sorted.length; i++) {
    const cur = sorted[i]!;
    if (cur.start > maxEnd) {
      const gap = cur.start - maxEnd;
      if (gap > maxGap) maxGap = gap;
    }
    if (cur.end > maxEnd) maxEnd = cur.end;
  }
  return maxGap;
}

function hasOverlap(ranges: ReadonlyArray<TimeRange>): boolean {
  if (ranges.length < 2) return false;
  const sorted = sortRanges(ranges);
  let maxEnd = sorted[0]!.end;
  for (let i = 1; i < sorted.length; i++) {
    const cur = sorted[i]!;
    if (cur.start < maxEnd) return true;
    if (cur.end > maxEnd) maxEnd = cur.end;
  }
  return false;
}

// A user-defined machine in the shared registry.
export interface MachineEntry {
  readonly id: number;
  readonly name: string;
}

// The possible error states for the modal, used to show a helpful message
// to the user and disable the "Open Traces" button.
export type LoadingError =
  'NO_TRACES' | 'DUPLICATE_NAMES' | 'ANALYZING' | 'TRACE_ERROR';

// Minimum spacing between auto-run alignment dry-runs. The first change after a
// quiet period checks immediately (leading edge); rapid follow-ups coalesce
// into one trailing check this long after the last change.
const CHECK_DEBOUNCE_MS = 1500;

/**
 * The controller for the multi-trace modal.
 * This class manages the state of the traces and their analysis.
 */
export class MultiTraceController {
  private _traces: TraceFile[] = [];
  // Per-file merge configuration, keyed by trace uuid. Absent => default.
  private _configByUuid = new Map<string, FileMergeConfig>();
  // Shared, user-defined machines a single-machine file can be assigned to.
  // Files reference these by id (config.machineId); the name is resolved here
  // so renaming a machine propagates to every file using it.
  private _machines: ReadonlyArray<MachineEntry> = [];
  private _nextMachineId = 1;
  private _traceTime: TraceTimeConfig = {};
  // User-chosen baseline trace for all-private sets; undefined => first file.
  private _anchorUuid?: string;
  private _mode: OpenMode = 'merge';
  // User-chosen baseline in overlay mode; undefined => first file.
  private _overlayBaselineUuid?: string;
  // The last whole-set alignment verdict; cleared whenever the config changes.
  private _verdict?: AlignmentVerdict;
  private _checking = false;
  // Bumped on every config change; lets checkAlignment drop a stale result.
  private _generation = 0;
  // Pending debounced auto-check; cancelled and rescheduled on each change.
  private _checkTimer?: ReturnType<typeof setTimeout>;
  // When the last auto-check started, to space out leading-edge checks.
  private _lastCheckStart = 0;
  private traceAnalyzer: TraceAnalyzer;
  private onStateChanged: () => void;
  private onAnalysisStarted?: (traceUuid: string) => void;
  private onAnalysisCompleted?: (traceUuid: string) => void;

  constructor(
    traceAnalyzer: TraceAnalyzer,
    onStateChanged: () => void,
    onAnalysisStarted?: (traceUuid: string) => void,
    onAnalysisCompleted?: (traceUuid: string) => void,
  ) {
    this.traceAnalyzer = traceAnalyzer;
    this.onStateChanged = onStateChanged;
    this.onAnalysisStarted = onAnalysisStarted;
    this.onAnalysisCompleted = onAnalysisCompleted;
  }

  // Test-only method to set traces directly
  setTracesForTesting(traces: TraceFile[]) {
    this._traces = [...traces];
  }

  get traces(): ReadonlyArray<TraceFile> {
    return this._traces;
  }

  get isOpeningAllowed(): boolean {
    return this.getLoadingError() === undefined;
  }

  getLoadingError(): LoadingError | undefined {
    if (this.traces.length === 0) {
      return 'NO_TRACES';
    }
    // Manifest and tar both key on file.name; duplicates would collide.
    if (this.hasDuplicateNames()) {
      return 'DUPLICATE_NAMES';
    }
    if (this.isAnalyzing()) {
      return 'ANALYZING';
    }
    if (this.hasErrors()) {
      return 'TRACE_ERROR';
    }
    return undefined;
  }

  private hasDuplicateNames(): boolean {
    const names = this._traces.map((t) => t.file.name);
    return new Set(names).size !== names.length;
  }

  addFiles(files: ReadonlyArray<File>) {
    for (const file of files) {
      const trace: TraceFile = {
        uuid: uuidv4(),
        file: file,
        status: 'not-analyzed',
      };
      this._traces.push(trace);
      this.analyzeTrace(trace);
    }
    this.invalidate();
  }

  removeTrace(uuid: string) {
    const index = this._traces.findIndex((t) => t.uuid === uuid);
    if (index !== -1) {
      this._traces.splice(index, 1);
      this._configByUuid.delete(uuid);
      this.invalidate();
    }
  }

  get traceTime(): Readonly<TraceTimeConfig> {
    return this._traceTime;
  }

  setTraceTimeClock(clock: ClockName | undefined) {
    this._traceTime = {...this._traceTime, clock};
    this.invalidate();
  }

  getConfig(uuid: string): FileMergeConfig {
    return this._configByUuid.get(uuid) ?? defaultFileMergeConfig();
  }

  updateConfig(uuid: string, patch: Partial<FileMergeConfig>) {
    const next = {...this.getConfig(uuid), ...patch};
    this._configByUuid.set(uuid, next);
    this.invalidate();
  }

  // The shared machine registry single-machine files pick from.
  get machines(): ReadonlyArray<MachineEntry> {
    return this._machines;
  }

  // Creates a machine (default-named so it never shows as blank) and returns
  // its id for the caller to assign to a file.
  addMachine(): number {
    const id = this._nextMachineId++;
    this._machines = [...this._machines, {id, name: `Machine ${id}`}];
    this.invalidate();
    return id;
  }

  renameMachine(id: number, name: string) {
    this._machines = this._machines.map((mm) =>
      mm.id === id ? {id, name} : mm,
    );
    this.invalidate();
  }

  // The resolved (trimmed, non-empty) machine name a file is assigned to, or
  // undefined for the host machine / an unnamed registry entry.
  machineNameForTrace(uuid: string): string | undefined {
    const {machineId} = this.getConfig(uuid);
    if (machineId === undefined) {
      return undefined;
    }
    const name = this._machines.find((mm) => mm.id === machineId)?.name.trim();
    return name !== undefined && name.length > 0 ? name : undefined;
  }

  // The baseline trace a manual offset is measured against: the first ordered
  // trace (the trace-time master). Its name labels the offset control.
  baselineName(uuid: string): string | undefined {
    const baseline = this.orderedTraces()[0];
    return baseline !== undefined && baseline.uuid !== uuid
      ? baseline.file.name
      : undefined;
  }

  // The offset that moves |uuid|'s first event onto the baseline's, for `start`
  // alignment and overlay mode. Kept as bigint to preserve full nanosecond
  // precision across large deltas (e.g. REALTIME vs BOOTTIME). Undefined for
  // the baseline itself or if either start is unknown.
  startOffsetNs(uuid: string): bigint | undefined {
    const baseline = this.orderedTraces()[0];
    const trace = this._traces.find((t) => t.uuid === uuid);
    if (
      baseline === undefined ||
      trace === undefined ||
      baseline.uuid === uuid ||
      baseline.status !== 'analyzed' ||
      trace.status !== 'analyzed' ||
      baseline.analysis.startTs === undefined ||
      trace.analysis.startTs === undefined
    ) {
      return undefined;
    }
    return baseline.analysis.startTs - trace.analysis.startTs;
  }

  // The offset (ns) a file is shifted by: typed for `manual`, derived for
  // `start`, undefined for `auto`.
  private effectiveOffsetNs(uuid: string): number | bigint | undefined {
    const config = this.getConfig(uuid);
    switch (config.alignMode) {
      case 'manual':
        return parseOffsetNs(config.offsetText);
      case 'start':
        return this.startOffsetNs(uuid);
      case 'auto':
        return undefined;
    }
  }

  // The {file, clock} a manual offset syncs to: the baseline's path and its sole
  // real clock (omitted when the baseline is clockless, so the importer
  // resolves it). Undefined when |uuid| is itself the baseline.
  private baselineReference(
    uuid: string,
  ): {file: string; clock?: ClockName} | undefined {
    const baseline = this.orderedTraces()[0];
    if (baseline === undefined || baseline.uuid === uuid) {
      return undefined;
    }
    return {file: baseline.file.name, clock: soleRealClock(baseline)};
  }

  // A message for the status line when the config has an entry the user must fix
  // before opening. Undefined when every entry is well-formed. Covers a manual
  // offset that isn't a whole number, and an offset between two traces that
  // share a machine (an offset relates two distinct clocks, so the offset file
  // must be on its own machine, else the importer rejects the self-relation).
  configError(): string | undefined {
    if (this._mode === 'overlay') {
      return this.overlayError();
    }
    for (const trace of this._traces) {
      const config = this.getConfig(trace.uuid);
      const text = config.offsetText?.trim() ?? '';
      if (
        config.alignMode === 'manual' &&
        text.length > 0 &&
        parseOffsetNs(text) === undefined
      ) {
        return `Enter a whole number of nanoseconds for ${trace.file.name}'s offset.`;
      }
    }
    const baseline = this.orderedTraces()[0];
    if (baseline !== undefined) {
      for (const trace of this._traces) {
        if (
          this.getConfig(trace.uuid).alignMode === 'start' &&
          trace.uuid !== baseline.uuid
        ) {
          const offset = this.startOffsetNs(trace.uuid);
          if (offset === undefined) {
            return (
              `Could not find when ${trace.file.name} or ` +
              `${baseline.file.name} starts, so they can't be lined up by start.`
            );
          }
          if (isOffsetOutOfRange(offset)) {
            return (
              `${trace.file.name} and ${baseline.file.name} start too far ` +
              'apart to align in nanoseconds.'
            );
          }
        }
      }
      const baselineMachine = this.machineNameForTrace(baseline.uuid);
      for (const trace of this._traces) {
        if (
          trace.uuid !== baseline.uuid &&
          this.effectiveOffsetNs(trace.uuid) !== undefined &&
          // A clockless file pins a distinct private clock, so it may share a
          // machine; a real-clock file would relate its clock to itself.
          soleRealClock(trace) !== undefined &&
          this.machineNameForTrace(trace.uuid) === baselineMachine
        ) {
          return (
            `${trace.file.name} has an offset but shares a machine with ` +
            `${baseline.file.name}. An offset relates two different clocks, ` +
            `so put ${trace.file.name} on its own machine.`
          );
        }
      }
    }
    return undefined;
  }

  private analyzedAnalyses(): FileAnalysis[] {
    return this._traces
      .filter((t): t is TraceFileAnalyzed => t.status === 'analyzed')
      .map((t) => t.analysis);
  }

  private allAnalyzed(): boolean {
    return (
      this._traces.length > 0 &&
      this._traces.every((t) => t.status === 'analyzed')
    );
  }

  private allPrivateClock(): boolean {
    return this.analyzedAnalyses().every((a) => a.privateClockOnly === true);
  }

  // Run after any trace-set or config change. The clock is reconciled only once
  // analysis settles, else adding a file would transiently wipe the choice.
  private invalidate() {
    this._generation++;
    this._verdict = undefined;
    if (
      this.allAnalyzed() &&
      this._traceTime.clock !== undefined &&
      !this.availableTraceTimeOptions().includes(this._traceTime.clock)
    ) {
      this._traceTime = {...this._traceTime, clock: undefined};
    }
    if (
      this._anchorUuid !== undefined &&
      !this._traces.some((t) => t.uuid === this._anchorUuid)
    ) {
      this._anchorUuid = undefined;
    }
    this.scheduleCheck();
    this.onStateChanged();
  }

  // Keep the alignment status current without a manual button. The first change
  // after a quiet period checks immediately; bursts coalesce into one trailing
  // check. Only runs once the set is openable.
  private scheduleCheck() {
    if (this._checkTimer !== undefined) {
      clearTimeout(this._checkTimer);
      this._checkTimer = undefined;
    }
    if (
      this.getLoadingError() !== undefined ||
      this.configError() !== undefined
    ) {
      return;
    }
    const sinceLast = Date.now() - this._lastCheckStart;
    if (!this._checking && sinceLast >= CHECK_DEBOUNCE_MS) {
      this.runCheck();
      return;
    }
    const wait = this._checking
      ? CHECK_DEBOUNCE_MS
      : CHECK_DEBOUNCE_MS - sinceLast;
    this._checkTimer = setTimeout(
      () => {
        this._checkTimer = undefined;
        this.runCheck();
      },
      Math.max(0, wait),
    );
  }

  private runCheck() {
    this._lastCheckStart = Date.now();
    void this.checkAlignment();
  }

  // Empty unless there are >=2 real clocks to choose between; with one (or
  // none) everything aligns to that single domain and the choice is moot.
  availableTraceTimeOptions(): ReadonlyArray<ClockName> {
    if (this._traces.length < 2 || !this.allAnalyzed()) {
      return [];
    }
    const ids = new Set<number>();
    for (const a of this.analyzedAnalyses()) {
      for (const id of a.builtinClockIds ?? []) {
        ids.add(id);
      }
    }
    const present = BUILTIN_CLOCKS.filter((c) => ids.has(c.id)).map(
      (c) => c.name,
    );
    return present.length >= 2 ? present : [];
  }

  // The baseline trace for an all-private set (user's choice, else the first);
  // undefined when a real clock anchors instead.
  referenceTraceUuid(): string | undefined {
    if (
      this._traces.length < 2 ||
      !this.allAnalyzed() ||
      !this.allPrivateClock()
    ) {
      return undefined;
    }
    if (
      this._anchorUuid !== undefined &&
      this._traces.some((t) => t.uuid === this._anchorUuid)
    ) {
      return this._anchorUuid;
    }
    return this._traces[0]?.uuid;
  }

  setAnchor(uuid: string) {
    this._anchorUuid = uuid;
    this.invalidate();
  }

  get mode(): OpenMode {
    return this._mode;
  }

  setMode(mode: OpenMode) {
    if (mode !== this._mode) {
      this._mode = mode;
      this.invalidate();
    }
  }

  // The trace every other one is lined up with in overlay mode.
  overlayBaselineUuid(): string | undefined {
    if (
      this._overlayBaselineUuid !== undefined &&
      this._traces.some((t) => t.uuid === this._overlayBaselineUuid)
    ) {
      return this._overlayBaselineUuid;
    }
    return this._traces[0]?.uuid;
  }

  setOverlayBaseline(uuid: string) {
    this._overlayBaselineUuid = uuid;
    this.invalidate();
  }

  get alignmentVerdict(): AlignmentVerdict | undefined {
    return this._verdict;
  }

  get isCheckingAlignment(): boolean {
    return this._checking;
  }

  async checkAlignment() {
    if (this._traces.length === 0 || this._checking) {
      return;
    }
    this._checking = true;
    this._verdict = undefined;
    this.onStateChanged();
    const gen = this._generation;
    try {
      const verdict = await this.traceAnalyzer.analyzeMergedAlignment(
        this.getMergeFileList(),
      );
      if (gen === this._generation) {
        this._verdict = verdict;
      }
    } catch (e) {
      if (gen === this._generation) {
        this._verdict = {
          ok: false,
          droppedEvents: 0,
          validationError: getErrorMessage(e),
        };
      }
    } finally {
      this._checking = false;
      this.onStateChanged();
      // A change landed mid-run: its result was dropped, so check again for it.
      if (gen !== this._generation) {
        this.scheduleCheck();
      }
    }
  }

  // Baseline first: TraceProcessor makes the first trace the trace-time master.
  private orderedTraces(): TraceFile[] {
    const ref =
      this._mode === 'overlay'
        ? this.overlayBaselineUuid()
        : this.referenceTraceUuid();
    const idx =
      ref === undefined ? -1 : this._traces.findIndex((t) => t.uuid === ref);
    if (idx <= 0) {
      return this._traces;
    }
    const copy = [...this._traces];
    const [anchor] = copy.splice(idx, 1);
    return [anchor!, ...copy];
  }

  private mergeFiles(): MergeFile[] {
    if (this._mode === 'overlay') {
      return this.overlayFiles();
    }
    return this.orderedTraces().map((t) => {
      const config = this.getConfig(t.uuid);
      // `start` is serialized as a manual offset.
      const alignMode =
        config.alignMode === 'start' ? 'manual' : config.alignMode;
      return {
        path: t.file.name,
        alignMode,
        offsetNs: this.effectiveOffsetNs(t.uuid),
        // Relate this file's own clock (if it has one) to the baseline; a
        // clockless file leaves it undefined so its private clock is pinned.
        sourceClock: soleRealClock(t),
        reference:
          alignMode === 'manual' ? this.baselineReference(t.uuid) : undefined,
        machineName: this.machineNameForTrace(t.uuid),
        machines: config.machines,
      };
    });
  }

  // Every trace on its own machine named after its file, so each run's tracks
  // stay apart and are labelled by file; all but the baseline are offset so
  // they start with it.
  // The offset relates each file's timeline clock, the one its start was
  // measured in, to the baseline's; other clocks follow via their snapshots.
  private overlayFiles(): MergeFile[] {
    const ordered = this.orderedTraces();
    const baseline = ordered[0];
    const baselineClock =
      baseline === undefined ? undefined : timelineClock(baseline);
    return ordered.map((t, i) => {
      const isBaseline = i === 0;
      return {
        path: t.file.name,
        alignMode: isBaseline ? 'auto' : 'manual',
        offsetNs: isBaseline ? undefined : this.startOffsetNs(t.uuid),
        sourceClock: timelineClock(t),
        reference:
          isBaseline || baseline === undefined
            ? undefined
            : baselineClock === undefined
              ? {file: baseline.file.name}
              : {file: baseline.file.name, clock: baselineClock},
        machineName: t.file.name,
      };
    });
  }

  // Why the traces can't be overlaid, or undefined if they can.
  overlayError(): string | undefined {
    if (this._traces.length < 2) {
      return 'Add at least two traces to overlay.';
    }
    for (const trace of this._traces) {
      if (trace.status !== 'analyzed') continue;
      const a = trace.analysis;
      if (a.singleMachine === false) {
        return (
          `${trace.file.name} was recorded across several machines, which ` +
          'overlaying does not support yet.'
        );
      }
      if (a.privateClockOnly !== true && timelineClock(trace) === undefined) {
        return `${trace.file.name} uses a clock that cannot be lined up by start.`;
      }
      if (a.startTs === undefined) {
        return `Could not find when ${trace.file.name} starts.`;
      }
      const offset = this.startOffsetNs(trace.uuid);
      if (offset !== undefined && isOffsetOutOfRange(offset)) {
        return (
          `${trace.file.name} starts too far from the baseline to align in ` +
          'nanoseconds.'
        );
      }
    }
    return undefined;
  }

  // Checks whether the analyzed traces look like they belong in a different
  // tab or on separate machines. Non-blocking: the user can still open them.
  alignmentWarning(): AlignmentWarning | undefined {
    if (
      this._traces.length < 2 ||
      !this.allAnalyzed() ||
      this.configError() !== undefined
    ) {
      return undefined;
    }
    const analyzed = this._traces as ReadonlyArray<TraceFileAnalyzed>;
    if (this._mode === 'overlay') {
      const rtRanges = analyzed
        .map(realtimeBounds)
        .filter((r): r is TimeRange => r !== undefined);
      if (hasOverlap(rtRanges)) {
        return {
          kind: 'overlapping-in-overlay',
          message:
            'These traces overlap in wall-clock time. If they were captured ' +
            'during the same run, switch to "Combine same run" to keep their ' +
            'clocks aligned.',
          suggestedMode: 'merge',
        };
      }
      return undefined;
    }

    const canOverlay = this.overlayError() === undefined;

    // 1. Different boot epochs on the same machine => different devices or
    //    across a reboot.
    for (let i = 0; i < analyzed.length; i++) {
      const a = analyzed[i]!;
      if (
        a.analysis.singleMachine === false ||
        a.analysis.bootEpochNs === undefined
      ) {
        continue;
      }
      const machineA = this.machineNameForTrace(a.uuid);
      for (let j = i + 1; j < analyzed.length; j++) {
        const b = analyzed[j]!;
        if (
          b.analysis.singleMachine === false ||
          b.analysis.bootEpochNs === undefined
        ) {
          continue;
        }
        if (this.machineNameForTrace(b.uuid) !== machineA) {
          continue;
        }
        if (
          absBigInt(a.analysis.bootEpochNs - b.analysis.bootEpochNs) <=
          BOOT_EPOCH_TOLERANCE_NS
        ) {
          continue;
        }
        const rtA = realtimeBounds(a);
        const rtB = realtimeBounds(b);
        const gap =
          rtA !== undefined && rtB !== undefined ? rangeGapNs(rtA, rtB) : 0n;
        if (gap > NON_OVERLAP_GAP_NS) {
          return {
            kind: 'different-boot-or-device',
            message:
              `${a.file.name} and ${b.file.name} appear to be from different ` +
              `devices or boots and do not overlap in time ` +
              `(${Duration.humanise(gap)} apart). Try "Overlay separate runs" ` +
              'if they are separate runs, assign separate machines if they ' +
              'belong together, or open them in separate browser tabs.',
            suggestedMode: canOverlay ? 'overlay' : undefined,
          };
        }
        return {
          kind: 'different-boot-or-device',
          message:
            `${a.file.name} and ${b.file.name} appear to be from different ` +
            'devices or boots, but both are assigned to the same machine. ' +
            "Assign one to its own machine so their tracks don't collide.",
        };
      }
    }

    // 2. Auto-aligned traces that do not overlap in time.
    const autoTraces = analyzed.filter(
      (t) => this.getConfig(t.uuid).alignMode === 'auto',
    );
    const rtRanges = autoTraces
      .map(realtimeBounds)
      .filter((r): r is TimeRange => r !== undefined);
    let maxGap = maxDisconnectedGapNs(rtRanges);

    // Also check same-machine traces sharing a non-private timeline clock when
    // REALTIME bounds aren't available.
    if (maxGap <= NON_OVERLAP_GAP_NS) {
      const byMachineAndClock = new Map<string, TimeRange[]>();
      for (const t of autoTraces) {
        if (t.analysis.singleMachine === false) continue;
        const clock = timelineClock(t);
        const {startTs, endTs} = t.analysis;
        if (
          clock === undefined ||
          startTs === undefined ||
          endTs === undefined ||
          endTs < startTs
        ) {
          continue;
        }
        const machine = this.machineNameForTrace(t.uuid) ?? '';
        const key = `${machine}\0${clock}`;
        const list = byMachineAndClock.get(key) ?? [];
        list.push({start: startTs, end: endTs});
        byMachineAndClock.set(key, list);
      }
      for (const ranges of byMachineAndClock.values()) {
        const gap = maxDisconnectedGapNs(ranges);
        if (gap > maxGap) maxGap = gap;
      }
    }

    if (maxGap > NON_OVERLAP_GAP_NS) {
      return {
        kind: 'non-overlapping',
        message:
          `These traces do not overlap in time (${Duration.humanise(maxGap)} ` +
          'apart). If they are separate runs, use "Overlay separate runs" — ' +
          'or open unrelated traces in separate browser tabs.',
        suggestedMode: canOverlay ? 'overlay' : undefined,
      };
    }

    return undefined;
  }

  hasManifestConfig(): boolean {
    return !isTrivialManifest(this.mergeFiles(), this._traceTime);
  }

  getManifestJson(): string {
    return manifestToJson(this.mergeFiles(), this._traceTime);
  }

  // Manifest first (when non-trivial), then the trace files (baseline leading).
  getMergeFileList(): ReadonlyArray<File> {
    const traceFiles = this.orderedTraces().map((t) => t.file);
    if (!this.hasManifestConfig()) {
      return traceFiles;
    }
    const manifest = buildManifestFile(this.mergeFiles(), this._traceTime);
    return [manifest, ...traceFiles];
  }

  isAnalyzing(): boolean {
    return this.traces.some((t) => t.status === 'analyzing');
  }

  private hasErrors(): boolean {
    return this.traces.some((t) => t.status === 'error');
  }

  private async analyzeTrace(trace: TraceFile) {
    const index = this._traces.findIndex((t) => t.uuid === trace.uuid);
    if (index === -1) return;

    try {
      this._traces[index] = {
        ...trace,
        status: 'analyzing',
        progress: 0,
      };
      this.onStateChanged();
      this.onAnalysisStarted?.(trace.uuid);

      const result = await this.traceAnalyzer.analyze(
        trace.file,
        (progress) => {
          if (this._traces[index]?.status === 'analyzing') {
            this._traces[index] = {
              ...this._traces[index],
              progress,
            };
            this.onStateChanged();
          }
        },
      );

      const analyzedTrace: TraceFileAnalyzed = {
        ...trace,
        status: 'analyzed',
        analysis: result,
      };
      this._traces[index] = analyzedTrace;
      // Autodetect gives the embedded ids, not names; seed blank names so the
      // remap table renders one row per machine.
      if (
        result.singleMachine === false &&
        result.embeddedMachineIds !== undefined
      ) {
        this._configByUuid.set(trace.uuid, {
          ...this.getConfig(trace.uuid),
          machines: result.embeddedMachineIds.map((id) => ({id, name: ''})),
        });
      }
      this.invalidate();
      this.onAnalysisCompleted?.(trace.uuid);
    } catch (e) {
      this._traces[index] = {
        ...trace,
        status: 'error',
        error: getErrorMessage(e),
      };
      this.invalidate();
      this.onAnalysisCompleted?.(trace.uuid);
    }
  }
}
