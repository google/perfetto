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

import type {time} from '../../../base/time';
import type {HeapDump} from '../../dev.perfetto.Memscope/heap_dump_explorer/types';
import {formatCountDelta} from '../../dev.perfetto.Memscope/views/landing_page/mem_format';
import {smapsCategoryColor} from '../../dev.perfetto.Memscope/views/landing_page/smaps_categories';
import type {
  SnapshotCluster,
  SnapshotSelection,
} from '../../dev.perfetto.Memscope/views/landing_page/snapshot_clusters';
import {byRank, type Option, type Scope, type Trend} from '../card';
import type {MemoryData, SmapsTimeline} from '../memory_data';

export function snapLabel(cluster: SnapshotCluster): string {
  return `#${cluster.id}`;
}

export function snapSelection({cur, base}: Scope): SnapshotSelection {
  return base === undefined ? {id: cur.id} : {id: cur.id, baseId: base.id};
}

// How much a size changed since the baseline, if there is one.
export function growthOf(
  bytesAt: (cluster: SnapshotCluster) => number,
  {cur, base}: Scope,
): number | undefined {
  return base === undefined ? undefined : bytesAt(cur) - bytesAt(base);
}

// Reads how much of a kind of memory was resident or swapped at a snapshot.
export function residentIn(timeline: SmapsTimeline, category: string) {
  return ({smapsTs}: SnapshotCluster): number => {
    const sizes = smapsTs === undefined ? undefined : timeline.get(smapsTs);
    return sizes?.get(category) ?? 0;
  };
}

// The trend of something whose size is known at every snapshot.
export function trendOver(
  title: string,
  bytesAt: (cluster: SnapshotCluster) => number,
  {clusters}: Scope,
): Trend | undefined {
  if (clusters.length < 2) return undefined;
  const points = clusters.map((c) => ({ts: c.ts, bytes: bytesAt(c)}));
  return {title, points: Promise.resolve(points)};
}

// Ranks the sizes at the snapshot, with how much each one changed since the
// baseline, if there is one. What was there then and is gone now counts as 0.
export function compareSizes(
  now: ReadonlyMap<string, number>,
  before: ReadonlyMap<string, number> | undefined,
): Array<{name: string; bytes: number; growth?: number}> {
  const names = new Set([...now.keys(), ...(before?.keys() ?? [])]);
  return byRank(
    Array.from(names, (name) => {
      const bytes = now.get(name) ?? 0;
      return {name, bytes, growth: before && bytes - (before.get(name) ?? 0)};
    }),
  );
}

// "+3 since #1", or undefined if there is nothing to compare with.
export function countChange(
  now: number,
  before: number | undefined,
  {base}: Scope,
): string | undefined {
  if (before === undefined || base === undefined) return undefined;
  return now === before
    ? `same as in ${snapLabel(base)}`
    : `${formatCountDelta(now - before)} since ${snapLabel(base)}`;
}

// "1 allocation", "128 allocations".
export function plural(count: number, noun: string): string {
  return `${count.toLocaleString()} ${noun}${count === 1 ? '' : 's'}`;
}

// The Java heap dumps behind the snapshots, oldest first. Several snapshots can
// share a dump.
export function dumpsOf({clusters}: Scope): HeapDump[] {
  const dumps = new Map<time, HeapDump>();
  for (const {javaDump} of clusters) {
    if (javaDump !== undefined) dumps.set(javaDump.ts, javaDump);
  }
  return Array.from(dumps.values()).sort((a, b) => (a.ts < b.ts ? -1 : 1));
}

export function sumBytes(
  parts: ReadonlyArray<{readonly bytes: number}> | undefined,
): number {
  return parts?.reduce((sum, p) => sum + p.bytes, 0) ?? 0;
}

// The way from native memory to the Java objects that own it.
export async function bitmapsOption(
  data: MemoryData,
  scope: Scope,
): Promise<Option | undefined> {
  const {javaDump} = scope.cur;
  if (javaDump === undefined) return undefined;
  const bitmaps = await data.bitmaps(scope.upid);
  const live = bitmaps.get(javaDump.ts);
  if (live === undefined) return undefined;
  const bytesAt = (c: SnapshotCluster) =>
    sumBytes(c.javaDump && bitmaps.get(c.javaDump.ts));
  return {
    label: 'Bitmaps',
    detail: `Pixels of ${plural(live.length, 'live Bitmap')}`,
    color: smapsCategoryColor('graphics'),
    step: {kind: 'bitmaps'},
    bytes: bytesAt(scope.cur),
    growth: growthOf(bytesAt, scope),
    series: scope.clusters.map(bytesAt),
  };
}
