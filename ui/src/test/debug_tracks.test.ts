// Copyright (C) 2024 The Android Open Source Project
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

import {expect, test, type Page} from '@playwright/test';
import {PerfettoTestHelper} from './perfetto_ui_test_helper';

let pth: PerfettoTestHelper;
let page: Page;

const SQL_QUERY = `select id, ts, dur, name, category, track_id from slices
where category is not null  limit 1000`;

// Column names that aren't plain identifiers: SQLite names an expression
// without AS after its text (e.g. `dur / 1000`), and the second `id` of the
// subquery comes back as `id:1`.
const SQL_QUERY_QUOTED_COLUMNS = `select * from (
  select id, ts, dur, name, dur / 1000, extract_arg(arg_set_id, 'foo'), id
  from slices where category is not null limit 1000)`;

test.beforeAll(async ({browser}, _testInfo) => {
  page = await browser.newPage();
  pth = new PerfettoTestHelper(page);
  await pth.openTraceFile('api34_startup_cold.perfetto-trace');
});

test('debug_tracks', async () => {
  test.setTimeout(2 * 60_000);

  await pth.step('debug tracks', async () => {
    const omnibox = page.locator('input[ref=omnibox]');
    await omnibox.focus();
    await omnibox.selectText();
    await omnibox.press(':');
    await pth.waitForPerfettoIdle();
    await omnibox.fill(SQL_QUERY);
    await pth.waitForPerfettoIdle();
    await omnibox.press('Enter');
    await pth.waitForPerfettoIdle();

    await page.getByRole('button', {name: 'Add debug track'}).click();
    await pth.waitForPerfettoIdle();
    await pth.waitForIdleAndScreenshot('debug track menu.png', {
      locator: page.locator('.pf-add-debug-track-menu'),
    });

    await page.keyboard.type('debug track'); // The track name
    await page.keyboard.press('Enter');
    await pth.waitForPerfettoIdle();
    await pth.waitForIdleAndScreenshot('debug track added.png', {
      locator: page.locator('.pf-timeline-page__timeline'),
    });

    // Click on a slice on the debug track.
    await page.mouse.click(590, 180);
    await pth.waitForPerfettoIdle();
    await pth.waitForIdleAndScreenshot('debug slice clicked.png', {
      locator: page.locator('.pf-timeline-page__timeline'),
    });

    // Close the debug track.
    const track = pth.locateTrack('debug track');
    await track.locator('.pf-track__shell').hover();
    await track.getByText('close').first().click();
    await pth.waitForPerfettoIdle();
    await pth.waitForIdleAndScreenshot('debug track removed.png', {
      locator: page.locator('.pf-timeline-page__timeline'),
    });
  });

  await pth.step('debug tracks pivot', async () => {
    const omnibox = page.locator('input[ref=omnibox]');
    await omnibox.focus();
    await omnibox.selectText();
    await omnibox.press(':');
    await pth.waitForPerfettoIdle();
    await omnibox.fill(SQL_QUERY);
    await pth.waitForPerfettoIdle();
    await omnibox.press('Enter');

    await page.getByRole('button', {name: 'Add debug track'}).click();
    await pth.waitForPerfettoIdle();
    await page.keyboard.type('pivot'); // The track name
    await page.locator('.pf-popup-portal #pivot').selectOption('category');
    await page.keyboard.press('Enter');
    await pth.waitForPerfettoIdle();
    await pth.waitForIdleAndScreenshot('debug track pivot.png', {
      locator: page.locator('.pf-timeline-page__timeline'),
    });
  });
});

test('debug track with column names that need quoting', async () => {
  const omnibox = page.locator('input[ref=omnibox]');
  await omnibox.focus();
  await omnibox.selectText();
  await omnibox.press(':');
  await pth.waitForPerfettoIdle();
  await omnibox.fill(SQL_QUERY_QUOTED_COLUMNS);
  await pth.waitForPerfettoIdle();
  await omnibox.press('Enter');
  await pth.waitForPerfettoIdle();

  await page.getByRole('button', {name: 'Add debug track'}).click();
  await pth.waitForPerfettoIdle();
  await page.keyboard.type('quoted columns'); // The track name
  await page.keyboard.press('Enter');
  await pth.waitForPerfettoIdle();

  await expect(pth.locateTrack('quoted columns')).toBeVisible();
});
