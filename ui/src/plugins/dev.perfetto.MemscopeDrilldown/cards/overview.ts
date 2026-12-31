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

// The first card: how much memory the process uses, and which part of it to
// look at first.

import {formatBytesIec} from '../../../base/bytes_format';
import {formatDelta} from '../../dev.perfetto.Memscope/views/landing_page/mem_format';
import {memoryOverviewHref} from '../../dev.perfetto.Memscope/views/landing_page/memory_overview_route';
import {
  SMAPS_CATEGORIES,
  smapsCategoryColor,
} from '../../dev.perfetto.Memscope/views/landing_page/smaps_categories';
import type {SnapshotCluster} from '../../dev.perfetto.Memscope/views/landing_page/snapshot_clusters';
import {
  byRank,
  type Card,
  type Fact,
  type Option,
  percent,
  rankOf,
  type RichText,
  type Scope,
  shareOf,
} from '../card';
import type {MemoryData} from '../memory_data';
import type {Step} from '../trail';
import {
  growthOf,
  residentIn,
  snapLabel,
  snapSelection,
  sumBytes,
} from './common';

// Growth below this share of the baseline is not worth chasing.
const MIN_GROWTH = 0.02;

// A part of the process's memory, and how to read its size at a snapshot.
interface Region {
  readonly label: string;
  readonly detail: string;
  readonly color: string;
  readonly step: Step;
  readonly bytesAt: (cluster: SnapshotCluster) => number;
}

const CATEGORY_DETAIL: Record<string, string> = {
  native: 'malloc and new, including the pixels of Bitmaps',
  java: 'Java and Kotlin objects, and the runtime itself',
  file: 'Code, APKs and other files. Mostly reclaimable.',
  graphics: 'GPU buffers mapped by the process',
  stack: 'Stacks of its threads',
  other: 'Memory with no telling label',
};

const CATEGORY_LABEL: Record<string, string> = {
  native: 'Native heap',
  java: 'Java heap',
  file: 'Files and code',
};

export function regionLabel(category: string): string {
  return (
    CATEGORY_LABEL[category] ??
    SMAPS_CATEGORIES.find((c) => c.key === category)?.label ??
    category
  );
}

function categoryStep(category: string): Step {
  return category === 'native' || category === 'java'
    ? {kind: category}
    : {kind: 'maps', arg: category};
}

export async function overviewCard(
  data: MemoryData,
  scope: Scope,
): Promise<Card> {
  const {clusters, cur, base} = scope;
  const regions = await loadRegions(data, scope);
  const totalAt = (c: SnapshotCluster) =>
    regions.reduce((sum, r) => sum + r.bytesAt(c), 0);

  const options = byRank(
    regions.map((r): Option => ({
      label: r.label,
      detail: r.detail,
      color: r.color,
      step: r.step,
      bytes: r.bytesAt(cur),
      growth: growthOf(r.bytesAt, scope),
      series: clusters.map(r.bytesAt),
    })),
  );
  const top = options[0];
  const bytes = totalAt(cur);
  const growth = growthOf(totalAt, scope);
  const isGrowing =
    base !== undefined && (growth ?? 0) > totalAt(base) * MIN_GROWTH;
  const startAt =
    top !== undefined && (base === undefined || isGrowing) ? top : undefined;

  return {
    kind: 'Overview',
    title: scope.processName ?? 'Unnamed process',
    icon: 'monitoring',
    color: 'var(--pf-color-primary)',
    bytes,
    growth,
    measure:
      cur.smapsTs !== undefined ? 'resident + swapped' : 'in the heaps we saw',
    insight: insightFor(scope, options, bytes, growth, startAt),
    facts: factsFor(scope, totalAt),
    composition:
      clusters.length > 1
        ? {
            snapshots: clusters,
            regions: regions.map((r) => ({
              label: r.label,
              color: r.color,
              bytes: clusters.map(r.bytesAt),
            })),
          }
        : undefined,
    // With a single snapshot there is no chart to show how it is made up.
    split:
      clusters.length === 1
        ? {
            title: 'What it is made of',
            segments: regions
              .map((r) => ({
                label: r.label,
                color: r.color,
                bytes: r.bytesAt(cur),
              }))
              .filter((s) => s.bytes > 0),
          }
        : undefined,
    lists: [
      {
        title: base === undefined ? 'Where the memory is' : 'Where it grew',
        options: options.map((o) =>
          o === startAt ? {...o, badge: 'Start here'} : o,
        ),
      },
    ],
    caveat:
      cur.smapsTs === undefined
        ? 'This trace has no memory maps (smaps), so only the heaps that were ' +
          'recorded are shown, not everything the process uses.'
        : undefined,
    explorerHref: memoryOverviewHref.summary(scope.upid, snapSelection(scope)),
  };
}

async function loadRegions(data: MemoryData, scope: Scope): Promise<Region[]> {
  const {upid, clusters, processName} = scope;
  if (clusters.some((c) => c.smapsTs !== undefined)) {
    const timeline = await data.smaps(upid);
    return SMAPS_CATEGORIES.map((c) => ({
      label: regionLabel(c.key),
      detail: CATEGORY_DETAIL[c.key] ?? '',
      color: c.color,
      step: categoryStep(c.key),
      bytesAt: residentIn(timeline, c.key),
    })).filter((r) => clusters.some((c) => r.bytesAt(c) > 0));
  }

  // Without memory maps, settle for the heaps that were dumped or profiled.
  const regions: Region[] = [];
  if (clusters.some((c) => c.javaDump !== undefined)) {
    const stats = await data.dumpStats(upid);
    const bitmaps = await data.bitmaps(upid);
    regions.push({
      label: 'Java heap',
      detail: 'Java and Kotlin objects',
      color: smapsCategoryColor('java'),
      step: {kind: 'java'},
      bytesAt: ({javaDump}) => (javaDump && stats.get(javaDump.ts)?.total) ?? 0,
    });
    if (bitmaps.size > 0) {
      regions.push({
        label: 'Bitmap pixels',
        detail: 'Native memory owned by Java Bitmaps',
        color: smapsCategoryColor('graphics'),
        step: {kind: 'bitmaps'},
        bytesAt: ({javaDump}) => sumBytes(javaDump && bitmaps.get(javaDump.ts)),
      });
    }
  }
  const profile = await data.native(upid, processName);
  if (profile !== undefined) {
    regions.push({
      label: 'Native heap',
      detail: 'malloc and new, since recording started',
      color: smapsCategoryColor('native'),
      step: {kind: 'native'},
      bytesAt: ({ts}) => profile.total.bytes[profile.dumpAt(ts)] ?? 0,
    });
  }
  return regions;
}

function insightFor(
  scope: Scope,
  options: readonly Option[],
  bytes: number,
  growth: number | undefined,
  startAt: Option | undefined,
): RichText | undefined {
  const {base} = scope;
  if (base === undefined) {
    if (startAt === undefined) return undefined;
    return [
      'The biggest part is ',
      {b: startAt.label},
      ', ',
      {b: percent(shareOf(startAt, options))},
      ` of ${formatBytesIec(bytes)}. Start there.`,
    ];
  }
  if (startAt === undefined || rankOf(startAt) <= 0) {
    return [
      {b: 'Memory is not growing'},
      ` since ${snapLabel(base)}. If it is still too much, switch to `,
      {b: "What's big"},
      ' to see what uses it.',
    ];
  }
  return [
    'Memory grew by ',
    {b: formatBytesIec(growth ?? 0)},
    ` since ${snapLabel(base)}, `,
    {b: percent(shareOf(startAt, options))},
    ' of it in ',
    {b: startAt.label},
    '. Start there.',
  ];
}

function factsFor(
  {clusters, cur, base}: Scope,
  totalAt: (c: SnapshotCluster) => number,
): Fact[] {
  if (clusters.length < 2) return [];
  const peak = clusters.reduce((a, b) => (totalAt(b) > totalAt(a) ? b : a));
  const facts: Fact[] = [
    {
      label: 'Peak',
      value: formatBytesIec(totalAt(peak)),
      detail: `at ${snapLabel(peak)}`,
    },
  ];
  const minutes =
    base === undefined ? 0 : Math.abs(Number(cur.ts - base.ts)) / 60e9;
  if (base !== undefined && minutes > 0) {
    facts.push({
      label: 'Pace',
      value: formatDelta((totalAt(cur) - totalAt(base)) / minutes),
      detail: 'per minute, on average',
    });
  }
  return facts;
}
