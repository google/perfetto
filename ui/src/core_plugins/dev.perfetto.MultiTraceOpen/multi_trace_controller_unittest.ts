// Copyright (C) 2025 The Android Open Source Project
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

import type {Mock} from 'vitest';
import {ensureExists} from '../../base/assert';
import {MultiTraceController} from './multi_trace_controller';
import type {
  FileAnalysis,
  TraceFileAnalyzed,
  TraceFileAnalyzing,
  TraceFileError,
} from './multi_trace_types';
import type {AlignmentVerdict, TraceAnalyzer} from './trace_analyzer';

// Helper to create a mock TraceFileAnalyzed object for tests
function createMockAnalyzedTrace(
  uuid: string,
  format: string = 'Perfetto',
): TraceFileAnalyzed {
  return {
    uuid,
    file: new File([], `${uuid}.pftrace`),
    status: 'analyzed',
    analysis: {format},
  };
}

// Helper to create a mock TraceFileAnalyzing object for tests
function createMockAnalyzingTrace(
  uuid: string,
  progress: number = 0.5,
): TraceFileAnalyzing {
  return {
    uuid,
    file: new File([], `${uuid}.pftrace`),
    status: 'analyzing',
    progress,
  };
}

// Helper to create a mock TraceFileError object for tests
function createMockErrorTrace(uuid: string, error: string): TraceFileError {
  return {
    uuid,
    file: new File([], `${uuid}.pftrace`),
    status: 'error',
    error,
  };
}

// A fake TraceAnalyzer for testing purposes.
class FakeTraceAnalyzer implements TraceAnalyzer {
  private results = new Map<string, FileAnalysis>();
  private errors = new Map<string, Error>();

  setResult(fileName: string, result: FileAnalysis) {
    this.results.set(fileName, result);
  }

  setError(fileName: string, error: Error) {
    this.errors.set(fileName, error);
  }

  async analyze(
    file: File,
    onProgress: (progress: number) => void,
  ): Promise<FileAnalysis> {
    // Simulate progress
    onProgress(0.5);
    onProgress(1.0);

    if (this.errors.has(file.name)) {
      throw new Error(ensureExists(this.errors.get(file.name)?.message));
    }
    const result = this.results.get(file.name);
    if (result) {
      return result;
    }
    throw new Error(`No mock result set for ${file.name}`);
  }

  async analyzeMergedAlignment(
    _files: ReadonlyArray<File>,
  ): Promise<AlignmentVerdict> {
    return {ok: true, droppedEvents: 0};
  }
}

// Helper to create a File object for tests
function createMockFile(name: string): File {
  return new File([], name);
}

describe('MultiTraceController', () => {
  let controller: MultiTraceController;
  let fakeAnalyzer: FakeTraceAnalyzer;
  let onStateChanged: Mock;
  let onAnalysisStarted: Mock;
  let onAnalysisCompleted: Mock;

  beforeEach(() => {
    fakeAnalyzer = new FakeTraceAnalyzer();
    onStateChanged = vi.fn();
    onAnalysisStarted = vi.fn();
    onAnalysisCompleted = vi.fn();
    controller = new MultiTraceController(
      fakeAnalyzer,
      onStateChanged,
      onAnalysisStarted,
      onAnalysisCompleted,
    );
  });

  it('should initialize with no traces', () => {
    expect(controller.traces).toHaveLength(0);
    expect(controller.isOpeningAllowed).toBe(false);
  });

  describe('addFiles', () => {
    it('should add files and trigger analysis', async () => {
      const file1 = createMockFile('trace1.pftrace');
      const file2 = createMockFile('trace2.pftrace');
      fakeAnalyzer.setResult(file1.name, {format: 'Perfetto'});
      fakeAnalyzer.setResult(file2.name, {format: 'Perfetto'});

      controller.addFiles([file1, file2]);

      expect(controller.traces).toHaveLength(2);
      // Analysis starts immediately, so status should be 'analyzing'
      expect(controller.traces[0]!.status).toBe('analyzing');
      expect(controller.traces[1]!.status).toBe('analyzing');
      expect(onStateChanged).toHaveBeenCalled();

      // Wait for analysis to complete
      await new Promise<void>((resolve) => {
        let completedCount = 0;
        onAnalysisCompleted.mockImplementation(() => {
          completedCount++;
          if (completedCount === 2) resolve();
        });
      });

      // Now traces should be analyzed
      expect(controller.traces[0]!.status).toBe('analyzed');
      expect(controller.traces[1]!.status).toBe('analyzed');
    });

    it('should handle format error messages', async () => {
      const file = createMockFile('bad_format.pftrace');
      fakeAnalyzer.setError(
        file.name,
        new Error('Something (ERR:fmt) happened'),
      );

      controller.addFiles([file]);

      // Wait for the async analysis to complete
      await new Promise<void>((resolve) => {
        onAnalysisCompleted.mockImplementation(() => resolve());
      });

      const trace = controller.traces[0]!;
      expect(trace.status).toBe('error');
      if (trace.status === 'error') {
        expect(trace.error).toContain("doesn't look like a Perfetto trace");
      }
    });
  });

  describe('removeTrace', () => {
    it('should remove a trace by UUID', () => {
      const trace1 = createMockAnalyzedTrace('uuid1');
      const trace2 = createMockAnalyzedTrace('uuid2');
      controller.setTracesForTesting([trace1, trace2]);

      controller.removeTrace('uuid1');

      expect(controller.traces).toHaveLength(1);
      expect(controller.traces[0]!.uuid).toBe('uuid2');
      expect(onStateChanged).toHaveBeenCalled();
    });

    it('should handle removing non-existent trace', () => {
      const trace = createMockAnalyzedTrace('uuid1');
      controller.setTracesForTesting([trace]);

      controller.removeTrace('non-existent-uuid');

      expect(controller.traces).toHaveLength(1);
    });
  });

  describe('isAnalyzing', () => {
    it('should return true when traces are being analyzed', () => {
      const trace1 = createMockAnalyzedTrace('uuid1');
      const trace2 = createMockAnalyzingTrace('uuid2', 0.5);
      controller.setTracesForTesting([trace1, trace2]);

      expect(controller.isAnalyzing()).toBe(true);
    });

    it('should return false when no traces are analyzing', () => {
      const trace1 = createMockAnalyzedTrace('uuid1');
      const trace2 = createMockAnalyzedTrace('uuid2');
      controller.setTracesForTesting([trace1, trace2]);

      expect(controller.isAnalyzing()).toBe(false);
    });

    it('should return false with no traces', () => {
      expect(controller.isAnalyzing()).toBe(false);
    });
  });

  describe('getLoadingError', () => {
    it('returns NO_TRACES when no traces are loaded', () => {
      expect(controller.getLoadingError()).toBe('NO_TRACES');
    });

    it('returns ANALYZING when traces are being analyzed', () => {
      const trace1 = createMockAnalyzedTrace('uuid1');
      const trace2 = createMockAnalyzingTrace('uuid2');
      controller.setTracesForTesting([trace1, trace2]);

      expect(controller.getLoadingError()).toBe('ANALYZING');
    });

    it('returns TRACE_ERROR when a trace has an error', () => {
      const trace1 = createMockAnalyzedTrace('uuid1');
      const trace2 = createMockErrorTrace('uuid2', 'Analysis failed');
      controller.setTracesForTesting([trace1, trace2]);

      expect(controller.getLoadingError()).toBe('TRACE_ERROR');
    });

    it('returns undefined when all traces are successfully analyzed', () => {
      const trace1 = createMockAnalyzedTrace('uuid1');
      const trace2 = createMockAnalyzedTrace('uuid2');
      controller.setTracesForTesting([trace1, trace2]);

      expect(controller.getLoadingError()).toBeUndefined();
      expect(controller.isOpeningAllowed).toBe(true);
    });
  });

  describe('async analysis behavior', () => {
    it('should complete analysis and update trace status', async () => {
      const file = createMockFile('trace.pftrace');
      fakeAnalyzer.setResult(file.name, {format: 'Perfetto'});

      controller.addFiles([file]);
      // Analysis starts immediately, so status should be 'analyzing'
      expect(controller.traces[0]!.status).toBe('analyzing');

      // Wait for async analysis to complete
      await new Promise<void>((resolve) => {
        onAnalysisCompleted.mockImplementation(() => resolve());
      });

      expect(controller.traces[0]!.status).toBe('analyzed');
      if (controller.traces[0]!.status === 'analyzed') {
        expect(controller.traces[0]!.analysis.format).toBe('Perfetto');
      }
    });

    it('should handle analysis errors', async () => {
      const file = createMockFile('error.pftrace');
      fakeAnalyzer.setError(file.name, new Error('Test analysis error'));

      controller.addFiles([file]);
      // Analysis starts immediately, so status should be 'analyzing'
      expect(controller.traces[0]!.status).toBe('analyzing');

      // Wait for async analysis to complete
      await new Promise<void>((resolve) => {
        onAnalysisCompleted.mockImplementation(() => resolve());
      });

      expect(controller.traces[0]!.status).toBe('error');
      if (controller.traces[0]!.status === 'error') {
        expect(controller.traces[0]!.error).toBe('Test analysis error');
      }
    });
  });

  describe('manifest serialization', () => {
    // A single-machine, single-clock (BOOTTIME) analyzed trace.
    function analyzed(
      uuid: string,
      name: string,
      startTs?: bigint,
    ): TraceFileAnalyzed {
      return {
        uuid,
        file: new File([], name),
        status: 'analyzed',
        analysis: {
          format: 'Perfetto',
          singleClock: true,
          singleMachine: true,
          builtinClockIds: [6],
          startTs,
        },
      };
    }

    function manifest(): {files?: Array<Record<string, unknown>>} {
      return JSON.parse(controller.getManifestJson()).perfetto_manifest;
    }

    beforeEach(() => {
      controller.setTracesForTesting([
        analyzed('u1', 'a.pftrace'),
        analyzed('u2', 'b.pftrace'),
      ]);
    });

    it('is trivial until a file carries config', () => {
      expect(controller.hasManifestConfig()).toBe(false);
      expect(manifest().files).toBeUndefined();
    });

    it('manual mode emits nothing until an offset is set', () => {
      controller.updateConfig('u2', {alignMode: 'manual'});
      expect(controller.hasManifestConfig()).toBe(false);
    });

    it('serializes a manual offset against the baseline clock', () => {
      controller.updateConfig('u2', {alignMode: 'manual', offsetText: '500'});
      const entry = manifest().files?.find((f) => f.path === 'b.pftrace');
      // b's own BOOTTIME relates to a's BOOTTIME at +500ns.
      expect(entry?.clocks).toEqual({
        clock: 'BOOTTIME',
        sync_to: {file: 'a.pftrace', clock: 'BOOTTIME'},
        offset_ns: 500,
      });
    });

    it('ignores a non-integer offset (free-text not yet valid)', () => {
      controller.updateConfig('u2', {alignMode: 'manual', offsetText: '-'});
      expect(controller.hasManifestConfig()).toBe(false);
    });

    it('flags an offset that shares a machine with the baseline', () => {
      controller.updateConfig('u2', {alignMode: 'manual', offsetText: '500'});
      // Both on the default machine: relating BOOTTIME to itself is rejected.
      expect(controller.configError()).toContain('its own machine');

      // Put u2 on its own machine: the offset is now valid.
      const id = controller.addMachine();
      controller.renameMachine(id, 'phone');
      controller.updateConfig('u2', {machineId: id});
      expect(controller.configError()).toBeUndefined();
    });

    it('start mode offsets onto the baseline start', () => {
      controller.setTracesForTesting([
        analyzed('u1', 'a.pftrace', 1_000_000_000_000n),
        analyzed('u2', 'b.pftrace', 1_000_000_600_000n),
      ]);
      controller.updateConfig('u2', {alignMode: 'start'});
      expect(controller.startOffsetNs('u2')).toBe(-600_000n);
      const entry = manifest().files?.find((f) => f.path === 'b.pftrace');
      expect(entry?.machine).toBeUndefined();
      expect(entry?.clocks).toEqual({
        clock: 'BOOTTIME',
        sync_to: {file: 'a.pftrace', clock: 'BOOTTIME'},
        offset_ns: -600_000,
      });
    });

    it('start mode never changes the machine', () => {
      controller.setTracesForTesting([
        analyzed('u1', 'a.pftrace', 100n),
        analyzed('u2', 'b.pftrace', 50n),
      ]);
      controller.updateConfig('u2', {alignMode: 'start'});
      // Same clock on the same machine: the user must pick a machine.
      expect(controller.configError()).toContain('its own machine');

      const id = controller.addMachine();
      controller.renameMachine(id, 'phone');
      controller.updateConfig('u2', {machineId: id});
      expect(controller.configError()).toBeUndefined();
      const entry = manifest().files?.find((f) => f.path === 'b.pftrace');
      expect(entry?.machine).toEqual({name: 'phone'});
      expect(entry?.clocks).toMatchObject({offset_ns: 50});
    });

    it('start mode is an error when a start time is unknown', () => {
      controller.setTracesForTesting([
        analyzed('u1', 'a.pftrace'),
        analyzed('u2', 'b.pftrace', 50n),
      ]);
      controller.updateConfig('u2', {alignMode: 'start'});
      expect(controller.configError()).toContain("can't be lined up");
    });

    describe('overlay mode', () => {
      beforeEach(() => {
        controller.setTracesForTesting([
          analyzed('u1', 'old.pftrace', 1_000n),
          analyzed('u2', 'new.pftrace', 301_000n),
        ]);
        controller.setMode('overlay');
      });

      it('puts every trace on a machine named after it', () => {
        expect(controller.configError()).toBeUndefined();
        const files = manifest().files ?? [];
        expect(files.map((f) => f.path)).toEqual([
          'old.pftrace',
          'new.pftrace',
        ]);
        expect(files[0]?.machine).toEqual({name: 'old.pftrace'});
        expect(files[0]?.clocks).toBeUndefined();
        expect(files[1]?.machine).toEqual({name: 'new.pftrace'});
        expect(files[1]?.clocks).toEqual({
          clock: 'BOOTTIME',
          sync_to: {file: 'old.pftrace', clock: 'BOOTTIME'},
          offset_ns: -300_000,
        });
      });

      it('ignores per-file merge settings', () => {
        controller.updateConfig('u2', {alignMode: 'manual', offsetText: '7'});
        const files = manifest().files ?? [];
        expect(files[1]?.clocks).toMatchObject({offset_ns: -300_000});
      });

      it('lines up with the chosen baseline', () => {
        controller.setOverlayBaseline('u2');
        const files = manifest().files ?? [];
        expect(files.map((f) => f.path)).toEqual([
          'new.pftrace',
          'old.pftrace',
        ]);
        expect(files[1]?.clocks).toMatchObject({offset_ns: 300_000});
      });

      it('offsets traces with several clocks on their timeline clock', () => {
        const sys = (uuid: string, name: string, startTs: bigint) => {
          const t = analyzed(uuid, name, startTs);
          return {
            ...t,
            analysis: {
              ...t.analysis,
              singleClock: false,
              builtinClockIds: [1, 3, 6],
              traceTimeClockId: 6,
            },
          };
        };
        controller.setTracesForTesting([
          sys('u1', 'cold.pftrace', 1_000n),
          sys('u2', 'warm.pftrace', 4_000n),
        ]);
        expect(controller.configError()).toBeUndefined();
        const files = manifest().files ?? [];
        expect(files[1]?.clocks).toEqual({
          clock: 'BOOTTIME',
          sync_to: {file: 'cold.pftrace', clock: 'BOOTTIME'},
          offset_ns: -3_000,
        });
      });

      it('rejects multi-machine traces', () => {
        const t = analyzed('u3', 'relay.pftrace', 5n);
        controller.setTracesForTesting([
          analyzed('u1', 'old.pftrace', 1_000n),
          {...t, analysis: {...t.analysis, singleMachine: false}},
        ]);
        expect(controller.configError()).toContain('several machines');
      });

      it('needs two traces', () => {
        controller.setTracesForTesting([analyzed('u1', 'old.pftrace', 1n)]);
        expect(controller.configError()).toContain('at least two');
      });

      it('preserves full nanosecond precision for large bigint offsets', () => {
        const realtime = 1_790_000_000_123_456_789n;
        const boottime = 5_000_000_000_000n;
        controller.setTracesForTesting([
          analyzed('u1', 'old.pftrace', realtime),
          analyzed('u2', 'new.pftrace', boottime),
        ]);
        expect(controller.startOffsetNs('u2')).toBe(realtime - boottime);
        expect(controller.getManifestJson()).toContain(
          `"offset_ns": ${(realtime - boottime).toString()}`,
        );
      });
    });

    describe('alignmentWarning', () => {
      const SEC = 1_000_000_000n;
      const EPOCH_A = 1_700_000_000n * SEC;
      const EPOCH_B = EPOCH_A + 3_600n * SEC;

      function traceWith(
        uuid: string,
        name: string,
        extra: Partial<FileAnalysis>,
      ): TraceFileAnalyzed {
        return {
          uuid,
          file: new File([], name),
          status: 'analyzed',
          analysis: {
            format: 'Perfetto',
            singleClock: true,
            singleMachine: true,
            builtinClockIds: [6],
            traceTimeClockId: 6,
            ...extra,
          },
        };
      }

      it('warns on different boot epochs sharing a machine when overlapping', () => {
        // Same wall-clock window [EPOCH_A + 4000s, EPOCH_A + 4010s], different boots.
        controller.setTracesForTesting([
          traceWith('u1', 'phone.pftrace', {
            startTs: 4_000n * SEC,
            endTs: 4_010n * SEC,
            realtimeOffsetNs: EPOCH_A,
            bootEpochNs: EPOCH_A,
          }),
          traceWith('u2', 'watch.pftrace', {
            startTs: 400n * SEC,
            endTs: 410n * SEC,
            realtimeOffsetNs: EPOCH_B,
            bootEpochNs: EPOCH_B,
          }),
        ]);
        const warning = controller.alignmentWarning();
        expect(warning?.kind).toBe('different-boot-or-device');
        expect(warning?.suggestedMode).toBeUndefined();
        expect(warning?.message).toContain('own machine');

        // Assigning watch to its own machine clears the warning.
        const id = controller.addMachine();
        controller.renameMachine(id, 'watch');
        controller.updateConfig('u2', {machineId: id});
        expect(controller.alignmentWarning()).toBeUndefined();
      });

      it('suggests overlay when different boot epochs do not overlap', () => {
        controller.setTracesForTesting([
          traceWith('u1', 'before.pftrace', {
            startTs: 100n * SEC,
            endTs: 110n * SEC,
            realtimeOffsetNs: EPOCH_A,
            bootEpochNs: EPOCH_A,
          }),
          traceWith('u2', 'after.pftrace', {
            startTs: 100n * SEC,
            endTs: 110n * SEC,
            realtimeOffsetNs: EPOCH_B,
            bootEpochNs: EPOCH_B,
          }),
        ]);
        const warning = controller.alignmentWarning();
        expect(warning?.kind).toBe('different-boot-or-device');
        expect(warning?.suggestedMode).toBe('overlay');
      });

      it('allows small NTP drift in boot epoch when overlapping', () => {
        controller.setTracesForTesting([
          traceWith('u1', 'a.pftrace', {
            startTs: 100n * SEC,
            endTs: 110n * SEC,
            realtimeOffsetNs: EPOCH_A,
            bootEpochNs: EPOCH_A,
          }),
          traceWith('u2', 'b.pftrace', {
            startTs: 102n * SEC,
            endTs: 112n * SEC,
            realtimeOffsetNs: EPOCH_A + 2n * SEC,
            bootEpochNs: EPOCH_A + 2n * SEC,
          }),
        ]);
        expect(controller.alignmentWarning()).toBeUndefined();
      });

      it('warns on non-overlapping wall-clock traces in merge mode', () => {
        controller.setTracesForTesting([
          traceWith('u1', 'a.pftrace', {
            startTs: 100n * SEC,
            endTs: 110n * SEC,
            realtimeOffsetNs: EPOCH_A,
            bootEpochNs: EPOCH_A,
          }),
          traceWith('u2', 'b.pftrace', {
            startTs: 410n * SEC,
            endTs: 420n * SEC,
            realtimeOffsetNs: EPOCH_A,
            bootEpochNs: EPOCH_A,
          }),
        ]);
        const warning = controller.alignmentWarning();
        expect(warning?.kind).toBe('non-overlapping');
        expect(warning?.suggestedMode).toBe('overlay');
      });

      it('does not warn when three traces overlap in a chain', () => {
        controller.setTracesForTesting([
          traceWith('u1', 'a.pftrace', {
            startTs: 0n,
            endTs: 10n * SEC,
            realtimeOffsetNs: EPOCH_A,
          }),
          traceWith('u2', 'b.pftrace', {
            startTs: 8n * SEC,
            endTs: 18n * SEC,
            realtimeOffsetNs: EPOCH_A,
          }),
          traceWith('u3', 'c.pftrace', {
            startTs: 16n * SEC,
            endTs: 26n * SEC,
            realtimeOffsetNs: EPOCH_A,
          }),
        ]);
        expect(controller.alignmentWarning()).toBeUndefined();
      });

      it('warns on non-overlapping BOOTTIME-only traces on the same machine only', () => {
        controller.setTracesForTesting([
          traceWith('u1', 'a.pftrace', {
            startTs: 100n * SEC,
            endTs: 110n * SEC,
          }),
          traceWith('u2', 'b.pftrace', {
            startTs: 400n * SEC,
            endTs: 410n * SEC,
          }),
        ]);
        expect(controller.alignmentWarning()?.kind).toBe('non-overlapping');

        // Different machines without REALTIME cannot be compared directly.
        const id = controller.addMachine();
        controller.updateConfig('u2', {machineId: id});
        expect(controller.alignmentWarning()).toBeUndefined();
      });

      it('skips non-overlapping warning for manually shifted traces', () => {
        controller.setTracesForTesting([
          traceWith('u1', 'a.pftrace', {
            startTs: 100n * SEC,
            endTs: 110n * SEC,
          }),
          traceWith('u2', 'b.pftrace', {
            startTs: 400n * SEC,
            endTs: 410n * SEC,
          }),
        ]);
        const id = controller.addMachine();
        controller.updateConfig('u2', {
          machineId: id,
          alignMode: 'start',
        });
        expect(controller.alignmentWarning()).toBeUndefined();
      });

      it('omits overlay suggestion when a trace is multi-machine', () => {
        controller.setTracesForTesting([
          traceWith('u1', 'a.pftrace', {
            singleMachine: false,
            startTs: 100n * SEC,
            endTs: 110n * SEC,
            realtimeOffsetNs: EPOCH_A,
          }),
          traceWith('u2', 'b.pftrace', {
            startTs: 400n * SEC,
            endTs: 410n * SEC,
            realtimeOffsetNs: EPOCH_A,
          }),
        ]);
        const warning = controller.alignmentWarning();
        expect(warning?.kind).toBe('non-overlapping');
        expect(warning?.suggestedMode).toBeUndefined();
      });

      it('does not warn for private-clock-only traces in either mode', () => {
        controller.setTracesForTesting([
          traceWith('u1', 'a.json', {
            privateClockOnly: true,
            builtinClockIds: [],
            traceTimeClockId: undefined,
            startTs: 0n,
            endTs: 10n * SEC,
          }),
          traceWith('u2', 'b.json', {
            privateClockOnly: true,
            builtinClockIds: [],
            traceTimeClockId: undefined,
            startTs: 0n,
            endTs: 10n * SEC,
          }),
        ]);
        expect(controller.alignmentWarning()).toBeUndefined();
        controller.setMode('overlay');
        expect(controller.alignmentWarning()).toBeUndefined();
      });

      it('warns on overlapping wall-clock traces in overlay mode', () => {
        controller.setTracesForTesting([
          traceWith('u1', 'a.pftrace', {
            startTs: 100n * SEC,
            endTs: 110n * SEC,
            realtimeOffsetNs: EPOCH_A,
          }),
          traceWith('u2', 'b.pftrace', {
            startTs: 105n * SEC,
            endTs: 115n * SEC,
            realtimeOffsetNs: EPOCH_A,
          }),
        ]);
        controller.setMode('overlay');
        const warning = controller.alignmentWarning();
        expect(warning?.kind).toBe('overlapping-in-overlay');
        expect(warning?.suggestedMode).toBe('merge');
      });

      it('does not warn on non-overlapping wall-clock traces in overlay mode', () => {
        controller.setTracesForTesting([
          traceWith('u1', 'old.pftrace', {
            startTs: 100n * SEC,
            endTs: 110n * SEC,
            realtimeOffsetNs: EPOCH_A,
          }),
          traceWith('u2', 'new.pftrace', {
            startTs: 400n * SEC,
            endTs: 410n * SEC,
            realtimeOffsetNs: EPOCH_A,
          }),
        ]);
        controller.setMode('overlay');
        expect(controller.alignmentWarning()).toBeUndefined();
      });
    });

    it('assigns a file to a named machine', () => {
      const id = controller.addMachine();
      controller.renameMachine(id, 'phone');
      controller.updateConfig('u2', {machineId: id});
      const entry = manifest().files?.find((f) => f.path === 'b.pftrace');
      expect(entry?.machine).toEqual({name: 'phone'});
    });

    it('emits machines[] only once every embedded id is named', () => {
      controller.updateConfig('u1', {
        machines: [
          {id: 0, name: ''},
          {id: 1, name: 'server'},
        ],
      });
      // One id still blank: the importer rejects a partial remap, so emit none.
      expect(controller.hasManifestConfig()).toBe(false);

      controller.updateConfig('u1', {
        machines: [
          {id: 0, name: 'host'},
          {id: 1, name: 'server'},
        ],
      });
      const entry = manifest().files?.find((f) => f.path === 'a.pftrace');
      expect(entry?.machines).toEqual([
        {id: 0, name: 'host'},
        {id: 1, name: 'server'},
      ]);
    });
  });
});
