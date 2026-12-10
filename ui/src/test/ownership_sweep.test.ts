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

import {expect, test, type Page, type TestInfo} from '@playwright/test';
import {PerfettoTestHelper} from './perfetto_ui_test_helper';
import type {AppImpl} from '../core/app_impl';
import {UNATTRIBUTED} from '../core/ownership';
import {DrawerPanelVisibility} from '../widgets/drawer_panel';

// Checks that every part of every screen has exactly one owner: no area is
// left unattributed, and the owners worked out from the labeled boxes match
// what the browser says is drawn at each point.

// The pages to visit once a trace is loaded.
const PAGES = [
  '/',
  '/viewer',
  '/query',
  '/explore',
  '/metrics',
  '/info',
  '/record',
  '/flags',
  '/plugins',
  '/settings',
];

const REFERENCE_TRACE = 'api34_startup_cold.perfetto-trace';

// How far apart the compared points are, and how close to a box edge a point
// can be before it's skipped, in px. Resize handles extend an invisible 2 px
// ::before click hitbox past their 1 px box; skipping points within 3 px of an
// edge avoids those hit-test artifacts while keeping the disagreement
// threshold at zero everywhere else.
const COMPARE_STEP = 8;
const EDGE_BAND = 3;

// The largest share of compared points allowed to disagree.
const MAX_DISAGREEMENT_SHARE = 0;

interface ScreenResult {
  readonly unattributed: ReadonlyArray<string>;
  readonly compared: number;
  readonly disagreements: number;
  // The disagreements grouped by element and owners, with their counts.
  readonly examples: ReadonlyArray<string>;
}

// Takes a snapshot of the screen in the page and compares it with the page.
async function checkScreen(page: Page): Promise<ScreenResult> {
  return page.evaluate(
    ({step, edgeBand, unattributedOwner}) => {
      const snapshot = self.ownership.ScreenSnapshot.take();
      const unattributed = snapshot
        .listRegions()
        .filter((r) => r.owner === unattributedOwner)
        .map(
          ({bounds: b}) => `(${b.left}, ${b.top})-(${b.right}, ${b.bottom})`,
        );
      const {compared, disagreements} = snapshot.compareWithPage(
        step,
        edgeBand,
      );
      const groups = new Map<string, number>();
      for (const d of disagreements) {
        const key = `${d.element}: page ${d.pageOwner}, snapshot ${d.snapshotOwner}`;
        groups.set(key, (groups.get(key) ?? 0) + 1);
      }
      const examples = Array.from(groups.entries())
        .sort((a, b) => b[1] - a[1])
        .map(([key, count]) => `${count} × ${key}`);
      return {
        unattributed,
        compared,
        disagreements: disagreements.length,
        examples,
      };
    },
    {step: COMPARE_STEP, edgeBand: EDGE_BAND, unattributedOwner: UNATTRIBUTED},
  );
}

function overlayAttachmentName(screenName: string): string {
  const slug = screenName
    .replace(/[^a-zA-Z0-9._-]+/g, '-')
    .replace(/^-|-$/g, '');
  return `${slug}-ownership-overlay.png`;
}

// Checks the current screen and records a soft failure for each problem, so
// one run reports every screen. On failure only, attaches a screenshot with
// the ownership debug overlay enabled so gaps and disagreements are visible.
async function expectOneOwnerEverywhere(
  pth: PerfettoTestHelper,
  testInfo: TestInfo,
  name: string,
) {
  await pth.step(name, async () => {
    await pth.scheduleFullRedraw();
    await pth.waitForPerfettoIdle();
    const r = await checkScreen(pth.page);
    const share = r.compared > 0 ? r.disagreements / r.compared : 0;
    const failed = r.unattributed.length > 0 || share > MAX_DISAGREEMENT_SHARE;
    let hint = '';
    if (failed) {
      const attachmentName = overlayAttachmentName(name);
      await pth.page.evaluate(() => self.ownership.toggleOverlay());
      try {
        await pth.page.evaluate(
          () =>
            new Promise<void>((resolve) =>
              requestAnimationFrame(() => resolve()),
            ),
        );
        const screenshotPath = testInfo.outputPath(attachmentName);
        await pth.page.screenshot({path: screenshotPath});
        await testInfo.attach(attachmentName, {
          path: screenshotPath,
          contentType: 'image/png',
        });
      } finally {
        await pth.page.evaluate(() => self.ownership.toggleOverlay());
      }
      hint =
        `\n\nSee attached screenshot "${attachmentName}" ` +
        '(magenta = unattributed, red dots = page/snapshot disagreement).\n' +
        'To inspect live: enable the "Development: ownership attribution ' +
        'overlay" flag (#!/flags) and run "Debug: Toggle ownership ' +
        'attribution overlay" from the command palette.\n' +
        'To fix: wrap rendered UI with withOwner() or set OWNER_ATTRIBUTE ' +
        "(ui/src/base/owner_attribute.ts), and ensure the object's owner is " +
        'recorded via ui/src/core/ownership.ts.';
    }
    expect.soft(r.compared, `${name}: compared points`).toBeGreaterThan(0);
    expect
      .soft(r.unattributed, `${name}: unattributed regions${hint}`)
      .toEqual([]);
    expect
      .soft(
        share,
        `${name}: ${r.disagreements} of ${r.compared} points disagree:\n` +
          `${r.examples.join('\n')}${hint}`,
      )
      .toBeLessThanOrEqual(MAX_DISAGREEMENT_SHARE);
  });
}

async function goTo(pth: PerfettoTestHelper, route: string) {
  await pth.page.evaluate((r) => self.app.navigate(`#!${r}`), route);
  const expectedPage = route === '/' ? '' : route;
  await pth.page.waitForFunction(
    (p) => (self.app as unknown as AppImpl).getCurrentRoute().page === p,
    expectedPage,
  );
}

test('ownership sweep: home page without a trace', async ({page}, testInfo) => {
  const pth = new PerfettoTestHelper(page);
  await pth.navigate('#!/');
  await expectOneOwnerEverywhere(pth, testInfo, 'home');
});

test(`ownership sweep: ${REFERENCE_TRACE}`, async ({page}, testInfo) => {
  test.setTimeout(300_000);
  const pth = new PerfettoTestHelper(page);
  await pth.openTraceFile(REFERENCE_TRACE);
  await expectOneOwnerEverywhere(pth, testInfo, 'timeline');

  // Every registered bottom tab, one at a time.
  const tabUris = await page.evaluate(() =>
    (self.app as unknown as AppImpl).trace!.tabs.tabs.map((t) => t.uri),
  );
  expect(tabUris.length).toBeGreaterThan(0);
  for (const uri of tabUris) {
    await page.evaluate(
      (u) => (self.app as unknown as AppImpl).trace!.tabs.showTab(u),
      uri,
    );
    await expectOneOwnerEverywhere(pth, testInfo, `bottom tab ${uri}`);
    await page.evaluate(
      (u) => (self.app as unknown as AppImpl).trace!.tabs.hideTab(u),
      uri,
    );
  }
  await page.evaluate(
    (collapsed) =>
      (self.app as unknown as AppImpl).trace!.tabs.setTabPanelVisibility(
        collapsed,
      ),
    DrawerPanelVisibility.COLLAPSED,
  );

  // Every registered omnibox mode.
  const triggers = await page.evaluate(() =>
    Array.from((self.app as unknown as AppImpl).omnibox.registeredModes.keys()),
  );
  expect(triggers.length).toBeGreaterThan(0);
  for (const trigger of triggers) {
    await page.evaluate(
      (t) =>
        (self.app as unknown as AppImpl).omnibox.activateRegisteredMode(
          t,
          false,
        ),
      trigger,
    );
    await expectOneOwnerEverywhere(pth, testInfo, `omnibox mode '${trigger}'`);
    await page.evaluate(() =>
      (self.app as unknown as AppImpl).omnibox.reset(false),
    );
  }

  // Every page.
  for (const route of PAGES) {
    await goTo(pth, route);
    await expectOneOwnerEverywhere(pth, testInfo, `page ${route}`);
  }
});
