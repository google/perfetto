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

import {
  resolveTrail,
  squarify,
  type TreemapRect,
  type TreemapSegment,
} from './treemap_svg';

function rectArea(r: TreemapRect): number {
  return r.w * r.h;
}

function rectsOverlap(a: TreemapRect, b: TreemapRect): boolean {
  const eps = 1e-6;
  return (
    a.x + a.w > b.x + eps &&
    b.x + b.w > a.x + eps &&
    a.y + a.h > b.y + eps &&
    b.y + b.h > a.y + eps
  );
}

describe('squarify', () => {
  test('returns empty array for empty or non-positive inputs', () => {
    const bounds = {x: 0, y: 0, w: 100, h: 100};
    expect(squarify([], bounds)).toEqual([]);
    expect(
      squarify(
        [
          {item: 'a', value: 0},
          {item: 'b', value: -5},
        ],
        bounds,
      ),
    ).toEqual([]);
    expect(
      squarify([{item: 'a', value: 10}], {x: 0, y: 0, w: 0, h: 100}),
    ).toEqual([]);
  });

  test('single item fills bounds exactly', () => {
    const bounds = {x: 10, y: 20, w: 300, h: 200};
    const res = squarify([{item: 'only', value: 42}], bounds);
    expect(res).toHaveLength(1);
    expect(res[0]?.item).toBe('only');
    expect(res[0]?.rect).toEqual(bounds);
  });

  test('partitions bounds proportionally with zero overlap', () => {
    const bounds = {x: 5, y: 10, w: 600, h: 400};
    const items = [
      {item: 'A', value: 6},
      {item: 'B', value: 6},
      {item: 'C', value: 4},
      {item: 'D', value: 3},
      {item: 'E', value: 2},
      {item: 'F', value: 2},
      {item: 'G', value: 1},
    ];
    const totalValue = items.reduce((s, it) => s + it.value, 0);
    const totalArea = rectArea(bounds);

    const res = squarify(items, bounds);
    expect(res).toHaveLength(items.length);

    let sumArea = 0;
    for (const placed of res) {
      const r = placed.rect;
      expect(r.w).toBeGreaterThan(0);
      expect(r.h).toBeGreaterThan(0);
      expect(r.x).toBeGreaterThanOrEqual(bounds.x - 1e-6);
      expect(r.y).toBeGreaterThanOrEqual(bounds.y - 1e-6);
      expect(r.x + r.w).toBeLessThanOrEqual(bounds.x + bounds.w + 1e-6);
      expect(r.y + r.h).toBeLessThanOrEqual(bounds.y + bounds.h + 1e-6);

      const original = items.find((it) => it.item === placed.item);
      expect(original).toBeDefined();
      const expectedArea = ((original?.value ?? 0) / totalValue) * totalArea;
      expect(rectArea(r)).toBeCloseTo(expectedArea, 5);
      sumArea += rectArea(r);
    }

    expect(sumArea).toBeCloseTo(totalArea, 5);

    for (let i = 0; i < res.length; i++) {
      for (let j = i + 1; j < res.length; j++) {
        const a = res[i];
        const b = res[j];
        if (a !== undefined && b !== undefined) {
          expect(rectsOverlap(a.rect, b.rect)).toBe(false);
        }
      }
    }
  });

  test('sorts unsorted inputs descending without mutating caller array', () => {
    const items = [
      {item: 'small', value: 10},
      {item: 'large', value: 90},
    ];
    const snapshot = [...items];
    const res = squarify(items, {x: 0, y: 0, w: 200, h: 100});
    expect(items).toEqual(snapshot);
    expect(res[0]?.item).toBe('large');
    expect(res[1]?.item).toBe('small');
  });
});

describe('resolveTrail', () => {
  test('resolves zoom trail, preserves branch color lineage, and falls back on missing keys', () => {
    const root: TreemapSegment = {
      name: 'Root',
      value: 100,
      children: [
        {
          name: 'A',
          value: 60,
          children: [
            {
              name: 'A1',
              value: 40,
              children: [{name: 'Leaf', value: 40, children: []}],
            },
            {
              name: 'A2',
              value: 20,
              color: 'var(--pf-chart-color-7)',
              children: [],
            },
          ],
        },
        {name: 'B', value: 40, children: []},
      ],
    };

    const res = resolveTrail(root, ['A', 'A1']);
    expect(res.trail.map((s) => s.name)).toEqual(['Root', 'A', 'A1']);
    expect(res.branchColor).toBe('var(--pf-chart-color-1)');
    expect(res.depthFromBranch).toBe(1);

    const explicit = resolveTrail(root, ['A', 'A2']);
    expect(explicit.branchColor).toBe('var(--pf-chart-color-7)');
    expect(explicit.depthFromBranch).toBe(0);

    const fallback = resolveTrail(root, ['A', 'Removed']);
    expect(fallback.trail.map((s) => s.name)).toEqual(['Root', 'A']);
  });
});
