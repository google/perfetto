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
  type SunburstSegment,
  SunburstSvg,
  type SunburstSvgAttrs,
} from './sunburst_svg';

function seg(
  name: string,
  value: number,
  children: readonly SunburstSegment[] = [],
): SunburstSegment {
  return {name, value, children};
}

function makeSampleData(): SunburstSegment {
  return seg('Total', 100, [
    seg('Anon', 60, [
      seg('Native', 40, [seg('libfoo.so', 40)]),
      seg('Java', 20),
    ]),
    seg('File', 40),
    seg('Zero', 0),
  ]);
}

let container: HTMLElement;
let origMatchMedia: typeof window.matchMedia | undefined;

beforeEach(() => {
  container = document.createElement('div');
  document.body.appendChild(container);
  origMatchMedia = window.matchMedia;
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
});

function mount(initialAttrs: SunburstSvgAttrs) {
  let attrs = initialAttrs;
  const rerender = (next?: Partial<SunburstSvgAttrs>) => {
    if (next !== undefined) {
      attrs = {...attrs, ...next};
    }
    m.render(container, m(SunburstSvg, attrs));
  };
  rerender();
  return {rerender};
}

describe('SunburstSvg', () => {
  test('renders slices, center readout, legend, and handles empty data', () => {
    mount({
      data: makeSampleData(),
      formatValue: (v) => `${v}B`,
    });

    expect(
      container.querySelector('.pf-sunburst__center-name')?.textContent,
    ).toBe('Total');
    expect(
      container.querySelector('.pf-sunburst__center-value')?.textContent,
    ).toBe('100B');
    expect(
      container.querySelector('.pf-sunburst__center-sub')?.textContent,
    ).toBe('100%');
    // 5 positive descendants: Anon, Native, libfoo.so, Java, File (Zero skipped).
    expect(container.querySelectorAll('.pf-sunburst__slice')).toHaveLength(5);
    expect(container.querySelector('.pf-hierarchy-chart__crumbs')).toBeNull();
    expect(container.querySelector('.pf-hierarchy-chart__legend')).toBeTruthy();

    mount({data: seg('Empty', 0), showLegend: false});
    expect(container.querySelectorAll('.pf-sunburst__slice')).toHaveLength(0);
    expect(container.querySelector('.pf-hierarchy-chart__legend')).toBeNull();
  });

  test('zooms in, ignores leaf clicks, steps out via center, and resets via breadcrumb', () => {
    const clicked: string[] = [];
    const {rerender} = mount({
      data: makeSampleData(),
      onSegmentClick: (s) => clicked.push(s.name),
    });

    const legendRow = (name: string) =>
      Array.from(
        container.querySelectorAll<HTMLButtonElement>(
          '.pf-hierarchy-chart__legend-row',
        ),
      ).find(
        (el) =>
          el.querySelector('.pf-hierarchy-chart__legend-name')?.textContent ===
          name,
      );

    // Clicking a leaf fires callback without zooming.
    legendRow('File')!.click();
    rerender();
    expect(clicked).toEqual(['File']);
    expect(container.querySelector('.pf-hierarchy-chart__crumbs')).toBeNull();

    // Clicking a parent zooms in.
    legendRow('Anon')!.click();
    rerender();
    expect(clicked).toEqual(['File', 'Anon']);
    expect(
      Array.from(container.querySelectorAll('.pf-hierarchy-chart__crumb')).map(
        (el) => el.textContent,
      ),
    ).toEqual(['Total', 'Anon']);
    expect(
      container.querySelector('.pf-sunburst__center-name')?.textContent,
    ).toBe('Anon');
    expect(
      container.querySelector('.pf-sunburst__center-sub')?.textContent,
    ).toBe('← Zoom out');

    // Drill one level deeper into Native.
    legendRow('Native')!.click();
    rerender();
    expect(
      Array.from(container.querySelectorAll('.pf-hierarchy-chart__crumb')).map(
        (el) => el.textContent,
      ),
    ).toEqual(['Total', 'Anon', 'Native']);

    // Clicking center donut steps out one level (back to Anon).
    container
      .querySelector('.pf-sunburst__center')!
      .dispatchEvent(new MouseEvent('click', {bubbles: true}));
    rerender();
    expect(
      container.querySelector('.pf-sunburst__center-name')?.textContent,
    ).toBe('Anon');

    // Clicking "Reset zoom" returns to root.
    container
      .querySelector<HTMLButtonElement>('.pf-hierarchy-chart__crumb-reset')!
      .click();
    rerender();
    expect(container.querySelector('.pf-hierarchy-chart__crumbs')).toBeNull();
    expect(
      container.querySelector('.pf-sunburst__center-name')?.textContent,
    ).toBe('Total');
  });

  test('respects zoomable: false and maxVisibleDepth', () => {
    const clicked: string[] = [];
    const {rerender} = mount({
      data: makeSampleData(),
      zoomable: false,
      maxVisibleDepth: 1,
      onSegmentClick: (s) => clicked.push(s.name),
    });

    // Only depth-1 slices (Anon, File); Anon has hidden children.
    const slices = container.querySelectorAll('.pf-sunburst__slice');
    expect(slices).toHaveLength(2);
    expect(
      container.querySelectorAll('.pf-sunburst__slice--has-more'),
    ).toHaveLength(1);

    slices[0]!.dispatchEvent(new MouseEvent('click', {bubbles: true}));
    rerender();
    expect(clicked).toEqual(['Anon']);
    expect(container.querySelector('.pf-hierarchy-chart__crumbs')).toBeNull();
  });

  test('falls back cleanly when data drops the zoomed subtree', () => {
    const {rerender} = mount({data: makeSampleData()});

    const anonRow = Array.from(
      container.querySelectorAll<HTMLButtonElement>(
        '.pf-hierarchy-chart__legend-row',
      ),
    ).find(
      (el) =>
        el.querySelector('.pf-hierarchy-chart__legend-name')?.textContent ===
        'Anon',
    );
    anonRow!.click();
    rerender();
    expect(
      container.querySelector('.pf-sunburst__center-name')?.textContent,
    ).toBe('Anon');

    // Replace data with a tree that no longer contains Anon.
    rerender({data: seg('Total', 40, [seg('File', 40)])});
    expect(container.querySelector('.pf-hierarchy-chart__crumbs')).toBeNull();
    expect(
      container.querySelector('.pf-sunburst__center-name')?.textContent,
    ).toBe('Total');
  });

  test('syncs hover highlight across slices, center readout, and legend', () => {
    const {rerender} = mount({data: makeSampleData()});

    const fileRow = Array.from(
      container.querySelectorAll<HTMLButtonElement>(
        '.pf-hierarchy-chart__legend-row',
      ),
    ).find(
      (el) =>
        el.querySelector('.pf-hierarchy-chart__legend-name')?.textContent ===
        'File',
    )!;
    fileRow.dispatchEvent(new MouseEvent('mouseenter'));
    rerender();

    expect(
      container.querySelector('.pf-sunburst__center-name')?.textContent,
    ).toBe('File');
    expect(
      fileRow.classList.contains('pf-hierarchy-chart__legend-row--active'),
    ).toBe(true);
    expect(
      container.querySelectorAll('.pf-sunburst__slice--dimmed').length,
    ).toBeGreaterThan(0);

    fileRow.dispatchEvent(new MouseEvent('mouseleave'));
    rerender();
    expect(
      container.querySelector('.pf-sunburst__center-name')?.textContent,
    ).toBe('Total');
  });
});
