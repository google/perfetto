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
import {
  expectFixtureScreenshot,
  harnessEvents,
  mountFixture,
} from '../../../component_harness/harness_test_helper';

const FIXTURE_BASE = 'components/widgets/charts_svg/sunburst_svg';

test.beforeEach(async ({page}) => {
  await page.emulateMedia({reducedMotion: 'reduce'});
});

test('memory breakdown initial and zoomed', async ({page}) => {
  const root = await mountFixture(page, `${FIXTURE_BASE}/memory_breakdown`, {
    guides: '0',
  });
  await page.evaluate(() => document.fonts.ready);

  const subject = root.locator('.harness-frame > :first-child');
  await expect(root.locator('.pf-sunburst__center-name')).toHaveText(
    'Resident + swap',
  );
  await expect(root.locator('.pf-sunburst__center-value')).toHaveText(
    '256.0 MiB',
  );
  await expect(root.locator('.pf-hierarchy-chart__crumbs')).toHaveCount(0);
  await expectFixtureScreenshot(subject, 'initial.png');

  await root
    .locator('.pf-hierarchy-chart__legend-row')
    .filter({hasText: 'Anonymous'})
    .first()
    .click();
  await page.mouse.move(0, 0);
  await expect(root.locator('.pf-hierarchy-chart__crumb')).toHaveText([
    'Resident + swap',
    'Anonymous',
  ]);
  await expect(root.locator('.pf-sunburst__center-name')).toHaveText(
    'Anonymous',
  );
  await expect(root.locator('.pf-sunburst__center-sub')).toHaveText(
    '← Zoom out',
  );
  expect(await harnessEvents(page)).toEqual([
    {click: 'Anonymous', value: 148 * 1024 * 1024},
  ]);
  await expectFixtureScreenshot(subject, 'zoomed.png');

  await root.locator('.pf-hierarchy-chart__crumb-reset').click();
  await page.mouse.move(0, 0);
  await expect(root.locator('.pf-hierarchy-chart__crumbs')).toHaveCount(0);
  await expect(root.locator('.pf-sunburst__center-name')).toHaveText(
    'Resident + swap',
  );
});

test('unaccounted remainder', async ({page}) => {
  const root = await mountFixture(
    page,
    `${FIXTURE_BASE}/unaccounted_remainder`,
    {guides: '0'},
  );
  await page.evaluate(() => document.fonts.ready);

  const subject = root.locator('.harness-frame > :first-child');
  await expectFixtureScreenshot(subject, 'unaccounted-remainder.png');
});

test('single full circle', async ({page}) => {
  const root = await mountFixture(page, `${FIXTURE_BASE}/single_full_circle`, {
    guides: '0',
  });
  await page.evaluate(() => document.fonts.ready);

  const subject = root.locator('.harness-frame > :first-child');
  await expectFixtureScreenshot(subject, 'single-full-circle.png');
});
