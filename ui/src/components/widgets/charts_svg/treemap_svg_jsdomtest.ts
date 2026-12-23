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

import m from 'mithril';
import {afterEach, beforeEach, describe, expect, test} from 'vitest';
import {
  type TreemapSegment,
  TreemapSvg,
  type TreemapSvgAttrs,
} from './treemap_svg';

function seg(
  name: string,
  value: number,
  children: readonly TreemapSegment[] = [],
): TreemapSegment {
  return {name, value, children};
}

function makeSampleData(): TreemapSegment {
  return seg('Total', 100, [
    seg('Anon', 60, [
      seg('Native', 40, [seg('libfoo.so', 40)]),
      seg('Java', 20),
    ]),
    seg('File', 40),
    seg('Zero', 0),
  ]);
}

class MockResizeObserver {
  observe() {}
  unobserve() {}
  disconnect() {}
}

let container: HTMLElement;
let origMatchMedia: typeof window.matchMedia | undefined;
let origResizeObserver: typeof globalThis.ResizeObserver | undefined;

beforeEach(() => {
  container = document.createElement('div');
  document.body.appendChild(container);
  origMatchMedia = window.matchMedia;
  origResizeObserver = globalThis.ResizeObserver;
  globalThis.ResizeObserver =
    MockResizeObserver as unknown as typeof ResizeObserver;
  // Stub prefers-reduced-motion so zoom transitions settle synchronously.
  window.matchMedia = ((query: string) =>
    ({
      matches: query === '(prefers-reduced-motion: reduce)',
      media: query,
      onchange: null,
      addListener: () => {},
      removeListener: () => {},
      addEventListener: () => {},
      removeEventListener: () => {},
      dispatchEvent: () => false,
    }) as MediaQueryList) as typeof window.matchMedia;
  // Seed CursorTooltip's global mouse position listener.
  document.dispatchEvent(
    new MouseEvent('mousemove', {clientX: 10, clientY: 10}),
  );
});

afterEach(() => {
  m.render(container, null);
  container.remove();
  if (origMatchMedia === undefined) {
    delete (window as {matchMedia?: typeof window.matchMedia}).matchMedia;
  } else {
    window.matchMedia = origMatchMedia;
  }
  if (origResizeObserver === undefined) {
    delete (globalThis as {ResizeObserver?: typeof ResizeObserver})
      .ResizeObserver;
  } else {
    globalThis.ResizeObserver = origResizeObserver;
  }
});

function mount(initialAttrs: TreemapSvgAttrs) {
  let attrs = initialAttrs;
  const rerender = (next?: Partial<TreemapSvgAttrs>) => {
    if (next !== undefined) {
      attrs = {...attrs, ...next};
    }
    m.render(container, m(TreemapSvg, attrs));
  };
  rerender();
  return {rerender};
}

function legendRow(name: string): HTMLButtonElement | undefined {
  return Array.from(
    container.querySelectorAll<HTMLButtonElement>(
      '.pf-hierarchy-chart__legend-row',
    ),
  ).find(
    (el) =>
      el.querySelector('.pf-hierarchy-chart__legend-name')?.textContent ===
      name,
  );
}

function clickLegend(name: string, rerender: () => void) {
  legendRow(name)!.click();
  rerender();
}

function focusName(): string | null | undefined {
  return container.querySelector('.pf-treemap__focus-name')?.textContent;
}

function crumbLabels(): ReadonlyArray<string | null> {
  return Array.from(
    container.querySelectorAll('.pf-hierarchy-chart__crumb'),
  ).map((el) => el.textContent);
}

describe('TreemapSvg', () => {
  test('renders groups, tiles, header, legend, and handles empty data', () => {
    mount({
      data: makeSampleData(),
      formatValue: (v) => `${v}B`,
    });

    expect(focusName()).toBe('Total');
    expect(container.querySelector('.pf-treemap__focus-val')?.textContent).toBe(
      '100B',
    );
    expect(container.querySelector('.pf-treemap__back-btn')).toBeNull();
    expect(container.querySelector('.pf-hierarchy-chart__crumbs')).toBeNull();
    // Anon is a group containing Native & Java; File is a leaf tile (3 tiles).
    expect(container.querySelectorAll('.pf-treemap__group')).toHaveLength(1);
    expect(container.querySelectorAll('.pf-treemap__tile')).toHaveLength(3);
    expect(container.querySelector('.pf-hierarchy-chart__legend')).toBeTruthy();

    mount({data: seg('Empty', 0), showLegend: false});
    expect(container.querySelectorAll('.pf-treemap__tile')).toHaveLength(0);
    expect(container.querySelector('.pf-hierarchy-chart__legend')).toBeNull();
  });

  test('ignores zoom on leaf clicks while firing onSegmentClick', () => {
    const clicked: string[] = [];
    const {rerender} = mount({
      data: makeSampleData(),
      onSegmentClick: (s) => clicked.push(s.name),
    });

    clickLegend('File', rerender);
    expect(clicked).toEqual(['File']);
    expect(container.querySelector('.pf-hierarchy-chart__crumbs')).toBeNull();
  });

  test('zooms into parent segments and updates header and breadcrumbs', () => {
    const clicked: string[] = [];
    const {rerender} = mount({
      data: makeSampleData(),
      onSegmentClick: (s) => clicked.push(s.name),
    });

    clickLegend('Anon', rerender);
    expect(clicked).toEqual(['Anon']);
    expect(crumbLabels()).toEqual(['Total', 'Anon']);
    expect(focusName()).toBe('Anon');
    expect(container.querySelector('.pf-treemap__focus-pct')?.textContent).toBe(
      '60.0%',
    );
    expect(container.querySelector('.pf-treemap__back-btn')).toBeTruthy();
  });

  test('back button steps out one level', () => {
    const {rerender} = mount({data: makeSampleData()});

    clickLegend('Anon', rerender);
    clickLegend('Native', rerender);
    expect(crumbLabels()).toEqual(['Total', 'Anon', 'Native']);

    container
      .querySelector<HTMLButtonElement>('.pf-treemap__back-btn')!
      .click();
    rerender();
    expect(focusName()).toBe('Anon');
    expect(crumbLabels()).toEqual(['Total', 'Anon']);
  });

  test('reset zoom breadcrumb returns to root', () => {
    const {rerender} = mount({data: makeSampleData()});

    clickLegend('Anon', rerender);
    clickLegend('Native', rerender);

    container
      .querySelector<HTMLButtonElement>('.pf-hierarchy-chart__crumb-reset')!
      .click();
    rerender();
    expect(container.querySelector('.pf-hierarchy-chart__crumbs')).toBeNull();
    expect(container.querySelector('.pf-treemap__back-btn')).toBeNull();
    expect(focusName()).toBe('Total');
  });

  test('respects zoomable: false and maxVisibleDepth: 1', () => {
    const clicked: string[] = [];
    const {rerender} = mount({
      data: makeSampleData(),
      zoomable: false,
      maxVisibleDepth: 1,
      onSegmentClick: (s) => clicked.push(s.name),
    });

    // Flat single-depth treemap: no nested groups, only 2 top-level tiles.
    expect(container.querySelectorAll('.pf-treemap__group')).toHaveLength(0);
    const tiles = container.querySelectorAll('.pf-treemap__tile');
    expect(tiles).toHaveLength(2);

    tiles[0]!.dispatchEvent(new MouseEvent('click', {bubbles: true}));
    rerender();
    expect(clicked).toEqual(['Anon']);
    expect(container.querySelector('.pf-hierarchy-chart__crumbs')).toBeNull();
  });

  test('falls back cleanly when data drops the zoomed subtree', () => {
    const {rerender} = mount({data: makeSampleData()});

    clickLegend('Anon', rerender);
    expect(focusName()).toBe('Anon');

    rerender({data: seg('Total', 40, [seg('File', 40)])});
    expect(container.querySelector('.pf-hierarchy-chart__crumbs')).toBeNull();
    expect(focusName()).toBe('Total');
  });

  test('syncs hover highlight across tiles, card footer, and legend', () => {
    const {rerender} = mount({data: makeSampleData()});

    const fileRow = legendRow('File')!;
    fileRow.dispatchEvent(new MouseEvent('mouseenter'));
    rerender();

    expect(
      container.querySelector('.pf-treemap__footer-name')?.textContent,
    ).toBe('File');
    expect(
      fileRow.classList.contains('pf-hierarchy-chart__legend-row--active'),
    ).toBe(true);
    expect(
      container.querySelectorAll('.pf-treemap__group--dimmed').length,
    ).toBe(1);

    fileRow.dispatchEvent(new MouseEvent('mouseleave'));
    rerender();
    expect(container.querySelector('.pf-treemap__footer-name')).toBeNull();
  });
});
