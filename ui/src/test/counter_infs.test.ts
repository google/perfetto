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
  await pth.openTraceFile('counter_infs.pftrace');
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

test('counter tracks render, hover, and select +/-Infinity samples', async () => {
  const group = pth.locateTrack('Global Track Events');
  await pth.expandTrackGroup(group);

  const withPosInfs = pth.locateTrack('Global Track Events/Counter with +infs');
  const withNegInfs = pth.locateTrack('Global Track Events/Counter with -infs');
  const onlyPosInfs = pth.locateTrack(
    'Global Track Events/Counter with only +infs',
  );
  const onlyNegInfs = pth.locateTrack(
    'Global Track Events/Counter with only -infs',
  );
  const tooltip = page.locator('.pf-cursor-tooltip');

  await pth.step(
    'hover finite and +Inf spans on Counter with +infs',
    async () => {
      await hoverTrackAtFraction(withPosInfs, 0.1);
      await expect(tooltip).toHaveText('20');

      await hoverTrackAtFraction(withPosInfs, 0.3);
      await expect(tooltip).toHaveText('+∞');

      await hoverTrackAtFraction(withPosInfs, 0.5);
      await expect(tooltip).toHaveText('60');

      await hoverTrackAtFraction(withPosInfs, 0.7);
      await expect(tooltip).toHaveText('+∞');

      await hoverTrackAtFraction(withPosInfs, 0.9);
      await expect(tooltip).toHaveText('40');
    },
  );

  await pth.step(
    'hover finite and -Inf spans on Counter with -infs',
    async () => {
      await hoverTrackAtFraction(withNegInfs, 0.1);
      await expect(tooltip).toHaveText('50');

      await hoverTrackAtFraction(withNegInfs, 0.3);
      await expect(tooltip).toHaveText('-∞');

      await hoverTrackAtFraction(withNegInfs, 0.5);
      await expect(tooltip).toHaveText('30');

      await hoverTrackAtFraction(withNegInfs, 0.7);
      await expect(tooltip).toHaveText('-∞');

      await hoverTrackAtFraction(withNegInfs, 0.9);
      await expect(tooltip).toHaveText('70');
    },
  );

  await pth.step('hover only +Inf and only -Inf tracks', async () => {
    await hoverTrackAtFraction(onlyPosInfs, 0.25);
    await expect(tooltip).toHaveText('+∞');

    await hoverTrackAtFraction(onlyNegInfs, 0.25);
    await expect(tooltip).toHaveText('-∞');
  });

  await pth.step('select +Inf sample and verify details panel', async () => {
    await clickTrackAtFraction(withPosInfs, 0.3);
    await expect(detailValue('Value')).toHaveText('+∞');
  });

  await pth.step('select -Inf sample and verify details panel', async () => {
    await clickTrackAtFraction(withNegInfs, 0.3);
    await expect(detailValue('Value')).toHaveText('-∞');
  });

  await pth.step(
    'select sample on only +Inf and only -Inf tracks',
    async () => {
      await clickTrackAtFraction(onlyPosInfs, 0.25);
      await expect(detailValue('Value')).toHaveText('+∞');

      await clickTrackAtFraction(onlyNegInfs, 0.25);
      await expect(detailValue('Value')).toHaveText('-∞');
    },
  );
});
