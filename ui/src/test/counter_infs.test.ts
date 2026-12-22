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
import type {time} from '../base/time';
import {COUNTER_TRACK_KIND} from '../public/track_kinds';
import {PerfettoTestHelper} from './perfetto_ui_test_helper';

let pth: PerfettoTestHelper;
let page: Page;
let drawerPanel: Locator;

test.beforeAll(async ({browser}) => {
  page = await browser.newPage();
  pth = new PerfettoTestHelper(page);
  drawerPanel = page.locator('.pf-drawer-panel__drawer');
  await pth.openTraceFile('counter_infs.pftrace');
});

async function clickTrackAtFraction(track: Locator, fraction: number) {
  await track.scrollIntoViewIfNeeded();
  const box = ensureExists(await track.boundingBox());
  const shellBox = ensureExists(
    await track.locator('.pf-track__shell').boundingBox(),
  );
  const canvasLeft = box.x + shellBox.width;
  const canvasWidth = box.width - shellBox.width;
  await page.mouse.click(
    canvasLeft + canvasWidth * fraction,
    box.y + box.height / 2,
  );
  await pth.waitForPerfettoIdle();
}

test('counter tracks with +/-Infinity values', async () => {
  const group = pth.locateTrack('Global Track Events');
  await pth.expandTrackGroup(group);

  await pth.step('screenshot entire timeline', async () => {
    await pth.waitForIdleAndScreenshot('counter_infs_timeline.png', {
      locator: page.locator('.pf-timeline-page__timeline'),
    });
  });

  await pth.step(
    'select +Inf sample and screenshot details panel',
    async () => {
      const withInfs = pth.locateTrack(
        'Global Track Events/Counter with +/-Inf',
      );
      // Trace spans 1.0s–3.0s; +Inf spans [1.2s, 1.6s), centered at fraction 0.2.
      await clickTrackAtFraction(withInfs, 0.2);
      await expect(page.locator('.pf-details-shell')).toBeVisible();
      await pth.waitForIdleAndScreenshot('counter_infs_details.png', {
        locator: drawerPanel,
      });
    },
  );

  await pth.step('area selection aggregation screenshot', async () => {
    await page.evaluate((counterKind) => {
      const trace = self.app.trace!;
      const trackUris = trace.tracks
        .getAllTracks()
        .filter((t) => t.tags?.kinds?.includes(counterKind))
        .map((t) => t.uri);
      trace.selection.selectArea({
        start: 1_000_000_000n as time,
        end: 3_000_000_000n as time,
        trackUris,
      });
      self.app.raf.scheduleFullRedraw();
    }, COUNTER_TRACK_KIND);
    await pth.waitForPerfettoIdle();
    const dataRows = page
      .locator('.pf-data-grid')
      .getByRole('row')
      .filter({has: page.getByRole('cell')});
    await expect(dataRows).toHaveCount(7);
    await pth.waitForIdleAndScreenshot('counter_infs_aggregation.png', {
      locator: drawerPanel,
    });
  });
});
