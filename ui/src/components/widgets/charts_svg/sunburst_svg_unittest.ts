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
  annularArcPath,
  collectTree,
  labelArcPath,
  resolveZoomTrail,
  type SunburstSegment,
} from './sunburst_svg';

function seg(
  name: string,
  value: number,
  children: readonly SunburstSegment[] = [],
  opts?: {readonly key?: string; readonly color?: string},
): SunburstSegment {
  return {name, value, children, ...opts};
}

describe('collectTree', () => {
  test('partitions angular spans proportionally and skips non-positive nodes', () => {
    const root = seg('Root', 100, [
      seg('A', 60, [seg('A1', 40), seg('A2', 20)]),
      seg('Zero', 0),
      seg('Neg', -10),
      seg('B', 40),
    ]);

    const {rootNode, nodesByParent} = collectTree(root);
    expect(rootNode.x0).toBe(0);
    expect(rootNode.x1).toBe(1);
    expect(rootNode.maxDescendantDepth).toBe(2);

    const top = nodesByParent.get(rootNode.id) ?? [];
    expect(top.map((n) => n.seg.name)).toEqual(['A', 'B']);
    expect(top[0]?.x0).toBeCloseTo(0, 6);
    expect(top[0]?.x1).toBeCloseTo(0.6, 6);
    expect(top[1]?.x0).toBeCloseTo(0.6, 6);
    expect(top[1]?.x1).toBeCloseTo(1.0, 6);

    const aChildren = nodesByParent.get(top[0]?.id ?? '') ?? [];
    expect(aChildren.map((n) => n.seg.name)).toEqual(['A1', 'A2']);
    expect(aChildren[0]?.x0).toBeCloseTo(0, 6);
    expect(aChildren[0]?.x1).toBeCloseTo(0.4, 6);
    expect(aChildren[1]?.x0).toBeCloseTo(0.4, 6);
    expect(aChildren[1]?.x1).toBeCloseTo(0.6, 6);
  });

  test('preserves unaccounted remainder and prevents overflow past parent span', () => {
    const withGap = seg('Root', 100, [seg('Part', 40)]);
    const gapTree = collectTree(withGap);
    const part = (gapTree.nodesByParent.get(gapTree.rootNode.id) ?? [])[0];
    expect(part?.x0).toBeCloseTo(0, 6);
    expect(part?.x1).toBeCloseTo(0.4, 6);

    const overfull = seg('Root', 50, [seg('X', 60), seg('Y', 40)]);
    const overTree = collectTree(overfull);
    const children = overTree.nodesByParent.get(overTree.rootNode.id) ?? [];
    expect(children[0]?.x1).toBeCloseTo(0.6, 6);
    expect(children[1]?.x1).toBeCloseTo(1.0, 6);
  });

  test('disambiguates duplicate sibling names with unique ids and step keys', () => {
    const root = seg('Root', 100, [seg('Worker', 60), seg('Worker', 40)]);
    const {rootNode, nodesByParent} = collectTree(root);
    const children = nodesByParent.get(rootNode.id) ?? [];
    expect(children).toHaveLength(2);
    expect(children[0]?.id).not.toBe(children[1]?.id);
    expect(children[0]?.stepKey).not.toBe(children[1]?.stepKey);
  });

  test('assigns standard theme chart palette variables and child color-mix tints', () => {
    const root = seg('Root', 100, [
      seg('A', 60, [
        seg('A1', 30),
        seg('A2', 30, [], {color: 'var(--pf-chart-color-7)'}),
      ]),
      seg('B', 40),
    ]);
    const {rootNode, nodesByParent} = collectTree(root);
    expect(rootNode.color).toBe('var(--pf-chart-color-neutral)');

    const top = nodesByParent.get(rootNode.id) ?? [];
    expect(top[0]?.color).toBe('var(--pf-chart-color-1)');
    expect(top[1]?.color).toBe('var(--pf-chart-color-2)');

    const aKids = nodesByParent.get(top[0]?.id ?? '') ?? [];
    expect(aKids[0]?.color).toContain(
      'color-mix(in srgb, var(--pf-chart-color-1)',
    );
    expect(aKids[0]?.color).toContain('var(--pf-color-background)');
    expect(aKids[1]?.color).toBe('var(--pf-chart-color-7)');
  });
});

describe('annularArcPath', () => {
  test('sets largeArc flag based on sweep angle', () => {
    const small = annularArcPath(100, 100, 40, 80, 0, Math.PI / 2);
    expect(small).toContain('A 80.00 80.00 0 0 1');
    expect(small).toContain('L ');

    const large = annularArcPath(100, 100, 40, 80, 0, Math.PI * 1.5);
    expect(large).toContain('A 80.00 80.00 0 1 1');
    expect(large).toContain('L ');
  });

  test('splits full-circle rings into two 180-degree arcs without radial seam', () => {
    const full = annularArcPath(100, 100, 40, 80, -Math.PI / 2, Math.PI * 1.5);
    const arcMatches = full.match(/\bA /g) ?? [];
    expect(arcMatches).toHaveLength(4);
    expect(full).not.toContain(' L ');
  });
});

describe('labelArcPath', () => {
  test('reverses bottom-half arcs so text reads upright and handles full circles', () => {
    // Top half (centered at -PI/2 -> sin < 0): sweepFlag = 1
    const top = labelArcPath(100, 100, 60, -Math.PI * 0.75, -Math.PI * 0.25);
    expect(top.d).toContain(' 0 1 ');

    // Bottom half (centered at +PI/2 -> sin > 0): sweepFlag = 0
    const bottom = labelArcPath(100, 100, 60, Math.PI * 0.25, Math.PI * 0.75);
    expect(bottom.d).toContain(' 0 0 ');

    // Full circle falls back to upper semicircle
    const full = labelArcPath(100, 100, 60, -Math.PI / 2, Math.PI * 1.5);
    expect(full.arcLen).toBeCloseTo(60 * Math.PI, 4);
    expect(full.d).toContain(' 0 0 1 ');
  });
});

describe('resolveZoomTrail', () => {
  test('resolves valid paths, ignores leaves, and falls back when data changes', () => {
    const tree = collectTree(
      seg('Root', 100, [
        seg('A', 60, [seg('A1', 40, [seg('Leaf', 40)]), seg('A2', 20)]),
        seg('B', 40),
      ]),
    );

    const valid = resolveZoomTrail(tree.rootNode, tree.nodesByParent, [
      'A',
      'A1',
    ]);
    expect(valid.trail.map((n) => n.seg.name)).toEqual(['Root', 'A', 'A1']);
    expect(valid.focus.seg.name).toBe('A1');

    // Refuses to zoom into a leaf (A2 has no positive children).
    const toLeaf = resolveZoomTrail(tree.rootNode, tree.nodesByParent, [
      'A',
      'A2',
    ]);
    expect(toLeaf.trail.map((n) => n.seg.name)).toEqual(['Root', 'A']);

    // Falls back to deepest surviving ancestor if deeper node disappeared.
    const missing = resolveZoomTrail(tree.rootNode, tree.nodesByParent, [
      'A',
      'Removed',
      'Deeper',
    ]);
    expect(missing.trail.map((n) => n.seg.name)).toEqual(['Root', 'A']);
  });
});
