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

// The Java branch: Java heap → class that holds memory → object, plus the
// bitmaps and the garbage.

import {formatBytesIec} from '../../../base/bytes_format';
import type {time} from '../../../base/time';
import {fmtHex} from '../../dev.perfetto.Memscope/heap_dump_explorer/format';
import type {
  Field,
  HeapDump,
} from '../../dev.perfetto.Memscope/heap_dump_explorer/types';
import {formatDelta} from '../../dev.perfetto.Memscope/views/landing_page/mem_format';
import {memoryOverviewHref} from '../../dev.perfetto.Memscope/views/landing_page/memory_overview_route';
import {smapsCategoryColor} from '../../dev.perfetto.Memscope/views/landing_page/smaps_categories';
import type {SnapshotCluster} from '../../dev.perfetto.Memscope/views/landing_page/snapshot_clusters';
import {
  byRank,
  type Card,
  type Fact,
  isPresent,
  type ObjectField,
  type Option,
  type OptionList,
  type PathNode,
  percent,
  rankOf,
  type RetentionPath,
  type RichText,
  type Scope,
  shareOf,
  type SizePoint,
} from '../card';
import type {HeapSummary, Holding, JavaHeap} from '../java_heap';
import type {DumpStats, HeapPath, MemoryData} from '../memory_data';
import {classLabel, makeIsAppClass, splitField, staticsOf} from '../names';
import {
  bitmapsOption,
  compareSizes,
  countChange,
  dumpsOf,
  growthOf,
  plural,
  residentIn,
  snapLabel,
  snapSelection,
  sumBytes,
  trendOver,
} from './common';
import {mappingOptions} from './mappings';

const COLOR = smapsCategoryColor('java');
const BITMAP_COLOR = smapsCategoryColor('graphics');
const RUNTIME_COLOR = '#8d6e63';
const NEUTRAL = 'var(--pf-chart-color-neutral)';

// How many instances of a class to find paths for: the ones that hold most.
const MAX_PATHS = 100;
// Paths shown on a card. The rest are too rare to matter.
const MAX_SHOWN_PATHS = 3;
const MAX_INSTANCES = 50;
const MAX_FIELDS = 40;
// A class that has less than this share of the heap is not worth pointing out.
const MIN_SHARE = 0.05;
// Loading a dump takes a while, so trends sample at most this many.
const MAX_TREND_DUMPS = 20;

export async function javaCard(data: MemoryData, scope: Scope): Promise<Card> {
  const {upid, cur, base, clusters} = scope;
  const residentAt = residentIn(await data.smaps(upid), 'java');
  const stats = await data.dumpStats(upid);
  const heapAt = (c: SnapshotCluster) =>
    (c.javaDump && stats.get(c.javaDump.ts)?.total) ?? 0;
  const sizeAt = cur.smapsTs === undefined ? heapAt : residentAt;

  const common = {
    kind: 'Region',
    title: 'Java heap',
    subtitle: 'What the garbage collector manages',
    icon: 'local_cafe',
    color: COLOR,
    bytes: sizeAt(cur),
    growth: growthOf(sizeAt, scope),
    measure: cur.smapsTs === undefined ? 'heap size' : 'resident + swapped',
    trend: trendOver('Java heap over time', sizeAt, scope),
    explorerHref: memoryOverviewHref.javaView(
      upid,
      snapSelection(scope),
      'overview',
    ),
  };

  if (cur.javaDump === undefined) {
    return {
      ...common,
      insight: [
        'This trace has ',
        {b: 'no Java heap dump'},
        ", so it can't say what is in the heap. Record one to find out.",
      ],
      lists: [
        {
          title: 'Memory maps',
          options: await mappingOptions(data, scope, 'java'),
        },
      ],
    };
  }

  const garbageAt = garbageIn(stats);
  const liveAt = (c: SnapshotCluster) => heapAt(c) - garbageAt(c);
  const runtimeAt = (c: SnapshotCluster) => Math.max(0, sizeAt(c) - heapAt(c));
  const segment = (
    label: string,
    at: (c: SnapshotCluster) => number,
    color: string,
  ) => ({label, bytes: at(cur), growth: growthOf(at, scope), color});

  const heap = await data.heap(cur.javaDump);
  const baseHeap = base?.javaDump && (await data.heapSummary(base.javaDump));
  const owners = ownerOptions(heap, baseHeap);
  const leaks = await data.leakedActivities(cur.javaDump);
  const lists: OptionList[] = [];
  if (leaks.length > 0) {
    lists.push({
      title: 'Leaked activities',
      help: 'Activities that were destroyed but that something still holds.',
      options: leaks.map((l) => ({
        ...classOption(l.name, `${plural(l.count, 'instance')} · destroyed`),
        bytes: l.bytes,
        badge: 'Leak',
      })),
    });
  }
  lists.push({
    title: 'Kept alive by your classes, with native memory',
    help:
      'Java objects, and the native memory they own, charged to the nearest ' +
      'of your classes that keeps them alive. Every object is counted once.',
    options: owners,
  });
  const others: Option[] = [
    {
      label: 'Garbage',
      detail: 'Dead objects that GC has not collected yet',
      color: NEUTRAL,
      step: {kind: 'garbage'},
      bytes: garbageAt(cur),
      growth: growthOf(garbageAt, scope),
      series: clusters.map(garbageAt),
    },
    {
      label: 'Runtime and dex code',
      detail: 'Memory maps of ART that hold no objects of yours',
      color: RUNTIME_COLOR,
      step: {kind: 'maps', arg: 'java'},
      bytes: runtimeAt(cur),
      growth: growthOf(runtimeAt, scope),
      series: clusters.map(runtimeAt),
    },
  ];
  const bitmaps = await bitmapsOption(data, scope);
  if (bitmaps !== undefined) others.push(bitmaps);
  if (others.some(isPresent)) {
    lists.push({
      title: 'Also worth a look',
      options: byRank(others.filter(isPresent)),
    });
  }

  return {
    ...common,
    insight: javaInsight(scope, common.growth, garbageAt, owners, leaks),
    split: {
      title: 'What it is made of',
      segments: [
        segment('Live objects', liveAt, COLOR),
        segment('Garbage', garbageAt, NEUTRAL),
        segment('Runtime and dex code', runtimeAt, RUNTIME_COLOR),
      ].filter((s) => s.bytes > 0),
    },
    lists,
  };
}

function javaInsight(
  scope: Scope,
  growth: number | undefined,
  garbageAt: (c: SnapshotCluster) => number,
  owners: readonly Option[],
  leaks: readonly Holding[],
): RichText {
  const {base} = scope;
  const leak = leaks[0];
  if (leak !== undefined) {
    return [
      {b: `${leak.count} destroyed ${classLabel(leak.name)}`},
      " can't be collected because something still holds ",
      leak.count === 1 ? 'it' : 'them',
      '. That is a leak: open it to see what.',
    ];
  }
  const text: Array<string | {b: string}> = [];
  const garbageGrowth = growthOf(garbageAt, scope);
  if (
    growth !== undefined &&
    garbageGrowth !== undefined &&
    growth > 0 &&
    garbageGrowth > growth / 2
  ) {
    text.push(
      {b: formatDelta(garbageGrowth)},
      ' of the change is ',
      {b: 'garbage'},
      ' that GC has not collected yet, which is not a leak. ',
    );
  }
  const top = owners.find((o) => o.step !== undefined);
  if (top === undefined || shareOf(top, owners) < MIN_SHARE) {
    text.push(
      base === undefined
        ? 'Your classes keep little of it alive. The rest is the framework.'
        : `Your classes keep little more alive than in ${snapLabel(base)}.`,
    );
  } else {
    text.push(
      {b: top.label},
      ' keeps ',
      {b: formatBytesIec(rankOf(top))},
      base === undefined ? ' alive' : ` more alive than in ${snapLabel(base)}`,
      ', the most of your classes, counting the native memory that its ' +
        'objects own.',
    );
  }
  return text;
}

// Reads how many bytes of garbage there were at a snapshot.
function garbageIn(stats: ReadonlyMap<time, DumpStats>) {
  return ({javaDump}: SnapshotCluster) => {
    const s = javaDump && stats.get(javaDump.ts);
    return s === undefined ? 0 : s.total - s.reachable;
  };
}

function ownerOptions(heap: JavaHeap, base: HeapSummary | undefined): Option[] {
  return byRank([
    ...compareSizes(heap.owners, base?.owners)
      .slice(0, MAX_INSTANCES)
      .map(({name, bytes, growth}) => ({
        ...classOption(name, mostlyHolds(heap, name)),
        bytes,
        growth,
      })),
    {
      label: 'The framework',
      detail: 'Not held by any of your classes',
      color: NEUTRAL,
      bytes: heap.unowned,
      growth: base && heap.unowned - base.unowned,
    },
  ]).filter(isPresent);
}

function mostlyHolds(heap: JavaHeap, owner: string): string | undefined {
  const top = heap.holdings(owner)[0];
  if (top === undefined || top.name === owner) return undefined;
  return `Mostly ${top.count.toLocaleString()} × ${classLabel(top.name)}`;
}

export async function classCard(
  data: MemoryData,
  scope: Scope,
  name: string,
): Promise<Card> {
  const dump = requireDump(scope);
  const baseDump = scope.base?.javaDump;
  const heap = await data.heap(dump);
  const baseHeap = baseDump && (await data.heap(baseDump));
  const none = {instances: 0, retained: 0};
  const stat = heap.classes.get(name) ?? none;
  const baseStat = baseHeap && (baseHeap.classes.get(name) ?? none);
  if (stat === none && (baseStat ?? none) === none) {
    throw new Error(`There is no live ${classLabel(name)} in this heap dump`);
  }

  const isApp = makeIsAppClass(scope.processName);
  const instances = heap.largest(name, MAX_PATHS);
  const paths = groupPaths(
    await data.pathsTo(instances.map((o) => o.id)),
    isApp,
    name,
  );
  const holdings = holdingOptions(
    heap.holdings(name),
    baseHeap?.holdings(name),
    (count) => plural(count, 'instance'),
  ).filter((o) => o.step?.arg !== name);
  const holders = holdingOptions(
    heap.holdersOf(name),
    baseHeap?.holdersOf(name),
    (count) => `Holds ${plural(count, 'instance')}`,
  ).filter((o) => o.step?.arg !== name);

  const lists: OptionList[] = [];
  if (holdings.length > 0) {
    lists.push({
      title: 'What it holds',
      total: heap.owners.get(name),
      options: holdings,
    });
  }
  if (!isApp(name) && holders.length > 0) {
    lists.push({title: 'Held by your classes', options: holders});
  }
  lists.push({
    title: stat.instances === 1 ? 'The instance' : 'Biggest instances',
    total: stat.retained,
    options: instances.slice(0, MAX_INSTANCES).map((o) => ({
      label: `${classLabel(name)} ${fmtHex(o.id)}`,
      isCode: true,
      color: COLOR,
      step: {kind: 'object', arg: `${o.id}`} as const,
      bytes: o.bytes,
    })),
  });

  return {
    kind: 'Class',
    title: classLabel(name),
    subtitle: staticsOf(name) ?? name,
    isCode: true,
    icon: 'category',
    color: COLOR,
    bytes: stat.retained,
    growth: baseStat && stat.retained - baseStat.retained,
    measure: 'kept alive, with native memory',
    insight: pathInsight(paths, instances.length),
    facts: [
      {
        label: 'Instances',
        value: stat.instances.toLocaleString(),
        detail: countChange(stat.instances, baseStat?.instances, scope),
      },
    ],
    trend:
      dumpsOf(scope).length > 1
        ? {
            title: 'Kept alive, over time',
            points: classTrend(data, scope, name),
          }
        : undefined,
    paths:
      paths.length > 0
        ? {
            title:
              stat.instances > instances.length
                ? `What keeps the biggest ${instances.length} alive`
                : `What keeps ${stat.instances === 1 ? 'it' : 'them'} alive`,
            paths: paths.slice(0, MAX_SHOWN_PATHS),
          }
        : undefined,
    lists,
    explorerHref: memoryOverviewHref.javaClassObjects(
      scope.upid,
      snapSelection(scope),
      name,
    ),
  };
}

async function classTrend(
  data: MemoryData,
  scope: Scope,
  name: string,
): Promise<SizePoint[]> {
  const dumps = dumpsOf(scope);
  const every = Math.ceil(dumps.length / MAX_TREND_DUMPS);
  const points: SizePoint[] = [];
  for (const dump of dumps.filter((_, i) => i % every === 0)) {
    const heap = await data.heapSummary(dump);
    points.push({
      ts: dump.ts,
      bytes: heap.classes.get(name)?.retained ?? 0,
    });
  }
  return points;
}

export async function objectCard(
  data: MemoryData,
  scope: Scope,
  id: number,
): Promise<Card> {
  const object = await data.object(requireDump(scope), id);
  if (object === undefined) {
    throw new Error(`There is no object ${fmtHex(id)} in this trace`);
  }
  const {row} = object;
  const isApp = makeIsAppClass(scope.processName);
  const paths = groupPaths(await data.pathsTo([id]), isApp);
  const own = row.shallowJava + row.shallowNative;
  const facts: Fact[] = [
    {
      label: 'Own size',
      value: formatBytesIec(own),
      detail:
        row.shallowNative > 0
          ? `${formatBytesIec(row.shallowNative)} of it native`
          : undefined,
    },
  ];
  if (object.isArrayInstance) {
    facts.push({label: 'Length', value: object.arrayLength.toLocaleString()});
  }
  if (row.str !== null) {
    facts.push({label: 'Value', value: `"${ellipsize(row.str, 60)}"`});
  }

  return {
    kind: 'Object',
    title: `${classLabel(row.className)} ${fmtHex(id)}`,
    subtitle: staticsOf(row.className) ?? row.className,
    isCode: true,
    icon: 'data_object',
    color: COLOR,
    bytes: row.retainedTotal,
    measure: 'kept alive, with native memory',
    insight: pathInsight(paths, 1),
    facts,
    image: object.bitmap ?? undefined,
    paths: paths.length > 0 ? {title: 'What keeps it alive', paths} : undefined,
    lists:
      object.dominated.length > 0
        ? [
            {
              title: 'What it keeps alive',
              total: row.retainedTotal,
              options: object.dominated.slice(0, MAX_INSTANCES).map((o) => ({
                label: `${classLabel(o.className)} ${fmtHex(o.id)}`,
                detail:
                  o.str !== null ? `"${ellipsize(o.str, 60)}"` : undefined,
                isCode: true,
                color: COLOR,
                step: {kind: 'object', arg: `${o.id}`} as const,
                bytes: o.retainedTotal,
              })),
            },
          ]
        : [],
    fields: [
      ...[...object.staticFields, ...object.instanceFields].map(fieldRow),
      ...object.arrayElems
        .filter((e) => e.value.kind === 'ref')
        .map((e) => fieldRow({...e, name: `[${e.idx}]`, typeName: ''})),
    ].slice(0, MAX_FIELDS),
    explorerHref: memoryOverviewHref.javaObject(
      scope.upid,
      snapSelection(scope),
      id,
    ),
  };
}

function fieldRow({name, value}: Field): ObjectField {
  const field = splitField(name).name;
  if (value.kind === 'prim') return {name: field, value: value.v};
  return {
    name: field,
    value: value.str !== null ? `"${ellipsize(value.str, 60)}"` : value.display,
    bytes: (value.retainedJava ?? 0) + (value.retainedNative ?? 0),
    step: {kind: 'object', arg: `${value.id}`},
  };
}

function ellipsize(s: string, max: number): string {
  return s.length > max ? `${s.slice(0, max)}…` : s;
}

export async function garbageCard(
  data: MemoryData,
  scope: Scope,
): Promise<Card> {
  const dump = requireDump(scope);
  const stats = await data.dumpStats(scope.upid);
  const baseDump = scope.base?.javaDump;
  const garbageAt = garbageIn(stats);
  return {
    kind: 'Java heap',
    title: 'Garbage',
    subtitle: 'Dead objects that GC has not collected yet',
    icon: 'recycling',
    color: NEUTRAL,
    bytes: garbageAt(scope.cur),
    growth: growthOf(garbageAt, scope),
    measure: 'waiting for GC',
    insight: [
      'This is ',
      {b: 'not a leak'},
      ': the next GC frees it. A lot of it means the app allocates fast, ' +
        'which costs CPU time. Reusing the biggest of these objects helps.',
    ],
    trend: trendOver('Garbage over time', garbageAt, scope),
    lists: [
      {
        title: 'By class',
        options: holdingOptions(
          await data.garbage(dump),
          baseDump && (await data.garbage(baseDump)),
          (count) => plural(count, 'object'),
        ).map((o) => ({...o, color: NEUTRAL, step: undefined})),
      },
    ],
  };
}

export async function bitmapsCard(
  data: MemoryData,
  scope: Scope,
): Promise<Card> {
  const dump = requireDump(scope);
  const byDump = await data.bitmaps(scope.upid);
  const bitmapsAt = ({javaDump}: SnapshotCluster) =>
    (javaDump && byDump.get(javaDump.ts)) ?? [];
  const live = bitmapsAt(scope.cur);
  const old = scope.base && bitmapsAt(scope.base);
  const heap = await data.heap(dump);
  const baseHeap =
    scope.base?.javaDump && (await data.heap(scope.base.javaDump));

  // Groups the bitmaps of both snapshots the same way, to compare them.
  const group = (
    keyOf: (heap: JavaHeap, b: (typeof live)[number]) => string,
    describe: (key: string, count: number) => Omit<Option, 'bytes'>,
  ): Option[] => {
    const now = Map.groupBy(live, (b) => keyOf(heap, b));
    const before =
      baseHeap && Map.groupBy(old ?? [], (b) => keyOf(baseHeap, b));
    const totals = (groups: typeof now) =>
      new Map(Array.from(groups, ([key, group]) => [key, sumBytes(group)]));
    return compareSizes(totals(now), before && totals(before)).map(
      ({name, bytes, growth}) => ({
        ...describe(name, now.get(name)?.length ?? 0),
        bytes,
        growth,
      }),
    );
  };

  const holders = group(
    (h, b) => h.ownerOf(b.id) ?? '',
    (owner, count) =>
      owner === ''
        ? {
            label: 'The framework',
            detail: `${plural(count, 'Bitmap')} not held by any of your classes`,
            color: NEUTRAL,
          }
        : classOption(owner, `Holds ${plural(count, 'Bitmap')}`),
  );
  const sizes = group(
    (_, b) => b.size ?? 'Unknown size',
    (size, count) => ({
      label: size,
      detail: plural(count, 'Bitmap'),
      color: BITMAP_COLOR,
    }),
  );
  const biggest = live
    .slice()
    .sort((a, b) => b.bytes - a.bytes)
    .slice(0, MAX_INSTANCES);
  const topHolder = holders.find((h) => h.step !== undefined);

  return {
    kind: 'Java objects',
    title: 'Bitmaps',
    subtitle: 'Images in memory, with their pixels',
    icon: 'photo_library',
    color: BITMAP_COLOR,
    bytes: sumBytes(live),
    growth: old && sumBytes(live) - sumBytes(old),
    measure: 'pixels and objects',
    insight:
      topHolder !== undefined && topHolder.bytes > 0
        ? [
            {b: topHolder.label},
            ' holds ',
            {b: percent(topHolder.bytes / sumBytes(live))},
            ' of this memory. Open it to see why it keeps them.',
          ]
        : undefined,
    facts: [
      {
        label: 'Bitmaps',
        value: live.length.toLocaleString(),
        detail: countChange(live.length, old?.length, scope),
      },
      ...(biggest[0] !== undefined
        ? [
            {
              label: 'Biggest',
              value: formatBytesIec(biggest[0].bytes),
              detail: biggest[0].size,
            },
          ]
        : []),
    ],
    trend: trendOver('Bitmaps over time', (c) => sumBytes(bitmapsAt(c)), scope),
    lists: [
      {title: 'Who holds them', options: holders},
      {title: 'By dimensions', options: sizes},
      {
        title: 'Biggest Bitmaps',
        total: sumBytes(live),
        options: biggest.map((b) => ({
          label: `Bitmap ${fmtHex(b.id)}`,
          detail: b.size,
          isCode: true,
          color: BITMAP_COLOR,
          step: {kind: 'object', arg: `${b.id}`} as const,
          bytes: b.bytes,
        })),
      },
    ],
    explorerHref: memoryOverviewHref.javaBitmaps(
      scope.upid,
      snapSelection(scope),
    ),
  };
}

function classOption(name: string, detail?: string): Omit<Option, 'bytes'> {
  return {
    label: classLabel(name),
    detail,
    isCode: true,
    color: COLOR,
    step: {kind: 'class', arg: name},
  };
}

// The biggest holdings, or the ones that grew most if there is a baseline.
function holdingOptions(
  now: readonly Holding[],
  before: readonly Holding[] | undefined,
  describe: (count: number) => string,
): Option[] {
  const byName = (holdings: readonly Holding[]) =>
    new Map(holdings.map((h) => [h.name, h.bytes]));
  const counts = new Map(now.map((h) => [h.name, h.count]));
  return compareSizes(byName(now), before && byName(before))
    .slice(0, MAX_INSTANCES)
    .map(({name, bytes, growth}) => ({
      ...classOption(name, describe(counts.get(name) ?? 0)),
      bytes,
      growth,
    }));
}

// Merges the paths that the same reference of the app is to blame for: the last
// one its own code makes. What comes after that is the inside of collections,
// where it makes no difference in which bucket an object ended up. `className`
// is the class whose card this is for, if any: there is no need to link to it.
export function groupPaths(
  paths: ReadonlyArray<HeapPath>,
  isApp: (className: string) => boolean,
  className?: string,
): RetentionPath[] {
  const culpritOf = (path: HeapPath) =>
    path.findLastIndex(({field}) => {
      const {declaredBy} = splitField(field);
      return declaredBy !== undefined && isApp(declaredBy);
    });
  const groups = Map.groupBy(paths.map(simplifyPath), (path) => {
    const culprit = culpritOf(path);
    return path
      .slice(0, culprit === -1 ? undefined : culprit + 1)
      .map((n) => `${n.className} ${n.field}`)
      .join('\n');
  });
  return Array.from(groups.values(), (group) => {
    const shortest = group.reduce((a, b) => (b.length < a.length ? b : a));
    const culprit = culpritOf(shortest);
    const holder = shortest[culprit];
    const statics = holder && staticsOf(holder.className);
    return {
      count: group.length,
      bytes: group.reduce((sum, path) => sum + (path.at(-1)?.bytes ?? 0), 0),
      culprit:
        holder &&
        `${classLabel(statics ?? holder.className)}.${splitField(holder.field).name}`,
      isStatic: statics !== undefined,
      nodes: shortest.map((n, i): PathNode => ({
        label: classLabel(n.className),
        field: splitField(n.field).name || undefined,
        isApp: isApp(n.className),
        isCulprit: i === culprit,
        root: n.rootType && rootLabel(n.rootType),
        step:
          n.className === className
            ? undefined
            : group.length === 1
              ? {kind: 'object', arg: `${n.id}`}
              : {kind: 'class', arg: n.className},
      })),
    };
  }).sort((a, b) => b.bytes - a.bytes);
}

// 'ROOT_JNI_GLOBAL' → 'JNI global'.
function rootLabel(rootType: string): string {
  return rootType
    .replace(/^ROOT_/, '')
    .replaceAll('_', ' ')
    .toLowerCase()
    .replace(/^(?:jni|vm|.)/, (start) => start.toUpperCase());
}

function simplifyPath(path: HeapPath): HeapPath {
  // Statics are held by their class loader, which something in the framework
  // holds. That part is the same for every app and explains nothing.
  const statics = path.findLastIndex((n) => staticsOf(n.className));
  return (
    path
      .slice(Math.max(0, statics))
      // Of a chain of list or hash table nodes, only keep the last.
      .filter((n, i, nodes) => n.className !== nodes[i + 1]?.className)
  );
}

function pathInsight(
  paths: readonly RetentionPath[],
  total: number,
): RichText | undefined {
  const top = paths[0];
  if (top?.culprit === undefined) return undefined;
  const who =
    total === 1
      ? 'It is'
      : top.count === total
        ? `All ${total.toLocaleString()} are`
        : `${percent(top.count / total)} are`;
  const text = [`${who} kept alive by `, {b: top.culprit}];
  return top.isStatic
    ? [
        ...text,
        ', a ',
        {b: 'static field'},
        ', which lasts as long as the process. Clear it, or limit what it can ' +
          'hold.',
      ]
    : [...text, '. Clear that reference when it is no longer needed.'];
}

function requireDump({cur}: Scope): HeapDump {
  if (cur.javaDump === undefined) {
    throw new Error('This snapshot has no Java heap dump');
  }
  return cur.javaDump;
}
