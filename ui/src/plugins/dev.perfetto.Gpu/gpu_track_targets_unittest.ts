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

import {describe, expect, test, vi} from 'vitest';
import {EvtSource} from '../../base/events';
import type {Trace} from '../../public/trace';
import type {Track, TrackRenderer} from '../../public/track';
import {TrackNode, Workspace} from '../../public/workspace';
import type {QueryResult} from '../../trace_processor/query_result';
import ProcessThreadGroupsPlugin from '../dev.perfetto.ProcessThreadGroups';
import StandardGroupsPlugin from '../dev.perfetto.StandardGroups';
import {
  type GpuDescriptorDimensions,
  GpuDescriptorTargetsBuilder,
  loadGpuDescriptorTargets,
} from './gpu_track_targets';

vi.mock(
  '../dev.perfetto.TraceProcessorTrack/trace_processor_slice_track',
  () => ({
    createTraceProcessorSliceTrack: async () =>
      ({render: () => {}}) as unknown as TrackRenderer,
  }),
);

function dims(
  ugpu: number | null,
  gpuDomain: bigint | null = null,
  gpuHwQueue: bigint | null = null,
): GpuDescriptorDimensions {
  return {ugpu, gpuDomain, gpuHwQueue};
}

describe('GpuDescriptorTargetsBuilder', () => {
  test('indexes GPU, domain, and queue roots without letting children overwrite ancestors', () => {
    const builder = new GpuDescriptorTargetsBuilder<string, string>();
    builder.addTrack({
      trackId: 1,
      parentId: null,
      upid: null,
      utid: null,
      dims: dims(0),
      node: 'NVIDIA H100',
      createHwQueueTarget: () => 'queue:H100',
    });
    // Organizational subgroup inherits ugpu=0 from parent 1.
    builder.addTrack({
      trackId: 2,
      parentId: 1,
      upid: null,
      utid: null,
      dims: dims(0),
      node: 'Channels',
      createHwQueueTarget: () => 'queue:Channels',
    });
    builder.addTrack({
      trackId: 3,
      parentId: 2,
      upid: null,
      utid: null,
      dims: dims(0, null, 0n),
      node: 'Channel #0',
      createHwQueueTarget: () => 'queue:Channel #0',
    });
    builder.addTrack({
      trackId: 4,
      parentId: 1,
      upid: null,
      utid: null,
      dims: dims(0, 2n, null),
      node: 'SM #2',
      createHwQueueTarget: () => 'queue:SM #2',
    });
    // Subgroup under SM #2 inherits (ugpu=0, gpuDomain=2n).
    builder.addTrack({
      trackId: 5,
      parentId: 4,
      upid: null,
      utid: null,
      dims: dims(0, 2n, null),
      node: 'Warp Schedulers',
      createHwQueueTarget: () => 'queue:Warp Schedulers',
    });

    const targets = builder.build();
    expect(targets.getGpuNode(0)).toBe('NVIDIA H100');
    expect(targets.getGpuDomainNode(0, 2n)).toBe('SM #2');
    expect(targets.getGpuHwQueueTarget(0, 0n)).toBe('queue:Channel #0');
    expect(targets.getGpuNode(1)).toBeUndefined();
    expect(targets.getGpuDomainNode(0, 3n)).toBeUndefined();
    expect(targets.getGpuHwQueueTarget(0, 1n)).toBeUndefined();
  });

  test('does not treat a standalone leaf queue or domain descriptor as a GPU-wide container', () => {
    const builder = new GpuDescriptorTargetsBuilder<string, string>();
    builder.addTrack({
      trackId: 1,
      parentId: null,
      upid: null,
      utid: null,
      dims: dims(0, null, 7n),
      node: 'Compute Queue 7',
      createHwQueueTarget: () => 'queue:7',
    });
    builder.addTrack({
      trackId: 2,
      parentId: null,
      upid: null,
      utid: null,
      dims: dims(0, 4n, null),
      node: 'SM #4',
      createHwQueueTarget: () => 'queue:SM #4',
    });

    const targets = builder.build();
    expect(targets.getGpuNode(0)).toBeUndefined();
    expect(targets.getGpuHwQueueTarget(0, 7n)).toBe('queue:7');
    expect(targets.getGpuDomainNode(0, 4n)).toBe('SM #4');
  });

  test('keeps GPU-wide containers global while resolving scoped queues/domains', () => {
    const withProcessDevice = new GpuDescriptorTargetsBuilder<string, string>();
    // Per-process CUDA -> Device #0 container must not capture global GPU 0
    // tracks when no global GPU 0 descriptor is present.
    withProcessDevice.addTrack({
      trackId: 10,
      parentId: null,
      upid: 1,
      utid: null,
      dims: dims(0),
      node: 'Process 1 Device #0',
      createHwQueueTarget: () => 'p1',
    });
    expect(withProcessDevice.build().getGpuNode(0)).toBeUndefined();

    const withGlobal = new GpuDescriptorTargetsBuilder<string, string>();
    withGlobal.addTrack({
      trackId: 10,
      parentId: null,
      upid: 1,
      utid: null,
      dims: dims(0),
      node: 'Process 1 Device #0',
      createHwQueueTarget: () => 'p1',
    });
    withGlobal.addTrack({
      trackId: 20,
      parentId: null,
      upid: null,
      utid: null,
      dims: dims(0),
      node: 'Global GPU 0',
      createHwQueueTarget: () => 'global',
    });
    expect(withGlobal.build().getGpuNode(0)).toBe('Global GPU 0');

    const singleScopedQueue = new GpuDescriptorTargetsBuilder<string, string>();
    singleScopedQueue.addTrack({
      trackId: 10,
      parentId: null,
      upid: 1,
      utid: null,
      dims: dims(0, null, 3n),
      node: 'Process 1 Queue 3',
      createHwQueueTarget: () => 'p1:q3',
    });
    expect(singleScopedQueue.build().getGpuHwQueueTarget(0, 3n)).toBe('p1:q3');

    const ambiguousScopedQueue = new GpuDescriptorTargetsBuilder<
      string,
      string
    >();
    ambiguousScopedQueue.addTrack({
      trackId: 10,
      parentId: null,
      upid: 1,
      utid: null,
      dims: dims(0, null, 3n),
      node: 'Rank 0 Queue 3',
      createHwQueueTarget: () => 'r0:q3',
    });
    ambiguousScopedQueue.addTrack({
      trackId: 20,
      parentId: null,
      upid: 2,
      utid: null,
      dims: dims(0, null, 3n),
      node: 'Rank 1 Queue 3',
      createHwQueueTarget: () => 'r1:q3',
    });
    expect(
      ambiguousScopedQueue.build().getGpuHwQueueTarget(0, 3n),
    ).toBeUndefined();

    const ambiguousGlobal = new GpuDescriptorTargetsBuilder<string, string>();
    ambiguousGlobal.addTrack({
      trackId: 10,
      parentId: null,
      upid: null,
      utid: null,
      dims: dims(0),
      node: 'GPU 0 A',
      createHwQueueTarget: () => 'g0a',
    });
    ambiguousGlobal.addTrack({
      trackId: 11,
      parentId: null,
      upid: null,
      utid: null,
      dims: dims(0),
      node: 'GPU 0 B',
      createHwQueueTarget: () => 'g0b',
    });
    ambiguousGlobal.addTrack({
      trackId: 20,
      parentId: null,
      upid: null,
      utid: null,
      dims: dims(0, null, 3n),
      node: 'Global Queue 3 A',
      createHwQueueTarget: () => 'gq3a',
    });
    ambiguousGlobal.addTrack({
      trackId: 21,
      parentId: null,
      upid: null,
      utid: null,
      dims: dims(0, null, 3n),
      node: 'Global Queue 3 B',
      createHwQueueTarget: () => 'gq3b',
    });
    ambiguousGlobal.addTrack({
      trackId: 22,
      parentId: null,
      upid: 1,
      utid: null,
      dims: dims(0, null, 3n),
      node: 'Scoped Queue 3',
      createHwQueueTarget: () => 'sq3',
    });
    const builtAmbiguousGlobal = ambiguousGlobal.build();
    expect(builtAmbiguousGlobal.getGpuNode(0)).toBeUndefined();
    expect(builtAmbiguousGlobal.getGpuHwQueueTarget(0, 3n)).toBeUndefined();
  });

  test('preserves 64-bit queue and domain IDs beyond JS number precision', () => {
    const builder = new GpuDescriptorTargetsBuilder<string, string>();
    const q1 = 9007199254740992n;
    const q2 = 9007199254740993n;
    builder.addTrack({
      trackId: 1,
      parentId: null,
      upid: null,
      utid: null,
      dims: dims(0, null, q1),
      node: 'Q1',
      createHwQueueTarget: () => 'target:q1',
    });
    builder.addTrack({
      trackId: 2,
      parentId: null,
      upid: null,
      utid: null,
      dims: dims(0, null, q2),
      node: 'Q2',
      createHwQueueTarget: () => 'target:q2',
    });

    const targets = builder.build();
    expect(targets.getGpuHwQueueTarget(0, q1)).toBe('target:q1');
    expect(targets.getGpuHwQueueTarget(0, q2)).toBe('target:q2');
  });
});

interface FakeDescriptorRow {
  readonly minTrackId: number;
  readonly rawTrackIds: string;
  readonly parentId: number | null;
  readonly orderId: number;
  readonly upid: number | null;
  readonly utid: number | null;
  readonly name: string | null;
  readonly description: string | null;
  readonly isCounter: number;
  readonly isState: number;
  readonly hasData: number;
  readonly hasChildren: number;
  readonly hasCallstacks: number;
  readonly threadName: string | null;
  readonly tid: bigint | null;
  readonly pid: bigint | null;
  readonly processName: string | null;
  readonly machineName: string | null;
  readonly machineLabelIndex: number | null;
  readonly ugpu: number | null;
  readonly gpuDomain: bigint | null;
  readonly gpuHwQueue: bigint | null;
}

function makeFakeQueryResult<T extends object>(
  rows: ReadonlyArray<T>,
): QueryResult {
  return {
    numRows: () => rows.length,
    iter: <S extends object>(_spec: S) => {
      let idx = 0;
      const it: Record<string, unknown> = {
        valid: () => idx < rows.length,
        next: () => {
          idx++;
        },
      };
      for (const key of Object.keys(_spec)) {
        Object.defineProperty(it, key, {
          get: () => (rows[idx] as Record<string, unknown>)?.[key] ?? null,
        });
      }
      return it as unknown as ReturnType<QueryResult['iter']>;
    },
  } as unknown as QueryResult;
}

function snapshotTree(root: TrackNode): string[] {
  const lines: string[] = [];
  const walk = (node: TrackNode, depth: number) => {
    lines.push(
      `${'  '.repeat(depth)}${node.name} [summary=${node.isSummary}, uri=${node.uri ?? ''}]`,
    );
    for (const child of node.children) {
      walk(child, depth + 1);
    }
  };
  for (const child of root.children) {
    walk(child, 0);
  }
  return lines;
}

describe('loadGpuDescriptorTargets plugin load order', () => {
  async function runScenario(loadOrder: 'gpu-first' | 'track-event-first') {
    const defaultWorkspace = new Workspace();
    const onTraceReady = new EvtSource<void>();
    const registeredTracks = new Map<string, Track>();

    const processGroup1 = new TrackNode({
      uri: '/process_1',
      name: 'worker 100',
      isSummary: true,
    });
    const processGroup2 = new TrackNode({
      uri: '/process_2',
      name: 'idle_proc 200',
      isSummary: true,
    });
    defaultWorkspace.tracks.addChildInOrder(processGroup1);
    defaultWorkspace.tracks.addChildInOrder(processGroup2);

    // ProcessThreadGroupsPlugin registers its empty-group cleanup listener
    // before both GpuPlugin and TrackEventPlugin.
    onTraceReady.addListener(() => {
      for (const g of [processGroup1, processGroup2]) {
        if (!g.hasChildren) {
          g.remove();
        }
      }
    });

    const processGroupsFake = {
      getGroupForProcess: (upid: number) => {
        if (upid === 1) return processGroup1;
        if (upid === 2) return processGroup2;
        return undefined;
      },
      getGroupForThread: () => undefined,
    };
    const standardGroups = new StandardGroupsPlugin();

    // Descriptor hierarchy:
    // - Global: NVIDIA H100 (9, ugpu=0, hasChildren=1)
    //     -> Channels (10, no GPU dims, hasChildren=1)
    //          -> Channel #0 (11, ugpu=0, hw_queue=0, leaf)
    //          -> Channel #1 (12, rawTrackIds='14,12', ugpu=0, hw_queue=1, hasData=1 software slices -> merged single row)
    //          -> Channel #2 (15, ugpu=0, hw_queue=98, hasData=1 software slices, no GPU slices -> left untouched)
    //          -> Counter Queue (16, ugpu=0, hw_queue=3, isCounter=1, hasData=1 -> child row)
    // - Process 1: Direct Queue (20, upid=1, parentId=null, ugpu=0, hw_queue=2, leaf)
    // - Process 2: Idle CUDA (30, upid=2, no GPU dims, hasChildren=1)
    //     -> Idle Channel (31, upid=2, ugpu=0, hw_queue=99, unbound leaf)
    const gpuDescriptorRows: FakeDescriptorRow[] = [
      {
        minTrackId: 9,
        rawTrackIds: '9',
        parentId: null,
        orderId: 1,
        upid: null,
        utid: null,
        name: 'NVIDIA H100',
        description: null,
        isCounter: 0,
        isState: 0,
        hasData: 0,
        hasChildren: 1,
        hasCallstacks: 0,
        threadName: null,
        tid: null,
        pid: null,
        processName: null,
        machineName: null,
        machineLabelIndex: null,
        ugpu: 0,
        gpuDomain: null,
        gpuHwQueue: null,
      },
      {
        minTrackId: 11,
        rawTrackIds: '11',
        parentId: 10,
        orderId: 1,
        upid: null,
        utid: null,
        name: 'Channel #0',
        description: 'Compute channel',
        isCounter: 0,
        isState: 0,
        hasData: 0,
        hasChildren: 0,
        hasCallstacks: 0,
        threadName: null,
        tid: null,
        pid: null,
        processName: null,
        machineName: null,
        machineLabelIndex: null,
        ugpu: 0,
        gpuDomain: null,
        gpuHwQueue: 0n,
      },
      {
        // Sibling-merged group where trackIds[0] (14) != minTrackId (12):
        minTrackId: 12,
        rawTrackIds: '14,12',
        parentId: 10,
        orderId: 2,
        upid: null,
        utid: null,
        name: 'Channel #1',
        description: 'Annotated channel',
        isCounter: 0,
        isState: 0,
        hasData: 1,
        hasChildren: 1,
        hasCallstacks: 1,
        threadName: null,
        tid: null,
        pid: null,
        processName: null,
        machineName: null,
        machineLabelIndex: null,
        ugpu: 0,
        gpuDomain: null,
        gpuHwQueue: 1n,
      },
      {
        minTrackId: 15,
        rawTrackIds: '15',
        parentId: 10,
        orderId: 3,
        upid: null,
        utid: null,
        name: 'Channel #2',
        description: 'Annotations only',
        isCounter: 0,
        isState: 0,
        hasData: 1,
        hasChildren: 0,
        hasCallstacks: 0,
        threadName: null,
        tid: null,
        pid: null,
        processName: null,
        machineName: null,
        machineLabelIndex: null,
        ugpu: 0,
        gpuDomain: null,
        gpuHwQueue: 98n,
      },
      {
        minTrackId: 16,
        rawTrackIds: '16',
        parentId: 10,
        orderId: 4,
        upid: null,
        utid: null,
        name: 'Counter Queue',
        description: 'Counter track',
        isCounter: 1,
        isState: 0,
        hasData: 1,
        hasChildren: 0,
        hasCallstacks: 0,
        threadName: null,
        tid: null,
        pid: null,
        processName: null,
        machineName: null,
        machineLabelIndex: null,
        ugpu: 0,
        gpuDomain: null,
        gpuHwQueue: 3n,
      },
      {
        minTrackId: 20,
        rawTrackIds: '20',
        parentId: null,
        orderId: 1,
        upid: 1,
        utid: null,
        name: 'Direct Queue',
        description: null,
        isCounter: 0,
        isState: 0,
        hasData: 0,
        hasChildren: 0,
        hasCallstacks: 0,
        threadName: null,
        tid: null,
        pid: 100n,
        processName: 'worker',
        machineName: null,
        machineLabelIndex: null,
        ugpu: 0,
        gpuDomain: null,
        gpuHwQueue: 2n,
      },
      {
        minTrackId: 31,
        rawTrackIds: '31',
        parentId: 30,
        orderId: 1,
        upid: 2,
        utid: null,
        name: 'Idle Channel',
        description: null,
        isCounter: 0,
        isState: 0,
        hasData: 0,
        hasChildren: 0,
        hasCallstacks: 0,
        threadName: null,
        tid: null,
        pid: 200n,
        processName: 'idle_proc',
        machineName: null,
        machineLabelIndex: null,
        ugpu: 0,
        gpuDomain: null,
        gpuHwQueue: 99n,
      },
    ];

    const originalCh2Renderer = {render: () => {}} as unknown as TrackRenderer;
    const originalCounterRenderer = {
      render: () => {},
    } as unknown as TrackRenderer;

    const ctx = {
      defaultWorkspace,
      onTraceReady,
      tracks: {
        registerTrack: (track: Track, opts?: {overwrite?: boolean}) => {
          if (!opts?.overwrite && registeredTracks.has(track.uri)) {
            throw new Error(`Duplicate track URI: ${track.uri}`);
          }
          registeredTracks.set(track.uri, track);
        },
      },
      plugins: {
        getPlugin: (plugin: {id: string}) => {
          if (plugin.id === ProcessThreadGroupsPlugin.id) {
            return processGroupsFake;
          }
          if (plugin.id === StandardGroupsPlugin.id) {
            return standardGroups;
          }
          throw new Error(`Unexpected plugin: ${plugin.id}`);
        },
      },
      engine: {
        query: async (sql: string) => {
          if (sql.includes('from args')) {
            return makeFakeQueryResult([{one: 1}]);
          }
          if (
            sql.includes('include perfetto module') ||
            sql.includes('experimental_slice_layout')
          ) {
            return makeFakeQueryResult([]);
          }
          return makeFakeQueryResult(gpuDescriptorRows);
        },
      },
    } as unknown as Trace;

    // Simulates unmodified TrackEventPlugin.onTraceLoad: creates nodes only for
    // rows where hasData || hasChildren, and registers no onTraceReady listener.
    const loadTrackEventPlugin = async () => {
      const h100 = new TrackNode({
        uri: '/track_event_9',
        name: 'NVIDIA H100',
        sortOrder: 0,
        isSummary: true,
      });
      defaultWorkspace.tracks.addChildInOrder(h100);

      const channels = new TrackNode({
        uri: '/track_event_10',
        name: 'Channels',
        sortOrder: 1,
        isSummary: true,
      });
      h100.addChildInOrder(channels);

      ctx.tracks.registerTrack({
        uri: '/track_event_14',
        description: 'Annotated channel',
        renderer: {render: () => {}} as unknown as TrackRenderer,
      });
      const ch1Node = new TrackNode({
        uri: '/track_event_14',
        name: 'Channel #1',
        sortOrder: 2,
        isSummary: false,
        subtitle: 'annotated',
        chips: ['custom'],
      });
      ch1Node.addChildInOrder(
        new TrackNode({
          uri: '/track_event_14_child',
          name: 'Existing Child',
          sortOrder: 1,
        }),
      );
      channels.addChildInOrder(ch1Node);

      ctx.tracks.registerTrack({
        uri: '/track_event_15',
        description: 'Annotations only',
        renderer: originalCh2Renderer,
      });
      channels.addChildInOrder(
        new TrackNode({
          uri: '/track_event_15',
          name: 'Channel #2',
          sortOrder: 3,
          isSummary: false,
        }),
      );

      ctx.tracks.registerTrack({
        uri: '/track_event_16',
        description: 'Counter track',
        renderer: originalCounterRenderer,
      });
      channels.addChildInOrder(
        new TrackNode({
          uri: '/track_event_16',
          name: 'Counter Queue',
          sortOrder: 4,
          isSummary: false,
        }),
      );

      const idleCuda = new TrackNode({
        uri: '/track_event_30',
        name: 'Idle CUDA',
        sortOrder: 1,
        isSummary: true,
      });
      processGroup2.addChildInOrder(idleCuda);
    };

    const loadGpuPlugin = async () => {
      const staged = await loadGpuDescriptorTargets(ctx, 1);
      staged.targets
        .getGpuNode(0)!
        .addChildInOrder(
          new TrackNode({uri: '/gpu_freq_0', name: 'Frequency', sortOrder: 0}),
        );
      await staged.targets
        .getGpuHwQueueTarget(0, 0n)!
        .bindSliceTracks([50], 1, 'hw0');
      await staged.targets
        .getGpuHwQueueTarget(0, 1n)!
        .bindSliceTracks([51], 1, 'hw1');
      await staged.targets
        .getGpuHwQueueTarget(0, 2n)!
        .bindSliceTracks([52], 1, 'hw2');
      await staged.targets
        .getGpuHwQueueTarget(0, 3n)!
        .bindSliceTracks([53], 1, 'hw3');
      staged.completeTraceLoad();
    };

    if (loadOrder === 'gpu-first') {
      await loadGpuPlugin();
      await loadTrackEventPlugin();
    } else {
      await loadTrackEventPlugin();
      await loadGpuPlugin();
    }
    await onTraceReady.notify();

    const ch1Node = defaultWorkspace.getTrackByUri('/track_event_14');
    return {
      tree: snapshotTree(defaultWorkspace.tracks),
      registeredUris: [...registeredTracks.keys()].sort(),
      ch0Desc: registeredTracks.get('/track_event_11')?.description,
      ch1Desc: registeredTracks.get('/track_event_14')?.description,
      ch1Tags: registeredTracks.get('/track_event_14')?.tags,
      ch1Subtitle: ch1Node?.subtitle,
      ch1Chips: ch1Node?.chips,
      ch2Untouched:
        registeredTracks.get('/track_event_15')?.renderer ===
        originalCh2Renderer,
      counterUntouched:
        registeredTracks.get('/track_event_16')?.renderer ===
        originalCounterRenderer,
    };
  }

  test('produces identical workspace hierarchy whether TrackEvent loads before or after Gpu', async () => {
    const gpuFirst = await runScenario('gpu-first');
    const trackEventFirst = await runScenario('track-event-first');

    expect(trackEventFirst).toEqual(gpuFirst);
    expect(gpuFirst.tree).toEqual([
      'worker 100 [summary=true, uri=/process_1]',
      '  Direct Queue [summary=false, uri=/track_event_20]',
      'NVIDIA H100 [summary=true, uri=/track_event_9]',
      '  Frequency [summary=false, uri=/gpu_freq_0]',
      '  Channels [summary=true, uri=/track_event_10]',
      '    Channel #0 [summary=false, uri=/track_event_11]',
      '    Channel #1 [summary=false, uri=/track_event_14]',
      '      Existing Child [summary=false, uri=/track_event_14_child]',
      '    Channel #2 [summary=false, uri=/track_event_15]',
      '    Counter Queue [summary=false, uri=/track_event_16]',
      '      Counter Queue [summary=false, uri=/gpu_hw_queue_0_16_53]',
    ]);
    expect(gpuFirst.ch0Desc).toBe('Compute channel');
    expect(gpuFirst.ch1Desc).toBe('Annotated channel');
    expect(gpuFirst.ch1Tags).toEqual({
      kinds: ['SliceTrack'],
      trackIds: [14, 12, 51],
      type: 'gpu_render_stage',
      upid: undefined,
      utid: undefined,
      trackEvent: true,
      hasCallstacks: true,
    });
    expect(gpuFirst.ch1Subtitle).toBe('annotated');
    expect(gpuFirst.ch1Chips).toEqual(['custom']);
    expect(gpuFirst.ch2Untouched).toBe(true);
    expect(gpuFirst.counterUntouched).toBe(true);
  });
});
