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

import {Time, type time} from '../../../../base/time';
import type {Engine} from '../../../../trace_processor/engine';
import {LONG, NUM} from '../../../../trace_processor/query_result';
import type {HeapDump} from '../../heap_dump_explorer/types';
import {nearestByTs} from './selection';

// A snapshot selection decoded from the URL `:snap` segment: either a single
// cluster (`id`) or a diff from `baseId` to `id` (`baseId..id`).
export interface SnapshotSelection {
  readonly id: number;
  readonly baseId?: number;
}

// One aligned capture cluster for a process, anchored by smaps if present,
// otherwise Java heap dumps, otherwise native heap profile dumps.
export interface SnapshotCluster {
  // Deterministic 1-based ordinal per process (ordered by ts ascending).
  readonly id: number;
  readonly upid: number;
  readonly ts: time;
  // Exact smaps snapshot ts when anchored by smaps.
  readonly smapsTs: time | undefined;
  // Nearest Java heap dump for this process (exact when anchored by java).
  readonly javaDump: HeapDump | undefined;
}

export interface ResolvedClusterSelection {
  readonly selection: SnapshotSelection;
  readonly active: SnapshotCluster;
  readonly base?: SnapshotCluster;
}

export interface SmapsSnapshotInput {
  readonly upid: number;
  readonly ts: time;
}

export interface NativeSnapshotInput {
  readonly upid: number;
  readonly ts: time;
}

function compareByTs<T extends {readonly ts: time}>(a: T, b: T): number {
  return a.ts < b.ts ? -1 : a.ts > b.ts ? 1 : 0;
}

function absDiff(a: time, b: time): bigint {
  return a >= b ? a - b : b - a;
}

function groupByUpid<T extends {readonly upid: number; readonly ts: time}>(
  items: ReadonlyArray<T>,
): Map<number, T[]> {
  const map = new Map<number, T[]>();
  for (const item of items) {
    let list = map.get(item.upid);
    if (list === undefined) {
      list = [];
      map.set(item.upid, list);
    }
    list.push(item);
  }
  for (const list of map.values()) {
    list.sort(compareByTs);
  }
  return map;
}

// Builds per-process snapshot clusters anchored in priority order:
// smaps -> java -> native.
export function buildSnapshotClusters(opts: {
  readonly smaps: ReadonlyArray<SmapsSnapshotInput>;
  readonly javaDumps: ReadonlyArray<HeapDump>;
  readonly nativeSnapshots: ReadonlyArray<NativeSnapshotInput>;
}): Map<number, ReadonlyArray<SnapshotCluster>> {
  const smapsByUpid = groupByUpid(opts.smaps);
  const javaByUpid = groupByUpid(opts.javaDumps);
  const nativeByUpid = groupByUpid(opts.nativeSnapshots);

  const upids = new Set<number>([
    ...smapsByUpid.keys(),
    ...javaByUpid.keys(),
    ...nativeByUpid.keys(),
  ]);

  const result = new Map<number, ReadonlyArray<SnapshotCluster>>();
  for (const upid of upids) {
    const procSmaps = smapsByUpid.get(upid) ?? [];
    const procJava = javaByUpid.get(upid) ?? [];
    const procNative = nativeByUpid.get(upid) ?? [];

    const clusters: SnapshotCluster[] = [];
    if (procSmaps.length > 0) {
      for (const [i, s] of procSmaps.entries()) {
        clusters.push({
          id: i + 1,
          upid,
          ts: s.ts,
          smapsTs: s.ts,
          javaDump: nearestByTs(procJava, s.ts),
        });
      }
    } else if (procJava.length > 0) {
      for (const [i, d] of procJava.entries()) {
        clusters.push({
          id: i + 1,
          upid,
          ts: d.ts,
          smapsTs: undefined,
          javaDump: d,
        });
      }
    } else if (procNative.length > 0) {
      for (const [i, n] of procNative.entries()) {
        clusters.push({
          id: i + 1,
          upid,
          ts: n.ts,
          smapsTs: undefined,
          javaDump: undefined,
        });
      }
    }

    if (clusters.length > 0) {
      result.set(upid, clusters);
    }
  }
  return result;
}

// Per-trace lookup table of aligned snapshot clusters and last-visited
// selection memory per process.
export class SnapshotClusterStore {
  private clustersByUpid = new Map<number, ReadonlyArray<SnapshotCluster>>();
  private readonly lastSelectionByUpid = new Map<number, SnapshotSelection>();

  setFromData(opts: {
    readonly smaps: ReadonlyArray<SmapsSnapshotInput>;
    readonly javaDumps: ReadonlyArray<HeapDump>;
    readonly nativeSnapshots: ReadonlyArray<NativeSnapshotInput>;
  }): void {
    this.clustersByUpid = buildSnapshotClusters(opts);
    this.lastSelectionByUpid.clear();
  }

  async load(
    engine: Engine,
    javaDumps: ReadonlyArray<HeapDump>,
    opts: {readonly hasSmaps: boolean; readonly hasNative: boolean},
  ): Promise<void> {
    const smaps: SmapsSnapshotInput[] = [];
    if (opts.hasSmaps) {
      const res = await engine.query(`
        SELECT DISTINCT upid, ts
        FROM profiler_smaps
        ORDER BY upid ASC, ts ASC
      `);
      for (const it = res.iter({upid: NUM, ts: LONG}); it.valid(); it.next()) {
        smaps.push({upid: it.upid, ts: Time.fromRaw(it.ts)});
      }
    }

    const nativeSnapshots: NativeSnapshotInput[] = [];
    if (opts.hasNative) {
      const res = await engine.query(`
        SELECT DISTINCT upid, ts
        FROM heap_profile_allocation
        ORDER BY upid ASC, ts ASC
      `);
      for (const it = res.iter({upid: NUM, ts: LONG}); it.valid(); it.next()) {
        nativeSnapshots.push({upid: it.upid, ts: Time.fromRaw(it.ts)});
      }
    }

    this.setFromData({smaps, javaDumps, nativeSnapshots});
  }

  clustersForUpid(upid: number): ReadonlyArray<SnapshotCluster> {
    return this.clustersByUpid.get(upid) ?? [];
  }

  clusterFor(upid: number, id: number): SnapshotCluster | undefined {
    const list = this.clustersByUpid.get(upid);
    if (list === undefined || id < 1 || id > list.length) return undefined;
    return list[id - 1];
  }

  resolve(
    upid: number,
    selection: SnapshotSelection | undefined,
  ): ResolvedClusterSelection | undefined {
    if (selection === undefined) return undefined;
    const active = this.clusterFor(upid, selection.id);
    if (active === undefined) return undefined;
    if (selection.baseId !== undefined) {
      const base = this.clusterFor(upid, selection.baseId);
      if (base === undefined) return undefined;
      return {selection, active, base};
    }
    return {selection, active};
  }

  // Returns the last-visited selection for `upid` if still valid, otherwise
  // the latest cluster for that process.
  defaultSelectionForUpid(upid: number): SnapshotSelection | undefined {
    const last = this.lastSelectionByUpid.get(upid);
    if (last !== undefined && this.resolve(upid, last) !== undefined) {
      return last;
    }
    const list = this.clustersForUpid(upid);
    const latest = list[list.length - 1];
    return latest !== undefined ? {id: latest.id} : undefined;
  }

  // Remembers the visited snapshot selection for `upid`. Returns true if the
  // remembered selection changed.
  syncFromRoute(
    upid: number,
    selection: SnapshotSelection | undefined,
  ): boolean {
    if (
      selection === undefined ||
      this.resolve(upid, selection) === undefined
    ) {
      return false;
    }
    const prev = this.lastSelectionByUpid.get(upid);
    if (prev?.id === selection.id && prev.baseId === selection.baseId) {
      return false;
    }
    this.lastSelectionByUpid.set(upid, selection);
    return true;
  }

  // Finds the cluster for `upid` that maps to the Java dump at `dumpTs`
  // (preferring the closest cluster timestamp if multiple clusters share it),
  // falling back to the nearest cluster by timestamp.
  clusterForJavaDump(upid: number, dumpTs: time): SnapshotCluster | undefined {
    const list = this.clustersForUpid(upid);
    let best: SnapshotCluster | undefined;
    let bestDist: bigint | undefined;
    for (const c of list) {
      if (c.javaDump?.ts !== dumpTs) continue;
      const dist = absDiff(c.ts, dumpTs);
      if (bestDist === undefined || dist < bestDist) {
        best = c;
        bestDist = dist;
      }
    }
    return best ?? nearestByTs(list, dumpTs);
  }

  nearestClusterForTs(upid: number, ts: time): SnapshotCluster | undefined {
    return nearestByTs(this.clustersForUpid(upid), ts);
  }
}
