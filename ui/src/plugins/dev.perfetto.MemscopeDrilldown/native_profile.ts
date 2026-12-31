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

// Native allocations of one process (heapprofd), with every call stack charged
// to the innermost function of the app, i.e. the code someone can change.

import {Time, type time} from '../../base/time';
import type {Engine} from '../../trace_processor/engine';
import {
  LONG,
  NUM,
  NUM_NULL,
  STR,
  STR_NULL,
} from '../../trace_processor/query_result';
import {
  categorizeFrame,
  extractProcessToken,
} from '../dev.perfetto.Memscope/views/landing_page/summary/frame_categories';
import type {StackFrame} from './card';
import {makeIsAppFunction} from './names';

// Frames are only loaded for this many call stacks, the ones that peak highest.
const MAX_STACKS = 1000;

// Allocations that hold the pixels of a Java Bitmap.
const BITMAP_FRAME_RE =
  /\bBitmap::allocate\w*Bitmap\b|^android\.graphics\.(?:Bitmap|BitmapFactory|ImageDecoder)\./;

// The bytes and allocations not freed yet at each profile dump.
export interface Unreleased {
  readonly bytes: Float64Array;
  readonly count: Float64Array;
}

export interface AllocStack extends Unreleased {
  readonly id: number;
  readonly frames: readonly StackFrame[];
  // Everything allocated here over the trace, freed or not.
  readonly allocated: number;
}

// The app function, or failing that the library, that a group of stacks is
// charged to.
export interface Allocator extends Unreleased {
  readonly name: string;
  readonly isAppCode: boolean;
  readonly library?: string;
  // The share of the stacks' allocations that are Bitmap pixels.
  readonly bitmapShare: number;
  readonly allocated: number;
  readonly stacks: readonly AllocStack[];
}

// What one call stack allocated (positive) and freed (negative) in one dump.
export interface AllocDelta {
  readonly stackId: number;
  readonly dump: number;
  readonly bytes: number;
  readonly count: number;
  readonly allocated: number;
}

export class NativeProfile {
  readonly allocators: readonly Allocator[];
  readonly total: Unreleased;
  // Stacks whose frames were not loaded because they are too small.
  readonly rest: Unreleased;

  constructor(
    readonly times: readonly time[],
    stacks: readonly AllocStack[],
    rest: Unreleased,
  ) {
    this.rest = rest;
    this.allocators = groupByAllocator(stacks, times.length);
    this.total = sumUnreleased([...stacks, rest], times.length);
  }

  // The dump that says what was unreleased at `ts`: the last one before it.
  // Returns -1 if nothing had been profiled yet.
  dumpAt(ts: time): number {
    return this.times.findLastIndex((t) => t <= ts);
  }

  allocator(name: string): Allocator | undefined {
    return this.allocators.find((a) => a.name === name);
  }

  stack(id: number): {allocator: Allocator; stack: AllocStack} | undefined {
    for (const allocator of this.allocators) {
      const stack = allocator.stacks.find((s) => s.id === id);
      if (stack !== undefined) return {allocator, stack};
    }
    return undefined;
  }
}

// The function to blame for a call stack: the innermost one of the app, or
// failing that the library that called the allocator.
export function chargeTo(frames: readonly StackFrame[]): {
  readonly name: string;
  readonly isAppCode: boolean;
  readonly library?: string;
} {
  const app = frames.find((f) => f.category === 'app');
  if (app !== undefined) {
    return {name: app.name, isAppCode: true, library: app.library};
  }
  const system = frames.find((f) => f.category === 'system') ?? frames[0];
  return {name: system?.library ?? 'unknown', isAppCode: false};
}

// Stacks that differ only in runtime frames (e.g. the same code interpreted and
// compiled) look the same to the user, so merge them.
export function mergeStacks(
  stacks: readonly AllocStack[],
  dumps: number,
): AllocStack[] {
  const groups = Map.groupBy(stacks, (s) =>
    s.frames
      .filter((f) => f.category !== 'runtime')
      .map((f) => f.name)
      .join('\n'),
  );
  return Array.from(groups.values(), (group) => {
    const biggest = group.reduce((a, b) => (b.allocated > a.allocated ? b : a));
    return {
      id: biggest.id,
      frames: biggest.frames,
      allocated: group.reduce((sum, s) => sum + s.allocated, 0),
      ...sumUnreleased(group, dumps),
    };
  });
}

function groupByAllocator(
  stacks: readonly AllocStack[],
  dumps: number,
): Allocator[] {
  const groups = Map.groupBy(stacks, (s) => chargeTo(s.frames).name);
  return Array.from(groups.values(), (group) => {
    const allocated = group.reduce((sum, s) => sum + s.allocated, 0);
    const bitmaps = group
      .filter((s) => s.frames.some((f) => BITMAP_FRAME_RE.test(f.name)))
      .reduce((sum, s) => sum + s.allocated, 0);
    return {
      ...chargeTo(group[0]!.frames),
      ...sumUnreleased(group, dumps),
      allocated,
      bitmapShare: allocated > 0 ? bitmaps / allocated : 0,
      stacks: mergeStacks(group, dumps),
    };
  });
}

function sumUnreleased(
  parts: readonly Unreleased[],
  dumps: number,
): Unreleased {
  const bytes = new Float64Array(dumps);
  const count = new Float64Array(dumps);
  for (const p of parts) {
    for (let i = 0; i < dumps; i++) {
      bytes[i]! += p.bytes[i]!;
      count[i]! += p.count[i]!;
    }
  }
  return {bytes, count};
}

// Turns per-dump changes into running totals, one per call stack.
export function accumulate(
  deltas: readonly AllocDelta[],
  dumps: number,
): Array<Omit<AllocStack, 'frames'>> {
  return Array.from(
    Map.groupBy(deltas, (d) => d.stackId),
    ([id, changes]) => {
      const bytes = new Float64Array(dumps);
      const count = new Float64Array(dumps);
      let allocated = 0;
      for (const d of changes) {
        bytes[d.dump]! += d.bytes;
        count[d.dump]! += d.count;
        allocated += d.allocated;
      }
      for (let i = 1; i < dumps; i++) {
        bytes[i]! += bytes[i - 1]!;
        count[i]! += count[i - 1]!;
      }
      return {id, bytes, count, allocated};
    },
  );
}

export async function loadNativeProfile(
  engine: Engine,
  upid: number,
  processName: string | undefined,
): Promise<NativeProfile | undefined> {
  // The ART heap can be sampled through heapprofd too, but frees of Java
  // objects are not recorded, so it says nothing about what is still alive.
  const res = await engine.query(`
    SELECT
      callsite_id AS stack_id,
      ts,
      SUM(size) AS bytes,
      SUM(count) AS count,
      SUM(MAX(size, 0)) AS allocated
    FROM heap_profile_allocation
    WHERE upid = ${upid} AND heap_name IS NOT 'com.android.art'
    GROUP BY callsite_id, ts
    ORDER BY ts
  `);
  const times: time[] = [];
  const deltas: AllocDelta[] = [];
  for (
    const it = res.iter({
      stack_id: NUM,
      ts: LONG,
      bytes: NUM,
      count: NUM,
      allocated: NUM,
    });
    it.valid();
    it.next()
  ) {
    const ts = Time.fromRaw(it.ts);
    if (times.at(-1) !== ts) times.push(ts);
    deltas.push({
      stackId: it.stack_id,
      dump: times.length - 1,
      bytes: it.bytes,
      count: it.count,
      allocated: it.allocated,
    });
  }
  if (times.length === 0) return undefined;

  const all = accumulate(deltas, times.length).sort(
    (a, b) => Math.max(...b.bytes) - Math.max(...a.bytes),
  );
  const frames = await loadFrames(
    engine,
    all.slice(0, MAX_STACKS).map((s) => s.id),
    processName,
  );
  return new NativeProfile(
    times,
    all
      .slice(0, MAX_STACKS)
      .map((s) => ({...s, frames: frames.get(s.id) ?? []})),
    sumUnreleased(all.slice(MAX_STACKS), times.length),
  );
}

async function loadFrames(
  engine: Engine,
  stackIds: readonly number[],
  processName: string | undefined,
): Promise<Map<number, StackFrame[]>> {
  const res = await engine.query(`
    INCLUDE PERFETTO MODULE callstacks.stack_profile;

    WITH
      picked(callsite_id) AS (
        VALUES ${stackIds.map((id) => `(${id})`).join(',')}
      ),
      chain(stack_id, node_id, depth) AS (
        SELECT p.callsite_id, f.id, 0
        FROM picked p
        JOIN _callstack_spc_forest f USING (callsite_id)
        WHERE f.is_leaf_function_in_callsite_frame
        UNION ALL
        SELECT c.stack_id, f.parent_id, c.depth + 1
        FROM chain c
        JOIN _callstack_spc_forest f ON f.id = c.node_id
        WHERE f.parent_id IS NOT NULL AND c.depth < 128
      )
    SELECT
      c.stack_id AS stack_id,
      ifnull(f.name, '') AS name,
      m.name AS mapping,
      f.source_file AS source_file,
      f.line_number AS line_number
    FROM chain c
    JOIN _callstack_spc_forest f ON f.id = c.node_id
    LEFT JOIN stack_profile_mapping m ON f.mapping_id = m.id
    ORDER BY c.stack_id, c.depth
  `);
  const categorize = makeCategorize(processName);
  const frames = new Map<number, StackFrame[]>();
  for (
    const it = res.iter({
      stack_id: NUM,
      name: STR,
      mapping: STR_NULL,
      source_file: STR_NULL,
      line_number: NUM_NULL,
    });
    it.valid();
    it.next()
  ) {
    let stack = frames.get(it.stack_id);
    if (stack === undefined) {
      stack = [];
      frames.set(it.stack_id, stack);
    }
    const name = it.name.trim();
    const mapping = it.mapping ?? undefined;
    stack.push({
      name: name || '(no symbol)',
      library: mapping && libraryName(mapping),
      source:
        it.source_file !== null
          ? `${it.source_file}:${it.line_number ?? '?'}`
          : undefined,
      category: categorize(name, mapping),
    });
  }
  return frames;
}

// Memscope's categories, but stricter about what is the app's own code: not the
// libraries that are compiled into it, like androidx and the C++ templates.
function makeCategorize(processName: string | undefined) {
  const token = extractProcessToken(processName);
  const isAppFunction = makeIsAppFunction(processName);
  return (name: string, mapping?: string): StackFrame['category'] => {
    if (name === '') return 'runtime';
    // ART can extract dex files from the APK into anonymous memory, called
    // "[anon:dalvik-classes.dex extracted in memory from <package>@base.apk]".
    // That is the app's code just like a mapping under /data/app.
    const isOwnDex =
      token !== undefined &&
      mapping?.includes(`extracted in memory from ${token}@`) === true;
    const category = categorizeFrame(
      name,
      isOwnDex ? '/data/app/base.apk' : mapping,
      token,
    );
    return category === 'app' && !isAppFunction(name) ? 'system' : category;
  };
}

function libraryName(mapping: string): string {
  if (mapping.includes('extracted in memory')) return 'base.apk';
  return mapping.slice(mapping.lastIndexOf('/') + 1).replace(' (deleted)', '');
}
