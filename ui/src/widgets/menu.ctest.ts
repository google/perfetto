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
import {mountFixture} from '../component_harness/harness_test_helper';

for (const fixture of [
  'widgets/menu/tall_overflow',
  'widgets/menu/tall_overflow_horizontal',
]) {
  test(`${fixture} stays within viewport and scrolls`, async ({page}) => {
    await mountFixture(page, fixture);
    const popup = page.locator('.pf-popup-menu.pf-popup');
    const content = popup.locator('> .pf-popup-content');
    await expect(popup).toBeVisible();

    await expect
      .poll(async () => {
        const box = await popup.boundingBox();
        const viewport = page.viewportSize()!;
        return (
          box !== null &&
          box.y >= 0 &&
          box.y + box.height <= viewport.height &&
          box.x >= 0 &&
          box.x + box.width <= viewport.width
        );
      })
      .toBe(true);

    const {scrollHeight, clientHeight} = await content.evaluate((el) => ({
      scrollHeight: el.scrollHeight,
      clientHeight: el.clientHeight,
    }));
    expect(scrollHeight).toBeGreaterThan(clientHeight);

    // Scroll to the bottom and verify the last item is reachable.
    await content.evaluate((el) => {
      el.scrollTop = el.scrollHeight;
    });
    const lastItem = content.getByText('Item 60', {exact: true});
    await expect(lastItem).toBeVisible();
    const lastBox = await lastItem.boundingBox();
    const contentBox = await content.boundingBox();
    expect(lastBox).not.toBeNull();
    expect(contentBox).not.toBeNull();
    expect(lastBox!.y + lastBox!.height).toBeLessThanOrEqual(
      contentBox!.y + contentBox!.height + 1,
    );
  });
}

test('widgets/menu/nested_submenu_overflow stays within viewport and scrolls', async ({
  page,
}) => {
  await mountFixture(page, 'widgets/menu/nested_submenu_overflow');
  const parentMenu = page.locator('.pf-popup-menu.pf-popup').first();
  await expect(parentMenu).toBeVisible();

  await parentMenu.getByText('More options', {exact: true}).click();

  const submenu = page.locator('.pf-popup-menu.pf-popup').nth(1);
  const content = submenu.locator('> .pf-popup-content');
  await expect(submenu).toBeVisible();

  await expect
    .poll(async () => {
      const box = await submenu.boundingBox();
      const viewport = page.viewportSize()!;
      return (
        box !== null &&
        box.y >= 0 &&
        box.y + box.height <= viewport.height &&
        box.x >= 0 &&
        box.x + box.width <= viewport.width
      );
    })
    .toBe(true);

  const {scrollHeight, clientHeight} = await content.evaluate((el) => ({
    scrollHeight: el.scrollHeight,
    clientHeight: el.clientHeight,
  }));
  expect(scrollHeight).toBeGreaterThan(clientHeight);

  await content.evaluate((el) => {
    el.scrollTop = el.scrollHeight;
  });
  const lastItem = content.getByText('Submenu item 60', {exact: true});
  await expect(lastItem).toBeVisible();
});
