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

import {expect, test, type Page} from '@playwright/test';
import {ensureExists} from '../base/assert';

async function waitForAppReady(page: Page): Promise<void> {
  await page.locator('.pf-sidebar img.pf-sidebar__brand').waitFor({
    state: 'visible',
  });
}

test.describe('Festive UI', () => {
  test('activates automatically during Dec 1 - Jan 2 without layout regressions', async ({
    page,
  }) => {
    const pageErrors: Error[] = [];
    page.on('pageerror', (err) => pageErrors.push(err));

    await page.clock.setSystemTime(new Date('2026-12-15T12:00:00'));
    await page.goto('/');
    await waitForAppReady(page);

    // Santa hat is rendered on the brand logo and positioned cleanly.
    const hat = page.locator('.pf-sidebar__festive-hat');
    await expect(hat).toBeVisible();
    await expect(hat).toHaveCSS('pointer-events', 'none');

    const headerBox = ensureExists(
      await page.locator('.pf-sidebar__header').boundingBox(),
    );
    const hatBox = ensureExists(await hat.boundingBox());
    const menuBtnBox = ensureExists(
      await page.locator('.pf-sidebar-button').boundingBox(),
    );

    // Hat sits on the left side of the header, well clear of the right-side
    // channel badge / menu button area.
    expect(hatBox.x).toBeGreaterThanOrEqual(headerBox.x);
    expect(hatBox.x + hatBox.width).toBeLessThan(menuBtnBox.x - 40);

    // Clicking the brand logo still works (hat does not intercept pointer).
    await page.locator('.pf-sidebar img.pf-sidebar__brand').click();

    // Festive favicon is active and serves cleanly.
    const faviconHref = ensureExists(
      await page.locator('#favicon').getAttribute('href'),
    );
    expect(faviconHref).toMatch(/assets\/favicon-festive\.png$/);
    const faviconResp = await page.request.get(faviconHref);
    expect(faviconResp.status()).toBe(200);

    // Loading progress bar has festive class and zero net layout height.
    const progress = page.locator('.pf-ui-main__loading');
    await expect(progress).toHaveClass(/pf-linear-progress--festive/);
    await expect(progress).toHaveCSS('height', '3px');
    await expect(progress).toHaveCSS('margin-bottom', '-3px');

    expect(pageErrors).toEqual([]);
  });

  test('stays inactive outside Dec 1 - Jan 2', async ({page}) => {
    await page.clock.setSystemTime(new Date('2026-06-15T12:00:00'));
    await page.goto('/');
    await waitForAppReady(page);

    await expect(page.locator('.pf-sidebar__festive-hat')).toHaveCount(0);
    await expect(page.locator('#favicon')).toHaveAttribute(
      'href',
      /assets\/favicon\.png$/,
    );
    await expect(page.locator('.pf-ui-main__loading')).not.toHaveClass(
      /pf-linear-progress--festive/,
    );
  });

  test('stays inactive in testing mode (?testing=1) during festive season', async ({
    page,
  }) => {
    await page.clock.setSystemTime(new Date('2026-12-15T12:00:00'));
    await page.goto('/?testing=1');
    await waitForAppReady(page);

    await expect(page.locator('.pf-sidebar__festive-hat')).toHaveCount(0);
    await expect(page.locator('#favicon')).toHaveAttribute(
      'href',
      /assets\/favicon\.png$/,
    );
    await expect(page.locator('.pf-ui-main__loading')).not.toHaveClass(
      /pf-linear-progress--festive/,
    );
  });

  test('respects dev.perfetto.FestiveMode flag overrides', async ({page}) => {
    // Force ON outside the festive window (and even in testing mode).
    await page.clock.setSystemTime(new Date('2026-06-15T12:00:00'));
    await page.addInitScript(() => {
      localStorage.setItem(
        'perfettoFeatureFlags',
        JSON.stringify({'dev.perfetto.FestiveMode': 'OVERRIDE_TRUE'}),
      );
    });
    await page.goto('/?testing=1');
    await waitForAppReady(page);

    await expect(page.locator('.pf-sidebar__festive-hat')).toBeVisible();
    await expect(page.locator('#favicon')).toHaveAttribute(
      'href',
      /assets\/favicon-festive\.png$/,
    );
    await expect(page.locator('.pf-ui-main__loading')).toHaveClass(
      /pf-linear-progress--festive/,
    );
  });

  test('respects dev.perfetto.FestiveMode opt-out during festive season', async ({
    page,
  }) => {
    await page.clock.setSystemTime(new Date('2026-12-15T12:00:00'));
    await page.addInitScript(() => {
      localStorage.setItem(
        'perfettoFeatureFlags',
        JSON.stringify({'dev.perfetto.FestiveMode': 'OVERRIDE_FALSE'}),
      );
    });
    await page.goto('/');
    await waitForAppReady(page);

    await expect(page.locator('.pf-sidebar__festive-hat')).toHaveCount(0);
    await expect(page.locator('#favicon')).toHaveAttribute(
      'href',
      /assets\/favicon\.png$/,
    );
    await expect(page.locator('.pf-ui-main__loading')).not.toHaveClass(
      /pf-linear-progress--festive/,
    );
  });
});
