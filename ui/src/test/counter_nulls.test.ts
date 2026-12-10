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

import {expect, test, type Locator, type Page} from '@playwright/test';
import {ensureExists} from '../base/assert';
import type {time} from '../base/time';
import {PerfettoTestHelper} from './perfetto_ui_test_helper';

let pth: PerfettoTestHelper;
let page: Page;

test.beforeAll(async ({browser}) => {
  page = await browser.newPage();
  pth = new PerfettoTestHelper(page);
  await pth.openTraceFile('counter_nulls.pftrace');
});

async function trackCanvasPoint(track: Locator, fraction: number) {
  await track.scrollIntoViewIfNeeded();
  const box = ensureExists(await track.boundingBox());
  const shellBox = ensureExists(
    await track.locator('.pf-track__shell').boundingBox(),
  );
  const canvasLeft = box.x + shellBox.width;
  const canvasWidth = box.width - shellBox.width;
  return {
    x: canvasLeft + canvasWidth * fraction,
    y: box.y + box.height / 2,
  };
}

async function hoverTrackAtFraction(track: Locator, fraction: number) {
  const {x, y} = await trackCanvasPoint(track, fraction);
  await page.mouse.move(x, y);
  await pth.waitForPerfettoIdle();
}

async function clickTrackAtFraction(track: Locator, fraction: number) {
  const {x, y} = await trackCanvasPoint(track, fraction);
  await page.mouse.click(x, y);
  await pth.waitForPerfettoIdle();
}

function detailValue(label: string): Locator {
  return page
    .locator('.pf-details-shell .pf-tree-node', {
      has: page.locator('.pf-tree-left', {
        hasText: new RegExp(`^${label}$`),
      }),
    })
    .locator('.pf-tree-right');
}

async function selectCounterArea(
  trackNames: ReadonlyArray<string>,
  startNs: number,
  endNs: number,
) {
  await page.evaluate(
    async ({trackNames, startNs, endNs}) => {
      const trace = self.app.trace!;
      const res = await trace.engine.query(`
        SELECT id, name FROM counter_track
      `);
      const nameToId = new Map<string, number>();
      for (const it = res.iter({}); it.valid(); it.next()) {
        nameToId.set(String(it.get('name')), Number(it.get('id')));
      }
      const trackUris = trackNames.map((name) => {
        const trackId = nameToId.get(name);
        if (trackId === undefined) {
          throw new Error(`Counter track '${name}' not found`);
        }
        const track = trace.tracks
          .getAllTracks()
          .find((t) => t.tags?.trackIds?.includes(trackId));
        if (!track) {
          throw new Error(`Registered track for '${name}' not found`);
        }
        return track.uri;
      });
      trace.selection.selectArea({
        start: BigInt(startNs) as time,
        end: BigInt(endNs) as time,
        trackUris,
      });
      self.app.raf.scheduleFullRedraw();
    },
    {trackNames, startNs, endNs},
  );
  await pth.waitForPerfettoIdle();
}

test('counter tracks handle NULL gaps and trailing NULLs', async () => {
  const group = pth.locateTrack('Global Track Events');
  await pth.expandTrackGroup(group);

  const endingEarly = pth.locateTrack(
    'Global Track Events/Counter ending early',
  );
  const withGaps = pth.locateTrack('Global Track Events/Counter with gaps');
  const tooltip = page.locator('.pf-cursor-tooltip');

  await pth.step('hover counter ending early', async () => {
    await hoverTrackAtFraction(endingEarly, 0.1);
    await expect(tooltip).toHaveText('40');

    await hoverTrackAtFraction(endingEarly, 0.3);
    await expect(tooltip).toHaveText('80');

    await hoverTrackAtFraction(endingEarly, 0.5);
    await expect(tooltip).toHaveText('50');

    await hoverTrackAtFraction(endingEarly, 0.8);
    await expect(tooltip).toBeHidden();
  });

  await pth.step('hover counter with gaps', async () => {
    await hoverTrackAtFraction(withGaps, 0.1);
    await expect(tooltip).toHaveText('30');

    await hoverTrackAtFraction(withGaps, 0.3);
    await expect(tooltip).toBeHidden();

    await hoverTrackAtFraction(withGaps, 0.5);
    await expect(tooltip).toHaveText('90');

    await hoverTrackAtFraction(withGaps, 0.7);
    await expect(tooltip).toBeHidden();

    await hoverTrackAtFraction(withGaps, 0.9);
    await expect(tooltip).toHaveText('60');
  });

  await pth.step('select samples on counter ending early', async () => {
    await clickTrackAtFraction(endingEarly, 0.1);
    await expect(detailValue('Name')).toHaveText('Counter ending early');
    await expect(detailValue('Value')).toHaveText('40');
    await expect(detailValue('Delta')).toHaveText('40 \u0394');
    await expect(detailValue('Rate')).toHaveText('200 \u0394/s');

    // Sample immediately preceding a trailing NULL.
    await clickTrackAtFraction(endingEarly, 0.5);
    await expect(detailValue('Value')).toHaveText('50');
    await expect(detailValue('Delta')).toHaveText('N/A (next sample is NULL)');
    await expect(detailValue('Rate')).toHaveText('N/A (next sample is NULL)');

    // Clicking a trailing NULL gap does not select it and clears selection.
    await clickTrackAtFraction(endingEarly, 0.8);
    await expect(page.locator('.pf-details-shell')).toBeHidden();
  });

  await pth.step('select samples on counter with gaps', async () => {
    // Sample immediately preceding a NULL gap.
    await clickTrackAtFraction(withGaps, 0.1);
    await expect(detailValue('Name')).toHaveText('Counter with gaps');
    await expect(detailValue('Value')).toHaveText('30');
    await expect(detailValue('Delta')).toHaveText('N/A (next sample is NULL)');
    await expect(detailValue('Rate')).toHaveText('N/A (next sample is NULL)');

    // Clicking a NULL gap does not select it and clears selection.
    await clickTrackAtFraction(withGaps, 0.3);
    await expect(page.locator('.pf-details-shell')).toBeHidden();

    // Sample after gaps.
    await clickTrackAtFraction(withGaps, 0.9);
    await expect(detailValue('Value')).toHaveText('60');
    await expect(detailValue('Delta')).toHaveText('0 \u0394');
    await expect(detailValue('Rate')).toHaveText('0 \u0394/s');
  });

  await pth.step('programmatically select a NULL sample', async () => {
    await page.evaluate(async () => {
      const trace = self.app.trace!;
      const res = await trace.engine.query(`
        SELECT c.id, c.track_id
        FROM counter c
        JOIN counter_track t ON c.track_id = t.id
        WHERE t.name = 'Counter with gaps' AND typeof(c.value) = 'null'
        ORDER BY c.ts
        LIMIT 1
      `);
      const it = res.iter({});
      if (!it.valid()) {
        throw new Error('Expected a NULL counter sample');
      }
      const id = Number(it.get('id'));
      const trackId = Number(it.get('track_id'));
      const track = trace.tracks
        .getAllTracks()
        .find((t) => t.tags?.trackIds?.includes(trackId));
      if (!track) {
        throw new Error(`Track ${trackId} not found`);
      }
      await trace.selection.selectTrackEvent(track.uri, id);
      self.app.raf.scheduleFullRedraw();
    });
    await pth.waitForPerfettoIdle();
    await expect(detailValue('Name')).toHaveText('Counter with gaps');
    await expect(detailValue('Value')).toHaveText('NULL');
    await expect(detailValue('Delta')).toHaveText('N/A');
    await expect(detailValue('Rate')).toHaveText('N/A');
  });

  await pth.step('area selection excludes NULL intervals', async () => {
    const dataGrid = page.locator('.pf-data-grid');
    const dataRows = dataGrid.getByRole('row').filter({
      has: page.getByRole('cell'),
    });

    // Single track: half non-null (50 on [1.4s, 1.6s)) + half NULL ([1.6s, 1.8s]).
    // Weighted avg should be 50, not 25.
    await selectCounterArea(
      ['Counter ending early'],
      1_400_000_000,
      1_800_000_000,
    );
    await expect(dataRows).toHaveCount(1);
    await expect(dataRows.nth(0).locator('.pf-grid-cell__content')).toHaveText([
      'Counter ending early',
      '0',
      '0',
      '50',
      '1',
      '50',
      '50',
      '50',
      '50',
    ]);

    // Single track: entirely inside trailing NULL gap.
    await selectCounterArea(
      ['Counter ending early'],
      1_650_000_000,
      1_950_000_000,
    );
    await expect(dataRows).toHaveCount(0);
    await expect(dataGrid.locator('.pf-empty-state__title')).toHaveText(
      'No data available',
    );

    // Multi-track across the full trace [1.0s, 2.0s].
    await selectCounterArea(
      ['Counter ending early', 'Counter with gaps'],
      1_000_000_000,
      2_000_000_000,
    );
    await expect(dataRows).toHaveCount(2);
    await expect(dataRows.nth(0).locator('.pf-grid-cell__content')).toHaveText([
      'Counter with gaps',
      '30',
      '30',
      '60',
      '4',
      '30',
      '60',
      '30',
      '90',
    ]);
    await expect(dataRows.nth(1).locator('.pf-grid-cell__content')).toHaveText([
      'Counter ending early',
      '10',
      '10',
      '56.67',
      '3',
      '40',
      '50',
      '40',
      '80',
    ]);

    // Multi-track where one track is in a NULL gap ([1.25s, 1.35s]).
    await selectCounterArea(
      ['Counter ending early', 'Counter with gaps'],
      1_250_000_000,
      1_350_000_000,
    );
    await expect(dataRows).toHaveCount(1);
    await expect(dataRows.nth(0).locator('.pf-grid-cell__content')).toHaveText([
      'Counter ending early',
      '0',
      '0',
      '80',
      '1',
      '80',
      '80',
      '80',
      '80',
    ]);

    // Multi-track where both tracks are in NULL gaps ([1.65s, 1.75s]).
    await selectCounterArea(
      ['Counter ending early', 'Counter with gaps'],
      1_650_000_000,
      1_750_000_000,
    );
    await expect(dataRows).toHaveCount(0);
    await expect(dataGrid.locator('.pf-empty-state__title')).toHaveText(
      'No data available',
    );
  });
});
