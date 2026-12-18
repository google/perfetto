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

import {chromium, expect, test} from '@playwright/test';
import {PerfettoTestHelper} from './perfetto_ui_test_helper';

test('bottom tracks stay aligned at 110% zoom', async ({}, testInfo) => {
  test.setTimeout(2 * 60_000);

  // Override --force-device-scale-factor to 1.1 so Blink applies fractional
  // 110% layout scaling (matching 110% Chrome zoom / OS display scaling, where
  // LayoutUnit 1/64px truncation accumulates across normal-flow tracks).
  const baseLaunchOptions = testInfo.project.use.launchOptions ?? {};
  const baseArgs = (baseLaunchOptions.args ?? []).filter(
    (arg) => !arg.startsWith('--force-device-scale-factor='),
  );
  const browser = await chromium.launch({
    headless: testInfo.project.use.headless,
    ...baseLaunchOptions,
    args: [...baseArgs, '--force-device-scale-factor=1.1'],
  });

  try {
    const context = await browser.newContext({
      baseURL: testInfo.project.use.baseURL,
      viewport: testInfo.project.use.viewport,
      ignoreHTTPSErrors: testInfo.project.use.ignoreHTTPSErrors,
      deviceScaleFactor: 1.1,
    });
    const page = await context.newPage();
    const pth = new PerfettoTestHelper(page);

    await pth.openTraceFile('example_android_trace_30s.pb');
    await pth.resetFocus();

    await pth.runCommand('dev.perfetto.ExpandAllGroups');
    await pth.waitForPerfettoIdle();

    await page.evaluate(() => {
      const scroller = document.querySelector(
        '.pf-timeline-page__scrolling-track-tree',
      );
      if (scroller !== null) {
        scroller.scrollTop = scroller.scrollHeight;
      }
    });
    await pth.waitForPerfettoIdle();

    const {scrollHeight, jsSumHeight} = await page.evaluate(() => {
      const scroller = document.querySelector(
        '.pf-timeline-page__scrolling-track-tree',
      );
      const tracks = Array.from(
        document.querySelectorAll(
          '.pf-timeline-page__scrolling-track-tree .pf-track',
        ),
      );
      let total = 0;
      for (const track of tracks) {
        const h = parseFloat(
          (track as HTMLElement).style.getPropertyValue('--height'),
        );
        if (!Number.isNaN(h)) {
          total += h;
        }
      }
      return {
        scrollHeight: scroller?.scrollHeight ?? 0,
        jsSumHeight: total,
      };
    });

    expect(jsSumHeight).toBeGreaterThan(50_000);
    expect(Math.abs(scrollHeight - jsSumHeight)).toBeLessThanOrEqual(1);

    await pth.waitForIdleAndScreenshot('bottom_tracks_110_zoom.png', {
      locator: page.locator('.pf-timeline-page__timeline'),
    });
  } finally {
    await browser.close();
  }
});
