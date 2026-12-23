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

import {expect, test} from '@playwright/test';
import {PerfettoTestHelper} from './perfetto_ui_test_helper';

test('drills down to the reference that keeps the bitmaps alive', async ({
  page,
}) => {
  const errors: string[] = [];
  page.on('pageerror', (e) => errors.push(e.message));
  const pth = new PerfettoTestHelper(page);
  await pth.openTraceFile('fractal-smaps-hprof.pftrace', {
    enablePlugins: 'dev.perfetto.MemscopeDrilldown',
  });

  // It opens on a single card. Each step adds one and scrolls to it.
  const cards = page.locator('.pf-memdrill-card');
  const titles = page.locator('.pf-memdrill-card__title');
  await expect(titles).toHaveText(['com.example.fractal']);
  for (const row of ['Native heap', 'Bitmaps', 'MemoryManager$tileCache$1']) {
    await cards.last().locator('a', {hasText: row}).first().click();
    await pth.waitForPerfettoIdle();
    await expect(titles.last()).toHaveText(row);
    await expect(titles.last()).toBeInViewport();
  }
  await expect(cards).toHaveCount(4);
  await expect(
    cards
      .last()
      .locator('.pf-memdrill-path__node--culprit .pf-memdrill-path__field'),
  ).toHaveText('tileCache');

  // The trail is in the URL: Back undoes a step, and a reload keeps the rest.
  await page.goBack();
  await expect(cards).toHaveCount(3);
  await page.reload();
  await pth.waitForPerfettoIdle();
  await expect(titles).toHaveText([
    'com.example.fractal',
    'Native heap',
    'Bitmaps',
  ]);
  expect(errors).toEqual([]);
});

test('switches between branches and investigations in the sidebar', async ({
  page,
}) => {
  const errors: string[] = [];
  page.on('pageerror', (e) => errors.push(e.message));
  const pth = new PerfettoTestHelper(page);
  await pth.openTraceFile('fractal-smaps-hprof.pftrace', {
    enablePlugins: 'dev.perfetto.MemscopeDrilldown',
  });

  const titles = page.locator('.pf-memdrill-card__title');
  const pick = async (section: string, item: string) => {
    await page
      .locator('.pf-memdrill-sidebar section', {hasText: section})
      .locator('.pf-memscope-sidebar__link', {hasText: item})
      .first()
      .click();
    await pth.waitForPerfettoIdle();
  };

  // The lists are about the card being read. Go down twice, then back up.
  await pick('Go deeper from', 'Native heap');
  await pick('Go deeper from', 'Bitmaps');
  await pick('Current investigation', 'Native heap');
  await expect(titles).toHaveText([
    'com.example.fractal',
    'Native heap',
    'Bitmaps',
  ]);

  // An alternative replaces the cards. Returning brings them back.
  await pick('Alternatives to', 'Java heap');
  await expect(titles).toHaveText(['com.example.fractal', 'Java heap']);
  await pick('Alternatives to', 'Native heap');
  await expect(titles).toHaveText([
    'com.example.fractal',
    'Native heap',
    'Bitmaps',
  ]);

  // A new investigation starts over and leaves the first one as it is.
  await page.getByTitle('Start a new investigation').click();
  await pth.waitForPerfettoIdle();
  await expect(titles).toHaveText(['com.example.fractal']);
  await pick('Investigations', 'Bitmaps');
  await expect(titles).toHaveCount(3);
  await expect(titles.last()).toBeInViewport();
  expect(errors).toEqual([]);
});
