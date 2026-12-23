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

// The native branch: native heap → function that allocated → call stack.

import {formatBytesIec} from '../../../base/bytes_format';
import {memoryOverviewHref} from '../../dev.perfetto.Memscope/views/landing_page/memory_overview_route';
import {smapsCategoryColor} from '../../dev.perfetto.Memscope/views/landing_page/smaps_categories';
import type {SnapshotCluster} from '../../dev.perfetto.Memscope/views/landing_page/snapshot_clusters';
import {
  byRank,
  type Card,
  type Fact,
  isPresent,
  type Option,
  type OptionList,
  percent,
  rankOf,
  type RichText,
  type Scope,
  shareOf,
  type Trend,
} from '../card';
import type {MemoryData} from '../memory_data';
import {functionLabel, packageOf} from '../names';
import type {
  Allocator,
  AllocStack,
  NativeProfile,
  Unreleased,
} from '../native_profile';
import {
  bitmapsOption,
  growthOf,
  plural,
  residentIn,
  snapLabel,
  snapSelection,
  trendOver,
} from './common';

const COLOR = smapsCategoryColor('native');

// Bitmaps lead the way once they make up this much of what we're looking at.
const MOSTLY = 0.4;

const BITMAP_INSIGHT: RichText = [
  'This allocates the pixels of ',
  {b: 'Bitmaps'},
  '. They stay for as long as something holds the Java Bitmap, so find out ' +
    'who does.',
];

export async function nativeCard(
  data: MemoryData,
  scope: Scope,
): Promise<Card> {
  const {upid, cur, base} = scope;
  const profile = await data.native(upid, scope.processName);
  const residentAt = residentIn(await data.smaps(upid), 'native');
  const bitmaps = await bitmapsOption(data, scope);

  const profiledAt = (c: SnapshotCluster) =>
    profile === undefined ? 0 : bytesAt(profile, profile.total, c);
  const sizeAt = cur.smapsTs === undefined ? profiledAt : residentAt;
  const bytes = sizeAt(cur);

  const bitmapsLead = bitmaps !== undefined && bitmaps.bytes > bytes * MOSTLY;
  const lists = ownedByJava(
    bitmapsLead ? {...bitmaps, badge: 'Start here'} : bitmaps,
  );
  const allocators =
    profile === undefined ? [] : allocatorOptions(profile, scope);
  if (profile !== undefined) {
    lists.push({
      title:
        base === undefined
          ? 'Allocated and not freed, by function'
          : `Allocated since ${snapLabel(base)} and not freed, by function`,
      help:
        'Each allocation is charged to the innermost function of your app in ' +
        'its call stack, or to a library if your app is not in it.',
      options: allocators,
    });
  }

  const unseen = bytes - profiledAt(cur);
  return {
    kind: 'Region',
    title: 'Native heap',
    subtitle: 'What malloc and new handed out',
    icon: 'memory',
    color: COLOR,
    bytes,
    growth: growthOf(sizeAt, scope),
    measure: cur.smapsTs === undefined ? 'not freed yet' : 'resident + swapped',
    insight: nativeInsight(
      profile,
      bitmapsLead ? bitmaps : undefined,
      allocators,
    ),
    trend: trendOver('Native heap over time', sizeAt, scope),
    split:
      profile !== undefined && cur.smapsTs !== undefined && unseen > 0
        ? {
            title: 'What the profiler can explain',
            segments: [
              {
                label: 'Allocated while recording',
                bytes: profiledAt(cur),
                color: COLOR,
              },
              {
                label: 'Older, or allocator overhead',
                bytes: unseen,
                color: 'var(--pf-chart-color-neutral)',
              },
            ],
          }
        : undefined,
    lists,
    caveat:
      profile === undefined
        ? undefined
        : 'The profiler only sees what was allocated after recording ' +
          "started. It can't tell who made older allocations.",
    explorerHref: memoryOverviewHref.nativeView(
      upid,
      snapSelection(scope),
      'flamegraph',
    ),
  };
}

function nativeInsight(
  profile: NativeProfile | undefined,
  bitmaps: Option | undefined,
  allocators: readonly Option[],
): RichText | undefined {
  if (bitmaps !== undefined) {
    return [
      {b: formatBytesIec(bitmaps.bytes)},
      ' of this is pixels of Java ',
      {b: 'Bitmaps'},
      '. It is freed when the Bitmaps are collected, so look at who holds ' +
        'them rather than at who allocated them.',
    ];
  }
  if (profile === undefined) {
    return [
      'This trace has ',
      {b: 'no native heap profile'},
      ", so it can't say who allocated this. Record one with heapprofd.",
    ];
  }
  const top = allocators[0];
  if (top === undefined || rankOf(top) <= 0) return undefined;
  return [
    {b: top.label},
    ' made ',
    {b: percent(shareOf(top, allocators))},
    ' of the allocations that are still not freed.',
  ];
}

function allocatorOptions(profile: NativeProfile, scope: Scope): Option[] {
  const options = profile.allocators.map((a): Option => ({
    ...sizes(profile, a, scope),
    label: a.isAppCode ? functionLabel(a.name) : a.name,
    detail: [
      whereIs(a) ?? 'Native code',
      plural(countAt(profile, a, scope.cur), 'allocation'),
    ].join(' · '),
    isCode: true,
    color: COLOR,
    step: {kind: 'function', arg: a.name},
  }));
  const ranked = byRank(options.filter(isPresent));
  const rest = sizes(profile, profile.rest, scope);
  return rest.bytes > 0
    ? [...ranked, {...rest, label: 'Many small allocations'}]
    : ranked;
}

export async function functionCard(
  data: MemoryData,
  scope: Scope,
  name: string,
): Promise<Card> {
  const profile = await data.native(scope.upid, scope.processName);
  const allocator = profile?.allocator(name);
  if (profile === undefined || allocator === undefined) {
    throw new Error(`Nothing was allocated by ${name}`);
  }
  const bitmaps = await bitmapsLeadFrom(allocator, data, scope);
  const lists = ownedByJava(bitmaps);
  lists.push({
    title: 'Call stacks',
    options: byRank(
      allocator.stacks.map((s): Option => ({
        ...sizes(profile, s, scope),
        label: functionsIn(s, allocator) ?? 'Called by the system',
        detail: describeSites(profile, s, scope),
        isCode: true,
        color: COLOR,
        step: {kind: 'stack', arg: `${s.id}`},
      })),
    ).filter(isPresent),
  });

  return {
    kind: allocator.isAppCode ? 'Function' : 'Library',
    title: allocator.isAppCode ? functionLabel(name) : name,
    subtitle: whereIs(allocator),
    isCode: true,
    icon: allocator.isAppCode ? 'function' : 'extension',
    color: COLOR,
    ...sizes(profile, allocator, scope),
    measure: 'allocated here and not freed',
    insight: bitmaps && BITMAP_INSIGHT,
    facts: factsFor(profile, allocator, scope),
    trend: trendOf(profile, allocator),
    lists,
    explorerHref: memoryOverviewHref.nativeView(
      scope.upid,
      snapSelection(scope),
      'allocators',
    ),
  };
}

// The way to the Java side, if what is allocated is mostly pixels of Bitmaps.
async function bitmapsLeadFrom(
  allocator: Allocator,
  data: MemoryData,
  scope: Scope,
): Promise<Option | undefined> {
  if (allocator.bitmapShare < MOSTLY) return undefined;
  const bitmaps = await bitmapsOption(data, scope);
  return bitmaps && {...bitmaps, badge: 'Start here'};
}

function ownedByJava(bitmaps: Option | undefined): OptionList[] {
  if (bitmaps === undefined) return [];
  return [
    {
      title: 'Owned by Java objects',
      help:
        'Native memory that a Java object frees when it is collected. The ' +
        'way to get it back is to drop the object.',
      options: [bitmaps],
    },
  ];
}

function stackInsight(
  {name, isAppCode}: Allocator,
  live: number,
): RichText | undefined {
  if (live === 0 || !isAppCode) return undefined;
  return [
    {b: plural(live, 'allocation')},
    ` made here ${live === 1 ? 'is' : 'are'} still alive. Free them when they ` +
      'are no longer needed, or limit how many ',
    {b: functionLabel(name)},
    ' keeps.',
  ];
}

export async function stackCard(
  data: MemoryData,
  scope: Scope,
  id: number,
): Promise<Card> {
  const profile = await data.native(scope.upid, scope.processName);
  const found = profile?.stack(id);
  if (profile === undefined || found === undefined) {
    throw new Error(`There is no call stack ${id} in this trace`);
  }
  const {allocator, stack} = found;
  const bitmaps = await bitmapsLeadFrom(allocator, data, scope);
  const functions = functionsIn(stack, allocator);
  return {
    kind: 'Call stack',
    title: allocator.isAppCode ? functionLabel(allocator.name) : allocator.name,
    subtitle:
      functions && allocator.isAppCode ? `Called by ${functions}` : functions,
    isCode: true,
    icon: 'stacks',
    color: COLOR,
    ...sizes(profile, stack, scope),
    measure: 'allocated here and not freed',
    insight:
      bitmaps === undefined
        ? stackInsight(allocator, countAt(profile, stack, scope.cur))
        : BITMAP_INSIGHT,
    facts: factsFor(profile, stack, scope),
    trend: trendOf(profile, stack),
    stack: stack.frames,
    lists: ownedByJava(bitmaps),
    explorerHref: memoryOverviewHref.nativeView(
      scope.upid,
      snapSelection(scope),
      'tree',
    ),
  };
}

function bytesAt(
  profile: NativeProfile,
  part: Unreleased,
  {ts}: SnapshotCluster,
): number {
  return Math.max(0, part.bytes[profile.dumpAt(ts)] ?? 0);
}

function countAt(
  profile: NativeProfile,
  part: Unreleased,
  {ts}: SnapshotCluster,
): number {
  return Math.max(0, part.count[profile.dumpAt(ts)] ?? 0);
}

function sizes(profile: NativeProfile, part: Unreleased, scope: Scope) {
  const at = (c: SnapshotCluster) => bytesAt(profile, part, c);
  return {
    bytes: at(scope.cur),
    growth: growthOf(at, scope),
    series: Array.from(part.bytes),
  };
}

function trendOf(profile: NativeProfile, part: Unreleased): Trend | undefined {
  if (profile.times.length < 2) return undefined;
  return {
    title: 'Not freed, over time',
    points: Promise.resolve(
      profile.times.map((ts, i) => ({ts, bytes: Math.max(0, part.bytes[i]!)})),
    ),
  };
}

function factsFor(
  profile: NativeProfile,
  part: Allocator | AllocStack,
  scope: Scope,
): Fact[] {
  const bytes = bytesAt(profile, part, scope.cur);
  const live = countAt(profile, part, scope.cur);
  return [
    {label: 'Live allocations', value: live.toLocaleString()},
    {
      label: 'Average size',
      value: live > 0 ? formatBytesIec(Math.round(bytes / live)) : '-',
    },
    {
      label: 'Allocated in total',
      value: formatBytesIec(part.allocated),
      detail:
        part.allocated > 0
          ? `${percent(bytes / part.allocated)} not freed`
          : undefined,
    },
  ];
}

function describeSites(
  profile: NativeProfile,
  stack: AllocStack,
  scope: Scope,
): string {
  const live = countAt(profile, stack, scope.cur);
  const bytes = bytesAt(profile, stack, scope.cur);
  const count = plural(live, 'allocation');
  return live > 0
    ? `${count} · ${formatBytesIec(Math.round(bytes / live))} each`
    : count;
}

// The package of a Java function, or the library of a native one.
function whereIs({name, isAppCode, library}: Allocator): string | undefined {
  return isAppCode ? (packageOf(name) ?? library) : 'Not called by your code';
}

// What tells a stack from the others of its allocator: the functions that called
// it or, if it is a library, the functions in there that allocated.
function functionsIn(
  {frames}: AllocStack,
  {name}: Allocator,
): string | undefined {
  const relevant = frames.filter((f) => f.category !== 'runtime');
  const at = relevant.findIndex((f) => f.name === name);
  const labels = relevant
    .slice(at + 1, at + 3)
    .map((f) => functionLabel(f.name));
  return labels.join(' ← ') || undefined;
}
