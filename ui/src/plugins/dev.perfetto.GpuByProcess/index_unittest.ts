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

import {AsyncDisposableStack} from '../../base/disposable_stack';
import {EvtSource} from '../../base/events';
import {Registry} from '../../base/registry';
import {exists, getOrCreate} from '../../base/utils';
import type {Trace} from '../../public/trace';
import type {Track, TrackRenderer} from '../../public/track';
import {TrackNode, Workspace} from '../../public/workspace';
import {SourceDataset, UnionDataset} from '../../trace_processor/dataset';
import {
  LONG,
  NUM,
  type QueryResult,
  type SqlValue,
  UNKNOWN,
} from '../../trace_processor/query_result';
import GpuPlugin from '../dev.perfetto.Gpu';
import ProcessThreadGroupsPlugin from '../dev.perfetto.ProcessThreadGroups';
import GpuByProcessPlugin from './index';

type CellVal = number | bigint | string | null;

function makeQueryResult(
  rows: ReadonlyArray<Record<string, CellVal>>,
): QueryResult {
  return {
    numRows: () => rows.length,
    firstRow: () => rows[0]!,
    maybeFirstRow: () => rows[0],
    iter: <S extends object>(spec: S) => {
      const getVal = (idx: number, key: string) => rows[idx]?.[key] ?? null;
      let idx = 0;
      const it: Record<string, unknown> = {
        valid: () => idx < rows.length,
        next: () => {
          idx++;
        },
        get: (key: string) => getVal(idx, key),
      };
      for (const key of Object.keys(spec)) {
        Object.defineProperty(it, key, {
          get: () => getVal(idx, key),
        });
      }
      return it as unknown as ReturnType<QueryResult['iter']>;
    },
  } as unknown as QueryResult;
}

function snapshotTree(root: TrackNode): string[] {
  const out: string[] = [];
  const walk = (node: TrackNode, depth: number) => {
    for (const child of node.children) {
      out.push(
        `${'  '.repeat(depth)}${child.name} [summary=${child.isSummary}, uri=${child.uri ?? ''}]`,
      );
      walk(child, depth + 1);
    }
  };
  walk(root, 0);
  return out;
}

interface RawSlice {
  readonly id: number;
  readonly trackId: number;
  readonly ts: bigint;
  readonly dur: bigint;
  readonly isGpu: number;
  readonly origDepth: number;
}

// Mirrors internal_layout(ts, dur) over
// (order by ts, dur_desc, is_gpu, orig_depth, id).
function computeInternalLayout(
  slices: ReadonlyArray<RawSlice>,
): Array<RawSlice & {readonly depth: number}> {
  const MAX_I64 = 9223372036854775807n;
  const sorted = [...slices].sort((a, b) => {
    if (a.ts !== b.ts) return a.ts < b.ts ? -1 : 1;
    const aDur = a.dur < 0n ? MAX_I64 : a.dur;
    const bDur = b.dur < 0n ? MAX_I64 : b.dur;
    if (aDur !== bDur) return aDur > bDur ? -1 : 1;
    if (a.isGpu !== b.isGpu) return a.isGpu - b.isGpu;
    if (a.origDepth !== b.origDepth) return a.origDepth - b.origDepth;
    return a.id - b.id;
  });
  const rowEnds: bigint[] = [];
  return sorted.map((s) => {
    let depth = rowEnds.findIndex((end) => end <= s.ts);
    if (depth === -1) {
      depth = rowEnds.length;
      rowEnds.push(0n);
    }
    if (s.dur !== 0n) {
      rowEnds[depth] = s.dur < 0n ? MAX_I64 : s.ts + s.dur;
    }
    return {...s, depth};
  });
}

describe('GpuPlugin and GpuByProcessPlugin logical queue coordination', () => {
  async function runCoordinationScenario(
    loadOrder: 'gpu-first' | 'track-event-first',
  ) {
    const bigQueueId = 9007199254740993n; // 2^53 + 1

    interface FakeGpuSlice {
      readonly id: number;
      readonly ts: bigint;
      readonly dur: bigint;
      readonly upid: number;
      readonly pid: number;
      readonly processName: string;
      readonly trackId: number;
      readonly trackName: string;
      readonly ugpu: number;
      readonly gpuId: number;
      readonly gpuName: string;
      readonly hwQueueId: number;
      readonly logicalQueueId: bigint | null;
    }

    const gpuSlices: FakeGpuSlice[] = [
      // Enclosed inside annotation 1001 ([100, 400]):
      {
        id: 2001,
        ts: 120n,
        dur: 50n,
        upid: 1,
        pid: 100,
        processName: 'worker',
        trackId: 50,
        trackName: 'Channel #0',
        ugpu: 0,
        gpuId: 0,
        gpuName: 'H100 #0',
        hwQueueId: 0,
        logicalQueueId: bigQueueId,
      },
      // Starts at same ts as incomplete annotation 1002 ([500, -1]):
      {
        id: 2002,
        ts: 500n,
        dur: 80n,
        upid: 1,
        pid: 100,
        processName: 'worker',
        trackId: 50,
        trackName: 'Channel #0',
        ugpu: 0,
        gpuId: 0,
        gpuName: 'H100 #0',
        hwQueueId: 0,
        logicalQueueId: bigQueueId,
      },
      // Exact same (ts, dur) as nested annotations 1004/1005 ([700, 750]), with
      // a LOWER slice id than both annotations (Kineto single-kernel op case):
      {
        id: 800,
        ts: 700n,
        dur: 50n,
        upid: 1,
        pid: 100,
        processName: 'worker',
        trackId: 50,
        trackName: 'Channel #0',
        ugpu: 0,
        gpuId: 0,
        gpuName: 'H100 #0',
        hwQueueId: 0,
        logicalQueueId: bigQueueId,
      },
      // Same 64-bit logical_queue_id in process 1, but on GPU 1 (track 51) —
      // must NOT be claimed by the GPU-0 descriptor and must stay in GpuByProcess:
      {
        id: 2003,
        ts: 200n,
        dur: 40n,
        upid: 1,
        pid: 100,
        processName: 'worker',
        trackId: 51,
        trackName: 'Channel #1',
        ugpu: 1,
        gpuId: 1,
        gpuName: 'H100 #1',
        hwQueueId: 1,
        logicalQueueId: bigQueueId,
      },
      // Unclaimed logical queue in process 2 — must stay in GpuByProcess:
      {
        id: 2004,
        ts: 300n,
        dur: 30n,
        upid: 2,
        pid: 200,
        processName: 'other',
        trackId: 50,
        trackName: 'Channel #0',
        ugpu: 0,
        gpuId: 0,
        gpuName: 'H100 #0',
        hwQueueId: 0,
        logicalQueueId: 99n,
      },
    ];

    const trackEventSlices: RawSlice[] = [
      // Annotations on Stream #Big (track 25):
      {id: 1001, trackId: 25, ts: 100n, dur: 300n, isGpu: 0, origDepth: 0},
      // Equal-(ts, dur) nested annotations [700, 750] (note: incomplete 1002
      // starts at 500n so these sit at depths 1 and 2, with kernel 800 at 3):
      {id: 1005, trackId: 25, ts: 700n, dur: 50n, isGpu: 0, origDepth: 1},
      {id: 1004, trackId: 25, ts: 700n, dur: 50n, isGpu: 0, origDepth: 0},
      {id: 1002, trackId: 25, ts: 500n, dur: -1n, isGpu: 0, origDepth: 0},
      // Annotation on unmatched Stream #Idle (track 26):
      {id: 1003, trackId: 26, ts: 50n, dur: 20n, isGpu: 0, origDepth: 0},
    ];

    const descriptorRows = [
      {
        minTrackId: 20,
        rawTrackIds: '20',
        parentId: null,
        orderId: 1,
        upid: 1,
        utid: null,
        name: 'CUDA',
        description: null,
        isCounter: 0,
        isState: 0,
        hasData: 0,
        hasChildren: 1,
        hasCallstacks: 0,
        threadName: null,
        tid: null,
        pid: 100n,
        processName: 'worker',
        machineName: null,
        machineLabelIndex: null,
        ugpu: null,
        gpuDomain: null,
        gpuHwQueue: null,
        gpuLogicalQueue: null,
      },
      {
        minTrackId: 21,
        rawTrackIds: '25,21',
        parentId: 20,
        orderId: 1,
        upid: 1,
        utid: null,
        name: 'Stream #Big',
        description: 'Compute stream',
        isCounter: 0,
        isState: 0,
        hasData: 1,
        hasChildren: 0,
        hasCallstacks: 1,
        threadName: null,
        tid: null,
        pid: 100n,
        processName: 'worker',
        machineName: null,
        machineLabelIndex: null,
        ugpu: 0,
        gpuDomain: null,
        gpuHwQueue: null,
        gpuLogicalQueue: bigQueueId,
      },
      {
        minTrackId: 26,
        rawTrackIds: '26',
        parentId: 20,
        orderId: 2,
        upid: 1,
        utid: null,
        name: 'Stream #Idle',
        description: 'Annotations only',
        isCounter: 0,
        isState: 0,
        hasData: 1,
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
        gpuHwQueue: null,
        gpuLogicalQueue: 777n,
      },
    ];

    interface ClaimedTuple {
      readonly targetIdx: number;
      readonly upid: number;
      readonly trackId: number;
      readonly logicalQueueId: bigint;
    }

    const claimedTables = new Map<string, ClaimedTuple[]>();
    const laidOutByTable = new Map<
      string,
      Array<RawSlice & {readonly target_idx: number; readonly depth: number}>
    >();
    const gpuByProcessSliceTables = new Map<string, FakeGpuSlice[]>();
    const droppedTables = new Set<string>();
    let logicalSlicesTableName: string | undefined;

    const query = async (sql: string): Promise<QueryResult> => {
      const dropMatch = /^DROP TABLE (?:IF EXISTS )?(\w+)$/i.exec(sql.trim());
      if (dropMatch) {
        droppedTables.add(dropMatch[1]!);
        return makeQueryResult([]);
      }

      if (/^CREATE PERFETTO INDEX /i.test(sql.trim())) {
        return makeQueryResult([]);
      }

      const createMatch = /^CREATE PERFETTO TABLE (\w+) AS\s+([\s\S]+)$/i.exec(
        sql.trim(),
      );
      if (createMatch) {
        const tableName = createMatch[1]!;
        const body = createMatch[2]!;

        if (
          body.includes('with c(target_idx, upid, track_id, logical_queue_id)')
        ) {
          const tuples: ClaimedTuple[] = [];
          const tupleRe = /\((\d+),\s*(\d+),\s*(\d+),\s*(\d+)\)/g;
          let m: RegExpExecArray | null;
          while ((m = tupleRe.exec(body)) !== null) {
            tuples.push({
              targetIdx: Number(m[1]),
              upid: Number(m[2]),
              trackId: Number(m[3]),
              logicalQueueId: BigInt(m[4]!),
            });
          }
          claimedTables.set(tableName, tuples);
          return makeQueryResult([]);
        }

        if (body.includes('partition by target_idx')) {
          expect(body).toContain('union all');
          expect(body).toContain('iif(dur < 0, 9223372036854775807, dur) desc');
          expect(body).toContain('is_gpu,\n              orig_depth,');
          const claimed = [...claimedTables.values()][0] ?? [];
          const teTuples: Array<{targetIdx: number; trackId: number}> = [];
          const teBlock =
            /with te\(target_idx, track_id\) as \([\s\S]*?values\s+([\s\S]*?)\)\s*select \* from te/i.exec(
              body,
            );
          if (teBlock) {
            const pairRe = /\((\d+),\s*(\d+)\)/g;
            let m: RegExpExecArray | null;
            while ((m = pairRe.exec(teBlock[1]!)) !== null) {
              teTuples.push({
                targetIdx: Number(m[1]),
                trackId: Number(m[2]),
              });
            }
          }
          const combinedForTarget0: RawSlice[] = [
            ...gpuSlices
              .filter((s) =>
                claimed.some(
                  (c) =>
                    c.targetIdx === 0 &&
                    c.upid === s.upid &&
                    c.trackId === s.trackId &&
                    c.logicalQueueId === s.logicalQueueId,
                ),
              )
              .map((s) => ({
                id: s.id,
                trackId: s.trackId,
                ts: s.ts,
                dur: s.dur,
                isGpu: 1,
                origDepth: 0,
              })),
            ...trackEventSlices.filter((s) =>
              teTuples.some(
                (t) => t.targetIdx === 0 && t.trackId === s.trackId,
              ),
            ),
          ];
          const laidOut = computeInternalLayout(combinedForTarget0).map(
            (r) => ({...r, target_idx: 0}),
          );
          laidOutByTable.set(tableName, laidOut);
          logicalSlicesTableName = tableName;
          return makeQueryResult([]);
        }

        if (body.includes("extract_arg(s.arg_set_id, 'device')")) {
          let retained = [...gpuSlices];
          for (const [claimedName, tuples] of claimedTables) {
            if (body.includes(`FROM ${claimedName} c`)) {
              retained = retained.filter(
                (s) =>
                  s.logicalQueueId === null ||
                  !tuples.some(
                    (c) =>
                      c.upid === s.upid &&
                      c.trackId === s.trackId &&
                      c.logicalQueueId === s.logicalQueueId,
                  ),
              );
            }
          }
          gpuByProcessSliceTables.set(tableName, retained);
          return makeQueryResult([]);
        }

        return makeQueryResult([]);
      }

      if (/select count\(\*\) as cnt\s+from gpu/i.test(sql)) {
        return makeQueryResult([{cnt: 2}]);
      }
      if (/SELECT COUNT\(\*\) AS cnt FROM machine/i.test(sql)) {
        return makeQueryResult([{cnt: 1}]);
      }
      if (sql.includes("from args\n    where key in ('ugpu'")) {
        return makeQueryResult([{one: 1}]);
      }
      if (sql.includes('_track_event_tracks_ordered_groups')) {
        return makeQueryResult(descriptorRows);
      }
      if (
        sql.includes("where gct.name = 'gpufreq'") ||
        sql.includes('_counter_track_summary') ||
        sql.includes('from gpu_counter_group') ||
        sql.includes('select * from __gpu_tracks_to_create') ||
        sql.includes('INCLUDE PERFETTO MODULE std.gpu.context')
      ) {
        return makeQueryResult([]);
      }
      if (sql.includes('select distinct upid, track_id, logical_queue_id')) {
        const seen = new Set<string>();
        return makeQueryResult(
          gpuSlices
            .filter((s) => {
              const key = `${s.upid}:${s.trackId}:${s.logicalQueueId}`;
              if (seen.has(key)) return false;
              seen.add(key);
              return true;
            })
            .map((s) => ({
              upid: s.upid,
              trackId: s.trackId,
              logicalQueueId: s.logicalQueueId,
              ugpu: s.ugpu,
            })),
        );
      }
      if (
        logicalSlicesTableName !== undefined &&
        sql.includes(`from ${logicalSlicesTableName}`) &&
        sql.includes('max(depth)')
      ) {
        const rows = laidOutByTable.get(logicalSlicesTableName) ?? [];
        const maxDepth = rows.reduce((m, r) => Math.max(m, r.depth), 0);
        return makeQueryResult([{targetIdx: 0, maxDepth}]);
      }

      // SelectionManager-style UnionDataset query over slice or logicalSlicesTable:
      const idInMatch = /where id IN \(([\d,\s]+)\)/i.exec(sql);
      if (idInMatch) {
        const wantedIds = new Set(
          idInMatch[1]!.split(',').map((s) => Number(s.trim())),
        );
        if (
          logicalSlicesTableName !== undefined &&
          sql.includes(logicalSlicesTableName)
        ) {
          const rows = (laidOutByTable.get(logicalSlicesTableName) ?? [])
            .filter((r) => wantedIds.has(r.id))
            .map((r) => ({id: r.id, target_idx: r.target_idx}));
          return makeQueryResult(rows);
        }
        if (sql.includes('FROM (slice)')) {
          const trackFilter = /track_id = (\d+)/.exec(sql);
          const inFilter = /track_id IN \(([\d,\s]+)\)/.exec(sql);
          const allowedTracks = trackFilter
            ? new Set([Number(trackFilter[1])])
            : inFilter
              ? new Set(inFilter[1]!.split(',').map((v) => Number(v.trim())))
              : undefined;
          const rows = trackEventSlices
            .filter(
              (s) =>
                wantedIds.has(s.id) &&
                (allowedTracks === undefined || allowedTracks.has(s.trackId)),
            )
            .map((s) => ({id: s.id, track_id: s.trackId}));
          return makeQueryResult(rows);
        }
      }

      for (const [sliceTableName, retained] of gpuByProcessSliceTables) {
        if (!sql.includes(sliceTableName)) {
          continue;
        }
        if (sql.includes('GROUP BY s.upid, s.hw_queue_id')) {
          return makeQueryResult(
            retained.map((s) => ({
              upid: s.upid,
              hw_queue_id: s.hwQueueId,
              track_name: s.trackName,
              ugpu: s.ugpu,
              gpu_id: s.gpuId,
              machine_id: 0,
              gpu_name: s.gpuName,
              machine_name: null,
              machine_label_index: null,
              pid: s.pid,
              process_name: s.processName,
            })),
          );
        }
        if (sql.includes('group_concat(track_id)')) {
          const upidMatch = /upid = (\d+)/.exec(sql);
          const hwqMatch = /hw_queue_id = (\d+)/.exec(sql);
          const trackIds = retained
            .filter(
              (s) =>
                s.upid === Number(upidMatch?.[1]) &&
                s.hwQueueId === Number(hwqMatch?.[1]),
            )
            .map((s) => s.trackId)
            .join(',');
          return makeQueryResult([{trackIds}]);
        }
      }

      return makeQueryResult([]);
    };

    const defaultWorkspace = new Workspace();
    const processNodes = new Map<number, TrackNode>();
    const getGroupForProcess = (upid: number) =>
      getOrCreate(processNodes, upid, () => {
        const node = new TrackNode({
          uri: `/process_${upid}`,
          name: `process ${upid}`,
          isSummary: true,
        });
        defaultWorkspace.tracks.addChildInOrder(node);
        return node;
      });
    getGroupForProcess(1);
    getGroupForProcess(2);

    const trackRegistry = new Registry<Track>((t) => t.uri);
    const onTraceReady = new EvtSource<void>();
    const trash = new AsyncDisposableStack();
    const gpuPlugin = new GpuPlugin();
    const gpuByProcessPlugin = new GpuByProcessPlugin();
    const systemGroup = new TrackNode({name: 'System', isSummary: true});

    const ctx = {
      defaultWorkspace,
      trash,
      onTraceReady,
      tracks: {
        registerTrack: (track: Track, opts?: {overwrite?: boolean}) => {
          trackRegistry.register(track, opts?.overwrite);
        },
        getTrack: (uri: string) => trackRegistry.tryGet(uri),
        getAllTracks: () => [...trackRegistry.values()],
      },
      plugins: {
        getPlugin: (pluginClass: {readonly id?: string}) => {
          if (pluginClass === GpuPlugin) {
            return gpuPlugin;
          }
          if (pluginClass === ProcessThreadGroupsPlugin) {
            return {getGroupForProcess};
          }
          if (pluginClass.id === 'dev.perfetto.StandardGroups') {
            return {getOrCreateStandardGroup: () => systemGroup};
          }
          throw new Error(`Unexpected plugin lookup: ${pluginClass.id}`);
        },
      },
      engine: {
        query,
        tryQuery: async (sql: string) => ({
          success: true,
          result: await query(sql),
        }),
      },
    } as unknown as Trace;

    const makeTrackEventSliceRenderer = (trackIds: number[]): TrackRenderer => {
      const ds = new SourceDataset({
        src: 'slice',
        schema: {id: NUM, ts: LONG, dur: LONG, track_id: NUM},
        filter:
          trackIds.length === 1
            ? {col: 'track_id', eq: trackIds[0]!}
            : {col: 'track_id', in: trackIds},
      });
      return {
        rootTableName: 'slice',
        getDataset: () => ds,
        render: () => {},
      } as unknown as TrackRenderer;
    };

    const idleStreamRenderer = makeTrackEventSliceRenderer([26]);

    const loadTrackEvent = async () => {
      const proc1 = getGroupForProcess(1);
      const cudaNode = new TrackNode({
        uri: '/track_event_20',
        name: 'CUDA',
        sortOrder: 1,
        isSummary: true,
      });
      proc1.addChildInOrder(cudaNode);

      ctx.tracks.registerTrack({
        uri: '/track_event_25',
        description: 'Compute stream',
        renderer: makeTrackEventSliceRenderer([25, 21]),
      });
      cudaNode.addChildInOrder(
        new TrackNode({
          uri: '/track_event_25',
          name: 'Stream #Big',
          sortOrder: 1,
          isSummary: false,
          chips: ['kineto'],
        }),
      );

      ctx.tracks.registerTrack({
        uri: '/track_event_26',
        description: 'Annotations only',
        renderer: idleStreamRenderer,
      });
      cudaNode.addChildInOrder(
        new TrackNode({
          uri: '/track_event_26',
          name: 'Stream #Idle',
          sortOrder: 2,
          isSummary: false,
        }),
      );
    };

    if (loadOrder === 'gpu-first') {
      await gpuPlugin.onTraceLoad(ctx);
      await gpuByProcessPlugin.onTraceLoad(ctx);
      await loadTrackEvent();
    } else {
      await loadTrackEvent();
      await gpuPlugin.onTraceLoad(ctx);
      await gpuByProcessPlugin.onTraceLoad(ctx);
    }
    await onTraceReady.notify();

    // Mirrors SelectionManager.resolveSqlEvents('slice', [sliceId]) over all
    // registered tracks.
    const resolveSliceTrackUri = async (
      sliceId: number,
    ): Promise<string | undefined> => {
      const groups = new Map<string, Array<[SourceDataset, Track]>>();
      for (const track of trackRegistry.values()) {
        if (track.renderer.rootTableName !== 'slice') continue;
        const ds = track.renderer.getDataset?.();
        if (!ds || !(ds instanceof SourceDataset) || !ds.filter) continue;
        getOrCreate(groups, ds.filter.col, () => []).push([ds, track]);
      }
      for (const [colName, entries] of groups) {
        const uriByVal = new Map<SqlValue, string>();
        for (const [ds, track] of entries) {
          if (!ds.filter) continue;
          if ('eq' in ds.filter) uriByVal.set(ds.filter.eq, track.uri);
          else ds.filter.in.forEach((v) => uriByVal.set(v, track.uri));
        }
        const union = UnionDataset.create(entries.map(([ds]) => ds));
        const schema = {...union.schema, [colName]: UNKNOWN};
        const res = await query(
          `select * from (${union.query(schema)}) where id IN (${sliceId})`,
        );
        for (const it = res.iter(schema); it.valid(); it.next()) {
          const val = it.get(colName);
          const uri =
            uriByVal.get(val) ??
            (typeof val === 'bigint' ? uriByVal.get(Number(val)) : undefined);
          if (exists(uri)) return uri;
        }
      }
      return undefined;
    };

    const annotationUri = await resolveSliceTrackUri(1001);
    const kernelUri = await resolveSliceTrackUri(2001);
    const idleAnnotationUri = await resolveSliceTrackUri(1003);

    const laidOut = laidOutByTable.get(logicalSlicesTableName!) ?? [];
    const depthBySliceId = Object.fromEntries(
      laidOut.map((r) => [r.id, r.depth]),
    );

    const claimedTableName = gpuPlugin.getClaimedLogicalQueuesTable()!;
    const mergedStreamTrack = trackRegistry.tryGet('/track_event_25');
    const idleTrackUnchanged =
      trackRegistry.tryGet('/track_event_26')?.renderer === idleStreamRenderer;

    await trash[Symbol.asyncDispose]();

    return {
      tree: snapshotTree(defaultWorkspace.tracks),
      claimed: claimedTables.get(claimedTableName),
      mergedTags: mergedStreamTrack?.tags,
      mergedChips: defaultWorkspace.getTrackByUri('/track_event_25')?.chips,
      idleTrackUnchanged,
      annotationUri,
      annotationInWorkspace:
        annotationUri !== undefined &&
        defaultWorkspace.getTrackByUri(annotationUri) !== undefined,
      kernelUri,
      kernelInWorkspace:
        kernelUri !== undefined &&
        defaultWorkspace.getTrackByUri(kernelUri) !== undefined,
      idleAnnotationUri,
      depthBySliceId,
      tablesCleanedUp:
        droppedTables.has(claimedTableName) &&
        droppedTables.has(logicalSlicesTableName!),
    };
  }

  test('merges annotations and kernels into one row, preserves selection, and leaves unclaimed slices to GpuByProcess in both load orders', async () => {
    const gpuFirst = await runCoordinationScenario('gpu-first');
    const trackEventFirst = await runCoordinationScenario('track-event-first');

    expect(trackEventFirst).toEqual(gpuFirst);
    expect(gpuFirst.tree).toEqual([
      'process 1 [summary=true, uri=/process_1]',
      '  GPU [summary=true, uri=dev.perfetto.GpuByProcess#1]',
      '    Channel #1 [summary=false, uri=dev.perfetto.GpuByProcess#1#hwq_1]',
      '  CUDA [summary=true, uri=/track_event_20]',
      '    Stream #Big [summary=false, uri=/track_event_25]',
      '    Stream #Idle [summary=false, uri=/track_event_26]',
      'process 2 [summary=true, uri=/process_2]',
      '  GPU [summary=true, uri=dev.perfetto.GpuByProcess#2]',
      '    Channel #0 [summary=false, uri=dev.perfetto.GpuByProcess#2#hwq_0]',
    ]);
    expect(gpuFirst.claimed).toEqual([
      {
        targetIdx: 0,
        upid: 1,
        trackId: 50,
        logicalQueueId: 9007199254740993n,
      },
    ]);
    expect(gpuFirst.mergedTags).toEqual({
      kinds: ['SliceTrack'],
      upid: 1,
      utid: undefined,
      trackIds: [25, 21],
      trackEvent: true,
      hasCallstacks: true,
    });
    expect(gpuFirst.mergedChips).toEqual(['kineto']);
    expect(gpuFirst.idleTrackUnchanged).toBe(true);

    // Both annotation and kernel IDs resolve to the visible merged row:
    expect(gpuFirst.annotationUri).toBe('/track_event_25');
    expect(gpuFirst.annotationInWorkspace).toBe(true);
    expect(gpuFirst.kernelUri).toBe('/track_event_25');
    expect(gpuFirst.kernelInWorkspace).toBe(true);
    expect(gpuFirst.idleAnnotationUri).toBe('/track_event_26');

    // Enclosing annotation [100, 400] -> depth 0, kernel [120, 170] -> depth 1;
    // Equal-start incomplete annotation [500, -1] -> depth 0, kernel [500, 580] -> depth 1;
    // Equal-(ts, dur) nested annotations [700, 750] (1004 origDepth=0, 1005 origDepth=1)
    // stay above lower-id kernel 800 ([700, 750]) -> depths 1, 2, 3 under incomplete 1002:
    expect(gpuFirst.depthBySliceId).toEqual({
      1001: 0,
      2001: 1,
      1002: 0,
      2002: 1,
      1004: 1,
      1005: 2,
      800: 3,
    });
    expect(gpuFirst.tablesCleanedUp).toBe(true);
  });
});
