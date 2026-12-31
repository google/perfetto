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

// The regions with nothing to drill into but their memory maps.

import {memoryOverviewHref} from '../../dev.perfetto.Memscope/views/landing_page/memory_overview_route';
import {
  SMAPS_CATEGORIES,
  smapsCategoryColor,
} from '../../dev.perfetto.Memscope/views/landing_page/smaps_categories';
import type {SnapshotCluster} from '../../dev.perfetto.Memscope/views/landing_page/snapshot_clusters';
import {FILE_BUCKETS} from '../../dev.perfetto.Memscope/views/landing_page/summary/memory_map';
import type {Card, Option, RichText, Scope} from '../card';
import type {MemoryData} from '../memory_data';
import {
  compareSizes,
  growthOf,
  residentIn,
  snapSelection,
  sumBytes,
  trendOver,
} from './common';
import {regionLabel} from './overview';

const MAX_MAPPINGS = 200;

const ICONS: Record<string, string> = {
  file: 'folder',
  graphics: 'layers',
  stack: 'table_rows',
};

const INSIGHTS: Record<string, RichText> = {
  file: [
    'Most of this is ',
    {b: 'reclaimable'},
    ': the kernel can drop it and read it from disk again. Shipping less code ' +
      'and fewer resources makes it smaller, but look at the heaps first.',
  ],
  graphics: [
    'Buffers shared with the ',
    {b: 'GPU'},
    '. They grow with the number and size of surfaces, textures and layers.',
  ],
  stack: [
    'Every thread has a stack, so this grows with the ',
    {b: 'number of threads'},
    '. Share thread pools instead of starting threads.',
  ],
  java: [
    'The ',
    {b: 'runtime'},
    ' and the dex code of the app. It grows with the amount of code that runs, ' +
      'not with the objects you create.',
  ],
};

export async function mapsCard(
  data: MemoryData,
  scope: Scope,
  category: string,
): Promise<Card> {
  const {upid, cur} = scope;
  if (!SMAPS_CATEGORIES.some((c) => c.key === category)) {
    throw new Error(`There is no kind of memory called ${category}`);
  }
  const sizeAt = residentIn(await data.smaps(upid), category);
  const mappings =
    cur.smapsTs === undefined
      ? []
      : await data.mappings(upid, cur.smapsTs, category);

  return {
    kind: 'Region',
    title: category === 'java' ? 'Java memory maps' : regionLabel(category),
    icon: ICONS[category] ?? 'table_rows',
    color: smapsCategoryColor(category),
    bytes: sizeAt(cur),
    growth: growthOf(sizeAt, scope),
    measure: 'resident + swapped',
    insight: INSIGHTS[category],
    trend: trendOver('Over time', sizeAt, scope),
    split:
      category === 'file'
        ? {
            title: 'What the files are',
            segments: FILE_BUCKETS.map((b) => ({
              label: b.label,
              color: b.color,
              bytes: sumBytes(mappings.filter((f) => f.fileBucket === b.key)),
            })).filter((s) => s.bytes > 0),
          }
        : undefined,
    lists: [
      {
        title: 'Memory maps',
        options: await mappingOptions(data, scope, category),
      },
    ],
    explorerHref: memoryOverviewHref.smaps(
      upid,
      snapSelection(scope),
      category === 'file'
        ? 'files'
        : category === 'graphics'
          ? 'graphics'
          : 'anon',
    ),
  };
}

export async function mappingOptions(
  data: MemoryData,
  scope: Scope,
  category: string,
): Promise<Option[]> {
  const load = async (c: SnapshotCluster) =>
    new Map(
      c.smapsTs === undefined
        ? []
        : (await data.mappings(scope.upid, c.smapsTs, category)).map(
            (mapping) => [mapping.path, mapping.bytes] as const,
          ),
    );
  return compareSizes(
    await load(scope.cur),
    scope.base && (await load(scope.base)),
  )
    .slice(0, MAX_MAPPINGS)
    .map(({name, bytes, growth}) => ({
      ...nameOf(name),
      isCode: true,
      color: smapsCategoryColor(category),
      bytes,
      growth,
    }));
}

// Splits a path into the file name and where it is. Anonymous maps are named
// like "[anon:dalvik-main space]".
function nameOf(path: string): {label: string; detail?: string} {
  if (path === '') return {label: '(no name)'};
  if (path.startsWith('/memfd:heapprofd')) {
    return {label: path, detail: 'From the profiler: only while recording'};
  }
  const anon = /^\[anon:(?:dalvik-)?(.*)\]$/.exec(path)?.[1];
  if (anon !== undefined) return {label: anon, detail: 'Anonymous'};
  const slash = path.lastIndexOf('/');
  if (slash <= 0) return {label: path};
  return {label: path.slice(slash + 1), detail: path.slice(0, slash)};
}
