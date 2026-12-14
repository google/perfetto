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

test('memscope trace with multiple smaps and java heaps opens Summary', async ({
  page,
}) => {
  const errors: string[] = [];
  page.on('pageerror', (e) => errors.push(e.message));
  const pth = new PerfettoTestHelper(page);

  await pth.openTraceFile('fractal-memscope.pftrace');

  await expect(page.locator('.pf-memscope-workspace-header')).toBeVisible();
  const hash = await page.evaluate(() => location.hash);
  expect(hash).toMatch(
    /^#!\/memory\/upid\/\d+\/snapshot\/\d+;default_callout=1(?:[?#]|$)/,
  );
  await expect(
    page.locator(
      '.pf-memscope-sidebar__item.pf-active .pf-memscope-sidebar__label',
    ),
  ).toHaveText('Summary');
  await expect(page.locator('.pf-memscope-default-page-callout')).toContainText(
    'This page is now the default for traces with smaps snapshots or multiple heap dumps.',
  );
  expect(errors).toEqual([]);
});

test('single hprof opens Java Heap Overview', async ({page}) => {
  const errors: string[] = [];
  page.on('pageerror', (e) => errors.push(e.message));
  const pth = new PerfettoTestHelper(page);

  await pth.openTraceFile('fractal.hprof');

  await expect(page.locator('.pf-memscope-workspace-header')).toBeVisible();
  const hash = await page.evaluate(() => location.hash);
  expect(hash).toMatch(
    /^#!\/memory\/upid\/\d+\/snapshot\/1\/java\/overview;default_callout=1(?:[?#]|$)/,
  );
  await expect(
    page.locator(
      '.pf-memscope-sidebar__item.pf-active .pf-memscope-sidebar__label',
    ),
  ).toHaveText('Overview');
  await expect(page.locator('.pf-memscope-default-page-callout')).toContainText(
    'This page is now the default for single Java heap dump traces.',
  );
  expect(errors).toEqual([]);
});

test('single java heap dump with smaps opens Summary', async ({page}) => {
  const errors: string[] = [];
  page.on('pageerror', (e) => errors.push(e.message));
  const pth = new PerfettoTestHelper(page);

  await pth.openTraceFile('fractal-smaps-hprof.pftrace');

  await expect(page.locator('.pf-memscope-workspace-header')).toBeVisible();
  const hash = await page.evaluate(() => location.hash);
  expect(hash).toMatch(
    /^#!\/memory\/upid\/\d+\/snapshot\/\d+;default_callout=1(?:[?#]|$)/,
  );
  await expect(
    page.locator(
      '.pf-memscope-sidebar__item.pf-active .pf-memscope-sidebar__label',
    ),
  ).toHaveText('Summary');
  await expect(page.locator('.pf-memscope-default-page-callout')).toContainText(
    'This page is now the default for traces with smaps snapshots or multiple heap dumps.',
  );
  expect(errors).toEqual([]);
});

test('single pftrace java heap dump opens Java Heap Overview', async ({
  page,
}) => {
  const errors: string[] = [];
  page.on('pageerror', (e) => errors.push(e.message));
  const pth = new PerfettoTestHelper(page);

  await pth.openTraceFile('fractal-hprof.pftrace');

  await expect(page.locator('.pf-memscope-workspace-header')).toBeVisible();
  const hash = await page.evaluate(() => location.hash);
  expect(hash).toMatch(
    /^#!\/memory\/upid\/\d+\/snapshot\/1\/java\/overview;default_callout=1(?:[?#]|$)/,
  );
  await expect(
    page.locator(
      '.pf-memscope-sidebar__item.pf-active .pf-memscope-sidebar__label',
    ),
  ).toHaveText('Overview');
  await expect(page.locator('.pf-memscope-default-page-callout')).toContainText(
    'This page is now the default for single Java heap dump traces.',
  );
  expect(errors).toEqual([]);
});

test('heapprofd-only trace opens timeline', async ({page}) => {
  const errors: string[] = [];
  page.on('pageerror', (e) => errors.push(e.message));
  const pth = new PerfettoTestHelper(page);

  await pth.openTraceFile('fractal-heapprofd.pftrace');

  await expect(page.locator('.pf-timeline-page')).toBeVisible();
  const hash = await page.evaluate(() => location.hash);
  expect(hash).toMatch(/^#!\/viewer(?:[?#]|$)/);
  expect(errors).toEqual([]);
});

test('multiple java heap dumps without smaps opens Summary', async ({page}) => {
  const errors: string[] = [];
  page.on('pageerror', (e) => errors.push(e.message));
  const pth = new PerfettoTestHelper(page);

  await pth.openTraceFile('fractal-hprof-continuous-5s.pftrace');

  await expect(page.locator('.pf-memscope-workspace-header')).toBeVisible();
  const hash = await page.evaluate(() => location.hash);
  expect(hash).toMatch(
    /^#!\/memory\/upid\/\d+\/snapshot\/\d+;default_callout=1(?:[?#]|$)/,
  );
  await expect(
    page.locator(
      '.pf-memscope-sidebar__item.pf-active .pf-memscope-sidebar__label',
    ),
  ).toHaveText('Summary');
  await expect(page.locator('.pf-memscope-default-page-callout')).toContainText(
    'This page is now the default for traces with smaps snapshots or multiple heap dumps.',
  );
  expect(errors).toEqual([]);
});

test('java heap dump with timeline data opens timeline', async ({page}) => {
  const errors: string[] = [];
  page.on('pageerror', (e) => errors.push(e.message));
  const pth = new PerfettoTestHelper(page);

  await pth.openTraceFile('fractal-hprof-with-timelinedata.pftrace');

  await expect(page.locator('.pf-timeline-page')).toBeVisible();
  const hash = await page.evaluate(() => location.hash);
  expect(hash).toMatch(/^#!\/viewer(?:[?#]|$)/);
  expect(errors).toEqual([]);
});

test('java heap dump and smaps with timeline data opens Summary', async ({
  page,
}) => {
  const errors: string[] = [];
  page.on('pageerror', (e) => errors.push(e.message));
  const pth = new PerfettoTestHelper(page);

  await pth.openTraceFile('fractal-hprof-smaps-with-timelinedata.pftrace');

  await expect(page.locator('.pf-memscope-workspace-header')).toBeVisible();
  const hash = await page.evaluate(() => location.hash);
  expect(hash).toMatch(
    /^#!\/memory\/upid\/\d+\/snapshot\/\d+;default_callout=1(?:[?#]|$)/,
  );
  await expect(
    page.locator(
      '.pf-memscope-sidebar__item.pf-active .pf-memscope-sidebar__label',
    ),
  ).toHaveText('Summary');
  await expect(page.locator('.pf-memscope-default-page-callout')).toContainText(
    'This page is now the default for traces with smaps snapshots or multiple heap dumps.',
  );
  expect(errors).toEqual([]);
});

test('shorthand memory routes redirect cleanly on a memscope trace', async ({
  page,
}) => {
  const errors: string[] = [];
  page.on('pageerror', (e) => errors.push(e.message));
  const pth = new PerfettoTestHelper(page);

  await pth.openTraceFile('fractal-memscope.pftrace');
  await expect(page.locator('.pf-memscope-workspace-header')).toBeVisible();

  const initialHash = await page.evaluate(() => location.hash);
  const initialMatch = initialHash.match(
    /^#!\/memory\/upid\/(\d+)\/snapshot\/(\d+)/,
  );
  expect(initialMatch).not.toBeNull();
  const upid = initialMatch![1]!;
  const cacheKeyMatch = initialHash.match(/[?&]local_cache_key=([^&#]+)/);
  const initialCacheKey = cacheKeyMatch?.[1];

  const activeNavLabel = page.locator(
    '.pf-memscope-sidebar__item.pf-active .pf-memscope-sidebar__label',
  );

  // Navigate to a non-default tab first so redirects visibly change the view.
  await page.evaluate((u) => {
    location.hash = `#!/memory/upid/${u}/snapshot/1/java/classes`;
  }, upid);
  await expect(activeNavLabel).toHaveText('Classes');

  // Switch to Timeline and confirm the hidden Memory Explorer doesn't hijack
  // it, then click the left-sidebar Memory Explorer item to resume Classes.
  await page.evaluate(() => {
    location.hash = '#!/viewer';
  });
  await expect(page.locator('.pf-timeline-page')).toBeVisible();
  await pth.waitForPerfettoIdle();
  expect(await page.evaluate(() => location.hash)).toMatch(
    /^#!\/viewer(?:[?#]|$)/,
  );

  await page.locator('.pf-sidebar').getByText('Memory Explorer').click();
  await expect(activeNavLabel).toHaveText('Classes');
  expect(await page.evaluate(() => location.hash)).toMatch(
    new RegExp(`^#!/memory/upid/${upid}/snapshot/1/java/classes(?:[?#]|$)`),
  );

  // Bare #!/memory resolves to the optimal Summary view in-place without
  // rewriting location.hash.
  await page.evaluate(() => {
    location.hash = '#!/memory';
  });
  await expect(activeNavLabel).toHaveText('Summary');
  await pth.waitForPerfettoIdle();
  expect(await page.evaluate(() => location.hash)).toMatch(
    /^#!\/memory(?:[?#]|$)/,
  );
  if (initialCacheKey !== undefined) {
    expect(await page.evaluate(() => location.hash)).toContain(
      `local_cache_key=${initialCacheKey}`,
    );
  }

  // #!/memory/upid/:upid resolves to Summary in-place without rewriting hash.
  await page.evaluate((u) => {
    location.hash = `#!/memory/upid/${u}/snapshot/1/java/classes`;
  }, upid);
  await expect(activeNavLabel).toHaveText('Classes');

  await page.evaluate((u) => {
    location.hash = `#!/memory/upid/${u}`;
  }, upid);
  await expect(activeNavLabel).toHaveText('Summary');
  await pth.waitForPerfettoIdle();
  expect(await page.evaluate(() => location.hash)).toMatch(
    new RegExp(`^#!/memory/upid/${upid}(?:[?#]|$)`),
  );
  if (initialCacheKey !== undefined) {
    expect(await page.evaluate(() => location.hash)).toContain(
      `local_cache_key=${initialCacheKey}`,
    );
  }

  // #!/memory/upid/:upid/snapshot/:snap/java resolves to java/overview
  // in-place without rewriting hash.
  await page.evaluate((u) => {
    location.hash = `#!/memory/upid/${u}/snapshot/1/java`;
  }, upid);
  await expect(activeNavLabel).toHaveText('Overview');
  await pth.waitForPerfettoIdle();
  expect(await page.evaluate(() => location.hash)).toMatch(
    new RegExp(`^#!/memory/upid/${upid}/snapshot/1/java(?:[?#]|$)`),
  );
  if (initialCacheKey !== undefined) {
    expect(await page.evaluate(() => location.hash)).toContain(
      `local_cache_key=${initialCacheKey}`,
    );
  }

  // Unknown upid does not redirect and shows the generic not-found view with
  // the process selector still accessible in the header.
  await page.evaluate(() => {
    location.hash = '#!/memory/upid/999999';
  });
  await expect(page.locator('.pf-memscope-not-found')).toBeVisible();
  await expect(
    page.locator('.pf-memscope-workspace-header .pf-memscope-selector'),
  ).toBeVisible();
  expect(await page.evaluate(() => location.hash)).toMatch(
    /^#!\/memory\/upid\/999999(?:[?#]|$)/,
  );

  expect(errors).toEqual([]);
});
