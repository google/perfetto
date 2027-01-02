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

import type {Route} from '../public/app';
import {defer} from '../base/deferred';
import {Router} from '../core/router';
import {AppImpl} from '../core/app_impl';
import * as logging from '../base/logging';
import * as cacheManager from '../core/cache_manager';
import * as modal from '../widgets/modal';
import * as permalink from './permalink';
import {maybeOpenTraceFromRoute} from './trace_url_handler';

const HASH_1 = '1'.repeat(40);
const HASH_2 = '2'.repeat(40);
const HASH_3 = '3'.repeat(40);

function makeRoute(args: Route['args'], page = '/viewer'): Route {
  return {page, subpage: '', fragment: '', args};
}

function mockApp(source: unknown, cached = false, uuid = '') {
  const app = {
    isLoadingTrace: false,
    trace:
      source !== undefined ? {traceInfo: {source, cached, uuid}} : undefined,
    openTraceFromUrl: vi.fn().mockResolvedValue({}),
  };
  vi.spyOn(AppImpl, 'instance', 'get').mockReturnValue(
    app as unknown as AppImpl,
  );
  return app;
}

async function flushPromises(): Promise<void> {
  await Promise.resolve();
  await Promise.resolve();
}

describe('maybeOpenTraceFromRoute permalink handling', () => {
  afterEach(() => {
    vi.restoreAllMocks();
  });

  test('skips reloading the currently loaded permalink', () => {
    mockApp({
      type: 'URL',
      url: 'https://example.com/t.pftrace',
      permalinkId: HASH_1,
    });
    const loadSpy = vi
      .spyOn(permalink, 'loadPermalink')
      .mockResolvedValue(undefined);

    maybeOpenTraceFromRoute(makeRoute({s: HASH_1}));
    expect(loadSpy).not.toHaveBeenCalled();
  });

  test('deduplicates concurrent loads of the same permalink', async () => {
    mockApp(undefined);
    const pending = defer<void>();
    const loadSpy = vi
      .spyOn(permalink, 'loadPermalink')
      .mockReturnValue(pending);

    maybeOpenTraceFromRoute(makeRoute({s: HASH_1}));
    maybeOpenTraceFromRoute(makeRoute({s: HASH_1}));
    expect(loadSpy).toHaveBeenCalledTimes(1);

    pending.resolve();
    await flushPromises();
  });

  test('marks previous permalink load stale when switching to another permalink', async () => {
    mockApp(undefined);
    const p1 = defer<void>();
    const p2 = defer<void>();
    const staleChecks: Array<() => boolean> = [];

    vi.spyOn(permalink, 'loadPermalink').mockImplementation((id, isStale) => {
      staleChecks.push(isStale!);
      return id === HASH_1 ? p1 : p2;
    });

    maybeOpenTraceFromRoute(makeRoute({s: HASH_1}));
    expect(staleChecks[0]!()).toBe(false);

    maybeOpenTraceFromRoute(makeRoute({s: HASH_2}));
    expect(staleChecks[0]!()).toBe(true);
    expect(staleChecks[1]!()).toBe(false);

    p1.resolve();
    p2.resolve();
    await flushPromises();
  });

  test('cancels in-flight permalink when navigating back to loaded permalink', async () => {
    mockApp({
      type: 'URL',
      url: 'https://example.com/t1.pftrace',
      permalinkId: HASH_1,
    });
    const p2 = defer<void>();
    let h2IsStale: (() => boolean) | undefined;

    vi.spyOn(permalink, 'loadPermalink').mockImplementation((_, isStale) => {
      h2IsStale = isStale;
      return p2;
    });

    maybeOpenTraceFromRoute(makeRoute({s: HASH_2}));
    expect(h2IsStale!()).toBe(false);

    maybeOpenTraceFromRoute(makeRoute({s: HASH_1}));
    expect(h2IsStale!()).toBe(true);

    p2.resolve();
    await flushPromises();
  });

  test('cancels in-flight permalink when navigating to url or local_cache_key', async () => {
    mockApp(undefined);
    const p1 = defer<void>();
    let h1IsStale: (() => boolean) | undefined;

    vi.spyOn(permalink, 'loadPermalink').mockImplementation((_, isStale) => {
      h1IsStale = isStale;
      return p1;
    });

    maybeOpenTraceFromRoute(makeRoute({s: HASH_1}));
    expect(h1IsStale!()).toBe(false);

    maybeOpenTraceFromRoute(makeRoute({url: 'https://example.com/t.pftrace'}));
    expect(h1IsStale!()).toBe(true);

    p1.resolve();
    await flushPromises();

    const p2 = defer<void>();
    let h2IsStale: (() => boolean) | undefined;
    vi.spyOn(permalink, 'loadPermalink').mockImplementation((_, isStale) => {
      h2IsStale = isStale;
      return p2;
    });
    vi.spyOn(cacheManager, 'tryGetTrace').mockResolvedValue(undefined);
    vi.spyOn(modal, 'showModal').mockResolvedValue(undefined);
    vi.spyOn(Router, 'navigate').mockImplementation(() => {});

    maybeOpenTraceFromRoute(makeRoute({s: HASH_2}));
    expect(h2IsStale!()).toBe(false);

    maybeOpenTraceFromRoute(makeRoute({local_cache_key: 'cache-1'}));
    expect(h2IsStale!()).toBe(true);

    p2.resolve();
    await flushPromises();
  });

  test('clears in-flight state after failure so retry proceeds', async () => {
    mockApp(undefined);
    const reportSpy = vi
      .spyOn(logging, 'reportError')
      .mockImplementation(() => {});
    const loadSpy = vi
      .spyOn(permalink, 'loadPermalink')
      .mockRejectedValueOnce(new Error('network error'))
      .mockResolvedValueOnce(undefined);

    maybeOpenTraceFromRoute(makeRoute({s: HASH_3}));
    await flushPromises();
    await flushPromises();

    expect(reportSpy).toHaveBeenCalledTimes(1);
    maybeOpenTraceFromRoute(makeRoute({s: HASH_3}));
    expect(loadSpy).toHaveBeenCalledTimes(2);
    await flushPromises();
  });

  test('suppresses error reporting for stale failed permalink load', async () => {
    mockApp(undefined);
    const reportSpy = vi
      .spyOn(logging, 'reportError')
      .mockImplementation(() => {});
    const p1 = defer<void>();
    const p2 = defer<void>();

    vi.spyOn(permalink, 'loadPermalink').mockImplementation((id) =>
      id === HASH_1 ? p1 : p2,
    );

    maybeOpenTraceFromRoute(makeRoute({s: HASH_1}));
    maybeOpenTraceFromRoute(makeRoute({s: HASH_2}));
    p1.reject(new Error('stale failure'));
    p2.resolve();
    await flushPromises();
    await flushPromises();

    expect(reportSpy).not.toHaveBeenCalled();
  });

  test('restores current permalink URL when cached trace lookup misses', async () => {
    mockApp({
      type: 'URL',
      url: 'https://example.com/t1.pftrace',
      permalinkId: HASH_1,
    });
    vi.spyOn(cacheManager, 'tryGetTrace').mockResolvedValue(undefined);
    vi.spyOn(modal, 'showModal').mockResolvedValue(undefined);
    const navSpy = vi.spyOn(Router, 'navigate').mockImplementation(() => {});

    maybeOpenTraceFromRoute(makeRoute({local_cache_key: 'missing-uuid'}));
    await flushPromises();
    await flushPromises();

    expect(navSpy).toHaveBeenCalledWith(`#!/viewer?s=${HASH_1}`);
  });
});

describe('loadPermalink stale guard and permalinkId forwarding', () => {
  afterEach(() => {
    vi.restoreAllMocks();
  });

  test('forwards gcsFileName as permalinkId to openTraceFromUrl', async () => {
    const app = mockApp(undefined);
    vi.spyOn(globalThis, 'fetch').mockResolvedValue(
      new Response(
        JSON.stringify({
          traceUrl: 'https://example.com/trace.pftrace',
          traceTitle: 'trace.pftrace',
        }),
        {status: 200},
      ),
    );

    await permalink.loadPermalink(HASH_1);
    expect(app.openTraceFromUrl).toHaveBeenCalledWith(
      'https://example.com/trace.pftrace',
      undefined,
      'trace.pftrace',
      HASH_1,
    );
  });

  test('does not open trace when marked stale while fetching', async () => {
    const app = mockApp(undefined);
    let stale = false;
    vi.spyOn(globalThis, 'fetch').mockImplementation(async () => {
      stale = true;
      return new Response(
        JSON.stringify({
          traceUrl: 'https://example.com/trace.pftrace',
          traceTitle: 'trace.pftrace',
        }),
        {status: 200},
      );
    });

    await permalink.loadPermalink(HASH_1, () => stale);
    expect(app.openTraceFromUrl).not.toHaveBeenCalled();
  });
});
