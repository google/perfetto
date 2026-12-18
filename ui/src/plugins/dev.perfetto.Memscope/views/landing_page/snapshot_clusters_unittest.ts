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

import {describe, expect, it} from 'vitest';
import {Time, type time} from '../../../../base/time';
import type {HeapDump} from '../../heap_dump_explorer/types';
import {buildSnapshotClusters, SnapshotClusterStore} from './snapshot_clusters';

const T10 = Time.fromRaw(10_000_000_000n);
const T15 = Time.fromRaw(15_000_000_000n);
const T20 = Time.fromRaw(20_000_000_000n);
const T25 = Time.fromRaw(25_000_000_000n);
const T30 = Time.fromRaw(30_000_000_000n);
const T35 = Time.fromRaw(35_000_000_000n);

function makeDump(upid: number, ts: time): HeapDump {
  return {
    upid,
    ts,
    processName: `proc-${upid}`,
    pid: upid * 100,
  };
}

describe('snapshot_clusters', () => {
  it('uses smaps as anchor when present and aligns nearest java dump', () => {
    const map = buildSnapshotClusters({
      smaps: [
        {upid: 1, ts: T30},
        {upid: 1, ts: T10},
        {upid: 1, ts: T20},
      ],
      javaDumps: [makeDump(1, T10), makeDump(1, T35)],
      nativeSnapshots: [
        {upid: 1, ts: T15},
        {upid: 1, ts: T25},
      ],
    });

    const clusters = map.get(1);
    expect(clusters).toBeDefined();
    expect(clusters?.map((c) => c.id)).toEqual([1, 2, 3]);
    expect(clusters?.map((c) => c.ts)).toEqual([T10, T20, T30]);
    expect(clusters?.map((c) => c.smapsTs)).toEqual([T10, T20, T30]);
    // Nearest Java dump: T10 -> T10, T20 -> T10 (10s vs 15s), T30 -> T35 (5s vs 20s)
    expect(clusters?.map((c) => c.javaDump?.ts)).toEqual([T10, T10, T35]);
  });

  it('falls back to java anchor when smaps is absent, and native when both are absent', () => {
    const map = buildSnapshotClusters({
      smaps: [],
      javaDumps: [makeDump(2, T10), makeDump(2, T30)],
      nativeSnapshots: [
        {upid: 2, ts: T15},
        {upid: 3, ts: T10},
        {upid: 3, ts: T20},
      ],
    });

    const javaAnchored = map.get(2);
    expect(javaAnchored?.map((c) => c.ts)).toEqual([T10, T30]);
    expect(javaAnchored?.map((c) => c.smapsTs)).toEqual([undefined, undefined]);
    expect(javaAnchored?.map((c) => c.javaDump?.ts)).toEqual([T10, T30]);

    const nativeAnchored = map.get(3);
    expect(nativeAnchored?.map((c) => c.ts)).toEqual([T10, T20]);
    expect(nativeAnchored?.map((c) => c.smapsTs)).toEqual([
      undefined,
      undefined,
    ]);
    expect(nativeAnchored?.map((c) => c.javaDump)).toEqual([
      undefined,
      undefined,
    ]);
  });

  it('resolves single and diff selections, remembers last selection, and maps java dumps', () => {
    const store = new SnapshotClusterStore();
    store.setFromData({
      smaps: [
        {upid: 5, ts: T10},
        {upid: 5, ts: T20},
        {upid: 5, ts: T30},
      ],
      javaDumps: [makeDump(5, T10), makeDump(5, T30)],
      nativeSnapshots: [],
    });

    // Defaults to latest cluster
    expect(store.defaultSelectionForUpid(5)).toEqual({id: 3});
    expect(store.defaultSelectionForUpid(99)).toBeUndefined();

    // Valid single, diff, and self-baseline selections
    expect(store.resolve(5, {id: 2})?.active.ts).toBe(T20);
    const diff = store.resolve(5, {id: 3, baseId: 1});
    expect(diff?.active.id).toBe(3);
    expect(diff?.base?.id).toBe(1);
    const selfDiff = store.resolve(5, {id: 2, baseId: 2});
    expect(selfDiff?.active.id).toBe(2);
    expect(selfDiff?.base?.id).toBe(2);

    // Invalid selections
    expect(store.resolve(5, {id: 0})).toBeUndefined();
    expect(store.resolve(5, {id: 4})).toBeUndefined();
    expect(store.resolve(5, {id: 2, baseId: 9})).toBeUndefined();

    // Remembers last selection
    expect(store.syncFromRoute(5, {id: 3, baseId: 1})).toBe(true);
    expect(store.syncFromRoute(5, {id: 3, baseId: 1})).toBe(false);
    expect(store.defaultSelectionForUpid(5)).toEqual({id: 3, baseId: 1});

    // Maps Java dump to closest matching cluster (cluster 1 and 2 both share T10,
    // cluster 1 is at exact T10 so it wins)
    expect(store.clusterForJavaDump(5, T10)?.id).toBe(1);
    expect(store.clusterForJavaDump(5, T30)?.id).toBe(3);
    expect(store.nearestClusterForTs(5, T25)?.id).toBe(2);
  });
});
