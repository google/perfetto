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

    // Trailing NULL sample.
    await clickTrackAtFraction(endingEarly, 0.8);
    await expect(detailValue('Value')).toHaveText('NULL');
    await expect(detailValue('Delta')).toHaveText('N/A');
    await expect(detailValue('Rate')).toHaveText('N/A');
  });

  await pth.step('select samples on counter with gaps', async () => {
    // Sample immediately preceding a NULL gap.
    await clickTrackAtFraction(withGaps, 0.1);
    await expect(detailValue('Name')).toHaveText('Counter with gaps');
    await expect(detailValue('Value')).toHaveText('30');
    await expect(detailValue('Delta')).toHaveText('N/A (next sample is NULL)');
    await expect(detailValue('Rate')).toHaveText('N/A (next sample is NULL)');

    // NULL gap sample.
    await clickTrackAtFraction(withGaps, 0.3);
    await expect(detailValue('Value')).toHaveText('NULL');
    await expect(detailValue('Delta')).toHaveText('N/A');
    await expect(detailValue('Rate')).toHaveText('N/A');

    // Sample after gaps.
    await clickTrackAtFraction(withGaps, 0.9);
    await expect(detailValue('Value')).toHaveText('60');
    await expect(detailValue('Delta')).toHaveText('0 \u0394');
    await expect(detailValue('Rate')).toHaveText('0 \u0394/s');
  });
});
