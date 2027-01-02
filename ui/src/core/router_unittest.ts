// Copyright (C) 2018 The Android Open Source Project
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

import {Router} from './router';

describe('Router.parseUrl', () => {
  // Can parse arguments from the search string.
  test('Search parsing', () => {
    const url = 'http://localhost?p=123&s=42&url=a?b?c';
    const route = Router.parseUrl(url);
    const args = route.args;
    expect(args.p).toBe('123');
    expect(args.s).toBe('42');
    expect(args.url).toBe('a?b?c');
    expect(route.fragment).toBe('');
  });

  // Or from the fragment string.
  test('Fragment parsing', () => {
    const url = 'http://localhost/#!/foo?p=123&s=42&url=a?b?c';
    const route = Router.parseUrl(url);
    const args = route.args;
    expect(args.p).toBe('123');
    expect(args.s).toBe('42');
    expect(args.url).toBe('a?b?c');
    expect(route.fragment).toBe('');
  });

  // Or both in which case fragment overrides the search.
  test('Fragment parsing', () => {
    const url =
      'http://localhost/?p=1&s=2&hideSidebar=true#!/foo?s=3&url=4&hideSidebar=false';
    const route = Router.parseUrl(url);
    const args = route.args;
    expect(args.p).toBe('1');
    expect(args.s).toBe('3');
    expect(args.url).toBe('4');
    expect(args.hideSidebar).toBe(false);
    expect(route.fragment).toBe('');
  });

  // + is also space
  test('plus is space query', () => {
    const url = 'http://localhost?query=(foo+%2B+bar),';
    const route = Router.parseUrl(url);
    const args = route.args;
    expect(args.query).toBe('(foo + bar),');
  });

  // + is also space
  test('plus is space hash', () => {
    const url = 'http://localhost#!/foo?query=(foo+%2B+bar),';
    const route = Router.parseUrl(url);
    const args = route.args;
    expect(args.query).toBe('(foo + bar),');
  });

  test('Nested fragment', () => {
    const url =
      'http://localhost/?p=1&s=2&hideSidebar=true#!/foo?s=3&url=4&hideSidebar=false#myfragment';
    const route = Router.parseUrl(url);
    expect(route.fragment).toBe('myfragment');
  });

  test('hideStatusbar parsing', () => {
    const route = Router.parseUrl('http://localhost/?hideStatusbar=true');
    expect(route.args.hideStatusbar).toBe(true);
  });
});

describe('Router.parseFragment', () => {
  test('empty route broken into empty components', () => {
    const {page, subpage, args} = Router.parseFragment('');
    expect(page).toBe('');
    expect(subpage).toBe('');
    expect(args.mode).toBe(undefined);
  });

  test('by default args are undefined', () => {
    // This prevents the url from becoming messy.
    const {args} = Router.parseFragment('');
    expect(args).toEqual({});
  });

  test('invalid route broken into empty components', () => {
    const {page, subpage} = Router.parseFragment('/bla');
    expect(page).toBe('');
    expect(subpage).toBe('');
  });

  test('simple route has page defined', () => {
    const {page, subpage} = Router.parseFragment('#!/record');
    expect(page).toBe('/record');
    expect(subpage).toBe('');
  });

  test('simple route has both components defined', () => {
    const {page, subpage} = Router.parseFragment('#!/record/memory');
    expect(page).toBe('/record');
    expect(subpage).toBe('/memory');
  });

  test('route broken at first slash', () => {
    const {page, subpage} = Router.parseFragment('#!/record/memory/stuff');
    expect(page).toBe('/record');
    expect(subpage).toBe('/memory/stuff');
  });

  test('parameters separated from route', () => {
    const {page, subpage, args} = Router.parseFragment(
      '#!/record/memory?url=http://localhost:1234/aaaa',
    );
    expect(page).toBe('/record');
    expect(subpage).toBe('/memory');
    expect(args.url).toEqual('http://localhost:1234/aaaa');
  });

  test('openFromAndroidBugTool can be false', () => {
    const {args} = Router.parseFragment('#!/?openFromAndroidBugTool=false');
    expect(args.openFromAndroidBugTool).toEqual(false);
  });

  test('openFromAndroidBugTool can be true', () => {
    const {args} = Router.parseFragment('#!/?openFromAndroidBugTool=true');
    expect(args.openFromAndroidBugTool).toEqual(true);
  });

  test('bad modes are coerced to default', () => {
    const {args} = Router.parseFragment('#!/?mode=1234');
    expect(args.mode).toEqual(undefined);
  });

  test('bad hideSidebar is coerced to default', () => {
    const {args} = Router.parseFragment('#!/?hideSidebar=helloworld!');
    expect(args.hideSidebar).toEqual(undefined);
  });

  test('bad hideStatusbar is coerced to default', () => {
    const {args} = Router.parseFragment('#!/?hideStatusbar=helloworld!');
    expect(args.hideStatusbar).toEqual(undefined);
  });
});

describe('Router.onHashChange trace selector propagation', () => {
  function createHashChangeEvent(oldURL: string, newURL: string) {
    return {oldURL, newURL} as HashChangeEvent;
  }

  function stubLocationReplace() {
    const replaceSpy = vi.fn();
    vi.stubGlobal('location', {
      href: 'http://localhost/',
      hash: '',
      replace: replaceSpy,
    });
    return replaceSpy;
  }

  afterEach(() => {
    vi.unstubAllGlobals();
    vi.restoreAllMocks();
    window.onhashchange = null;
  });

  test('propagates local_cache_key across bare navigations', () => {
    const replaceSpy = stubLocationReplace();
    new Router();
    window.onhashchange!(
      createHashChangeEvent(
        'http://localhost/#!/viewer?local_cache_key=abc-123',
        'http://localhost/#!/info',
      ),
    );
    expect(replaceSpy).toHaveBeenCalledWith('#!/info?local_cache_key=abc-123');
  });

  test('propagates s across bare navigations', () => {
    const replaceSpy = stubLocationReplace();
    new Router();
    window.onhashchange!(
      createHashChangeEvent(
        'http://localhost/#!/viewer?s=deadbeef',
        'http://localhost/#!/info',
      ),
    );
    expect(replaceSpy).toHaveBeenCalledWith('#!/info?s=deadbeef');
  });

  test('does not propagate s across explicit trace selectors', () => {
    const replaceSpy = stubLocationReplace();
    const onRouteChanged = vi.fn();
    const router = new Router();
    router.onRouteChanged = onRouteChanged;

    window.onhashchange!(
      createHashChangeEvent(
        'http://localhost/#!/viewer?s=hash1',
        'http://localhost/#!/viewer?s=hash2',
      ),
    );
    expect(onRouteChanged).toHaveBeenLastCalledWith(
      expect.objectContaining({page: '/viewer', args: {s: 'hash2'}}),
    );

    window.onhashchange!(
      createHashChangeEvent(
        'http://localhost/#!/viewer?s=hash1',
        'http://localhost/#!/viewer?local_cache_key=uuid-1',
      ),
    );
    expect(onRouteChanged).toHaveBeenLastCalledWith(
      expect.objectContaining({
        page: '/viewer',
        args: {local_cache_key: 'uuid-1'},
      }),
    );

    window.onhashchange!(
      createHashChangeEvent(
        'http://localhost/#!/viewer?s=hash1',
        'http://localhost/#!/?url=https://example.com/a.pftrace',
      ),
    );
    expect(replaceSpy).toHaveBeenCalledWith(
      '#!?url=https%3A%2F%2Fexample.com%2Fa.pftrace',
    );
  });

  test('does not propagate local_cache_key onto explicit s or url navigations', () => {
    const replaceSpy = stubLocationReplace();
    const router = new Router();
    router.onRouteChanged = vi.fn();

    window.onhashchange!(
      createHashChangeEvent(
        'http://localhost/#!/viewer?local_cache_key=uuid-1',
        'http://localhost/#!/?s=hash1',
      ),
    );
    expect(replaceSpy).toHaveBeenCalledWith('#!?s=hash1');

    window.onhashchange!(
      createHashChangeEvent(
        'http://localhost/#!/viewer?local_cache_key=uuid-1',
        'http://localhost/#!/?url=https://example.com/a.pftrace',
      ),
    );
    expect(replaceSpy).toHaveBeenCalledWith(
      '#!?url=https%3A%2F%2Fexample.com%2Fa.pftrace',
    );
  });
});
