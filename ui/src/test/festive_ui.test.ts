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

async function expectAssetsLoaded(page: Page, festive: boolean): Promise<void> {
  const brandPattern = festive
    ? /assets\/brand-festive\.png$/
    : /assets\/brand\.png$/;
  const homeLogoPattern = festive
    ? /assets\/logo-3d-festive\.png$/
    : /assets\/logo-3d\.png$/;
  const faviconPattern = festive
    ? /assets\/favicon-festive\.png$/
    : /assets\/favicon\.png$/;

  const brand = page.locator('.pf-sidebar img.pf-sidebar__brand');
  const homeLogo = page.locator('.pf-home-page__title img.logo');
  const favicon = page.locator('#favicon');

  await expect(brand).toHaveAttribute('src', brandPattern);
  await expect(homeLogo).toHaveAttribute('src', homeLogoPattern);
  await expect(favicon).toHaveAttribute('href', faviconPattern);

  // Verify the rendered images actually decoded cleanly.
  const brandWidth = await brand.evaluate(
    (img: HTMLImageElement) => img.naturalWidth,
  );
  const homeLogoWidth = await homeLogo.evaluate(
    (img: HTMLImageElement) => img.naturalWidth,
  );
  expect(brandWidth).toBeGreaterThan(0);
  expect(homeLogoWidth).toBeGreaterThan(0);

  const faviconHref = ensureExists(await favicon.getAttribute('href'));
  const faviconResp = await page.request.get(faviconHref);
  expect(faviconResp.status()).toBe(200);
}

test.describe('Festive UI', () => {
  test('activates by default on opted-in embedder', async ({page}) => {
    const pageErrors: Error[] = [];
    page.on('pageerror', (err) => pageErrors.push(err));

    await page.goto('/');
    await waitForAppReady(page);

    await expectAssetsLoaded(page, true);
    expect(pageErrors).toEqual([]);
  });

  test('stays inactive in testing mode (?testing=1) by default', async ({
    page,
  }) => {
    await page.goto('/?testing=1');
    await waitForAppReady(page);

    await expectAssetsLoaded(page, false);
  });

  test('respects dev.perfetto.FestiveMode override to true in testing mode', async ({
    page,
  }) => {
    await page.addInitScript(() => {
      localStorage.setItem(
        'perfettoFeatureFlags',
        JSON.stringify({'dev.perfetto.FestiveMode': 'OVERRIDE_TRUE'}),
      );
    });
    await page.goto('/?testing=1');
    await waitForAppReady(page);

    await expectAssetsLoaded(page, true);
  });

  test('respects dev.perfetto.FestiveMode opt-out', async ({page}) => {
    await page.addInitScript(() => {
      localStorage.setItem(
        'perfettoFeatureFlags',
        JSON.stringify({'dev.perfetto.FestiveMode': 'OVERRIDE_FALSE'}),
      );
    });
    await page.goto('/');
    await waitForAppReady(page);

    await expectAssetsLoaded(page, false);
  });
});
