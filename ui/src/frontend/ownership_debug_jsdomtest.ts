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

import {vi} from 'vitest';
import {featureName} from '../base/feature_name';
import type {TraceLoadId} from '../core/analytics/analytics_impl';
import type {UsagePreview} from '../core/analytics/plugin_usage_reporter';
import {attributionKey} from '../core/ownership';
import {buildOwnersTable, OwnershipOverlay} from './ownership_debug';

// jsdom has no layout: no element has a box, so the boxes leave the whole
// screen unattributed. The point lookup is faked to find a labeled element
// in the left half of the window, so the two disagree there.
let labeled: HTMLElement;
const elementFromPoint = document.elementFromPoint;

beforeEach(() => {
  labeled = document.createElement('div');
  labeled.setAttribute('data-owner', 'com.example.A');
  document.body.append(labeled);
  document.elementFromPoint = (x: number) =>
    x < window.innerWidth / 2 ? labeled : null;
  // jsdom has no canvas.
  vi.spyOn(HTMLCanvasElement.prototype, 'getContext').mockReturnValue(null);
});

afterEach(() => {
  document.elementFromPoint = elementFromPoint;
  labeled.remove();
  vi.restoreAllMocks();
});

// An overlay on analytics with usage measuring off.
const ownershipOverlay = new OwnershipOverlay(() => ({
  usagePreview: () => undefined,
}));

// The owners table as text: the header row, then one row per owner, each
// starting with the (empty) swatch.
function tableRows(): string[][] {
  const cells = Array.from(
    document.querySelector('.pf-ownership-overlay__table')?.children ?? [],
  ).map((c) => c.textContent ?? '');
  const rows: string[][] = [];
  for (let i = 0; i < cells.length; i += 6) rows.push(cells.slice(i, i + 6));
  return rows;
}

function titles(): Array<string | null> {
  return Array.from(
    document.querySelectorAll('.pf-ownership-overlay__title'),
  ).map((t) => t.textContent);
}

describe('ownershipOverlay', () => {
  test("lists each owner's share of the screen now", () => {
    ownershipOverlay.toggle();
    expect(tableRows()).toEqual([
      ['', 'owner', 'current %', 'interval %', 'mouse s', 'actions'],
      ['', 'unattributed', '100', '–', '–', '–'],
    ]);
    ownershipOverlay.toggle();
  });

  test('lists where the boxes and the point lookup disagree', () => {
    ownershipOverlay.toggle();
    expect(titles()[1]).toMatch(/^Disagreements: [1-9]\d* of \d+ points$/);
    expect(
      document.querySelector('.pf-ownership-overlay__diff')?.textContent,
    ).toMatch(/^\d+ × div: page com\.example\.A ≠ snapshot unattributed$/);
    ownershipOverlay.toggle();
  });

  test('previews the usage counted so far', () => {
    const overlay = new OwnershipOverlay(() => ({
      usagePreview: () => ({
        elapsedMs: 42_000,
        counts: new Map([
          [
            'com.example.A',
            {screenSamples: 700, mouseMs: 250, interactions: 1},
          ],
        ]),
      }),
    }));
    overlay.toggle();
    expect(titles()[0]).toBe(
      'Interval 0:42 / 1:00 · trace none · next report: 1 rows',
    );
    expect(tableRows().slice(1)).toEqual([
      ['', 'com.example.A', '0', '100', '0.3', '1'],
      ['', 'unattributed', '100', '0', '0.0', '0'],
    ]);
    overlay.toggle();
  });

  test('says when usage is not measured', () => {
    ownershipOverlay.toggle();
    expect(titles()).toContain(
      'Usage: not measured (advanced analytics is off)',
    );
    ownershipOverlay.toggle();
  });

  test('shows raw numbers while Alt is held', () => {
    ownershipOverlay.toggle();
    window.dispatchEvent(new KeyboardEvent('keydown', {key: 'Alt'}));
    expect(tableRows()[1]).toEqual(['', 'unattributed', '1000', '–', '–', '–']);
    window.dispatchEvent(new KeyboardEvent('keyup', {key: 'Alt'}));
    expect(tableRows()[1]?.[2]).toBe('100');
    ownershipOverlay.toggle();
  });

  test('listens for keys only while shown', () => {
    const remove = vi.spyOn(window, 'removeEventListener');
    ownershipOverlay.toggle();
    ownershipOverlay.toggle();
    const removed = remove.mock.calls.map(([type]) => type);
    expect(removed).toEqual(expect.arrayContaining(['keydown', 'keyup']));
  });

  test('shows owner/feature in the cursor readout and disagreements', () => {
    labeled.setAttribute('data-feature', 'estimates_tab');
    ownershipOverlay.toggle();
    window.dispatchEvent(
      new MouseEvent('pointermove', {bubbles: true, clientX: 10, clientY: 10}),
    );
    expect(
      document.querySelector('.pf-ownership-overlay__cursor')?.textContent,
    ).toContain('page: com.example.A/estimates_tab');
    expect(
      document.querySelector('.pf-ownership-overlay__diff')?.textContent,
    ).toMatch(
      /^\d+ × div: page com\.example\.A\/estimates_tab ≠ snapshot unattributed$/,
    );
    ownershipOverlay.toggle();
  });

  test('is removed when toggled off', () => {
    ownershipOverlay.toggle();
    expect(document.querySelector('.pf-ownership-overlay')).not.toBeNull();
    ownershipOverlay.toggle();
    expect(document.querySelector('.pf-ownership-overlay')).toBeNull();
  });
});

describe('buildOwnersTable', () => {
  const counts = (screenSamples: number, mouseMs = 0, interactions = 0) => ({
    screenSamples,
    mouseMs,
    interactions,
  });
  const usage = (
    c: ReadonlyMap<string, ReturnType<typeof counts>>,
  ): UsagePreview => ({
    elapsedMs: 42_500,
    traceLoadId: '1a2b3c4d-5e6f' as TraceLoadId,
    counts: c,
  });

  test('summarizes the interval and formats each owner', () => {
    const table = buildOwnersTable(
      new Map([
        ['a', 600],
        ['b', 400],
      ]),
      usage(
        new Map([
          ['b', counts(250)],
          ['a', counts(750, 1250, 2)],
        ]),
      ),
      false,
    );
    expect(table.summary).toBe(
      'Interval 0:42 / 1:00 · trace 1a2b3c4d · next report: 2 rows',
    );
    expect(table.rows).toEqual([
      {owner: 'a', cells: ['60', '75', '1.3', '2']},
      {owner: 'b', cells: ['40', '25', '0.0', '0']},
    ]);
  });

  test('shows raw numbers', () => {
    const table = buildOwnersTable(
      new Map([['a', 600]]),
      usage(new Map([['a', counts(750, 1250, 2)]])),
      true,
    );
    expect(table.header).toEqual([
      'owner',
      'current samples',
      'interval samples',
      'mouse ms',
      'actions',
    ]);
    expect(table.rows).toEqual([
      {owner: 'a', cells: ['600', '750', '1250', '2']},
    ]);
  });

  test('lists the top 8 owners and counts the rest', () => {
    const many = new Map(
      Array.from({length: 11}, (_, i) => [`p${i}`, counts(100 + i)]),
    );
    const table = buildOwnersTable(new Map(), usage(many), false);
    expect(table.rows.map((r) => r.owner)).toEqual([
      'p10',
      'p9',
      'p8',
      'p7',
      'p6',
      'p5',
      'p4',
      'p3',
    ]);
    expect(table.more).toBe(3);
  });

  test('formats attribution keys with features as owner/feature', () => {
    const key = attributionKey({
      owner: 'org.kernel.Wattson',
      feature: featureName('estimates_tab/cpu_chart'),
    });
    const table = buildOwnersTable(
      new Map([[key, 400]]),
      usage(new Map([[key, counts(600, 1000, 3)]])),
      false,
    );
    expect(table.rows).toEqual([
      {
        owner: 'org.kernel.Wattson/estimates_tab/cpu_chart',
        cells: ['40', '100', '1.0', '3'],
      },
    ]);
  });

  test('hides owners neither on screen nor active', () => {
    const table = buildOwnersTable(
      new Map([['shown', 1000]]),
      usage(
        new Map([
          ['idle', counts(0)],
          ['clicked', counts(0, 0, 1)],
        ]),
      ),
      false,
    );
    expect(table.rows.map((r) => r.owner)).toEqual(['shown', 'clicked']);
  });
});
