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

import {JavaHeap} from './java_heap';
import {makeIsAppClass} from './names';

// Builds a heap from [class, parent row, bytes] tuples, computing the retained
// sizes the way the dominator tree does.
function makeHeap(objects: ReadonlyArray<[string, number, number]>): JavaHeap {
  const classNames = Array.from(new Set(objects.map(([name]) => name)));
  const retained = objects.map(([, , bytes]) => bytes);
  objects.forEach(([, parent, bytes]) => {
    for (let p = parent; p !== -1; p = objects[p]![1]) retained[p]! += bytes;
  });
  return new JavaHeap(
    {
      id: Int32Array.from(objects, (_, i) => 100 + i),
      parent: Int32Array.from(objects, ([, parent]) => parent),
      cls: Int32Array.from(objects, ([name]) => classNames.indexOf(name)),
      bytes: Float64Array.from(objects, ([, , bytes]) => bytes),
      retained: Float64Array.from(retained),
      classNames,
    },
    makeIsAppClass('com.example'),
  );
}

const CACHE = 'com.example.Cache';
const SCREEN = 'com.example.Screen';
const NODE = 'java.util.HashMap$Node';
const BITMAP = 'android.graphics.Bitmap';

// Screen holds a cache of two bitmaps chained through map nodes, and a bitmap
// of its own. The last bitmap is held by the framework alone.
const HEAP = makeHeap([
  [SCREEN, -1, 1],
  [CACHE, 0, 2],
  [NODE, 1, 4],
  [BITMAP, 2, 100],
  [NODE, 2, 4],
  [BITMAP, 4, 200],
  [BITMAP, 0, 50],
  [BITMAP, -1, 1000],
]);

describe('JavaHeap', () => {
  test('charges every object once, to the nearest app class', () => {
    expect(HEAP.owners).toEqual(
      new Map([
        [SCREEN, 51],
        [CACHE, 310],
      ]),
    );
    expect(HEAP.unowned).toBe(1000);
  });

  test('counts nested instances of a class once in its retained size', () => {
    expect(HEAP.classes.get(NODE)).toEqual({instances: 2, retained: 308});
    expect(HEAP.classes.get(SCREEN)).toEqual({instances: 1, retained: 361});
  });

  test('lists what a class holds, biggest first', () => {
    expect(HEAP.holdings(CACHE)).toEqual([
      {name: BITMAP, bytes: 300, count: 2},
      {name: NODE, bytes: 8, count: 2},
      {name: CACHE, bytes: 2, count: 1},
    ]);
    expect(HEAP.holdings('com.example.Gone')).toEqual([]);
  });

  test('lists who holds a class, leaving out the framework', () => {
    expect(HEAP.holdersOf(BITMAP)).toEqual([
      {name: CACHE, bytes: 300, count: 2},
      {name: SCREEN, bytes: 50, count: 1},
    ]);
  });

  test('finds the largest instances and their owner', () => {
    expect(HEAP.largest(BITMAP, 2)).toEqual([
      {id: 107, bytes: 1000},
      {id: 105, bytes: 200},
    ]);
    expect(HEAP.ownerOf(105)).toBe(CACHE);
    expect(HEAP.ownerOf(107)).toBeUndefined();
    expect(HEAP.ownerOf(1)).toBeUndefined();
  });
});
