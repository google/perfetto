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
