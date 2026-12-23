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

import m from 'mithril';
import {afterEach, beforeEach, describe, expect, test, vi} from 'vitest';
import {prettyDOM} from '@testing-library/dom';
import {
  matchRoute,
  type RouteHandler,
  Router,
  type RouterAttrs,
  type Routes,
} from './router';

// DOM tests for the Router widget. Router is rendered into `container` (jsdom,
// set globally in vitest.config.mjs) via m.render and the resulting DOM is
// queried. Failures attach a prettyDOM() dump as the assertion message.

let container: HTMLElement;

beforeEach(() => {
  container = document.createElement('div');
  document.body.appendChild(container);
});

afterEach(() => {
  m.render(container, null);
  container.remove();
});

function dumpDom(): string {
  const out = prettyDOM(container);
  return typeof out === 'string' ? out : '';
}

function render(attrs: RouterAttrs) {
  m.render(container, m(Router, attrs));
}

// Returns the text of the element with the given class, or undefined if it is
// not in the DOM.
function textOf(cls: string): string | undefined {
  const el = container.querySelector(`.${cls}`);
  return el?.textContent ?? undefined;
}

// Returns the Gate wrapper element around the element with the given class.
function gateOf(cls: string): HTMLElement | null {
  return (
    container
      .querySelector<HTMLElement>(`.${cls}`)
      ?.closest<HTMLElement>('[data-gate-open]') ?? null
  );
}

const fallback: RouteHandler = () => m('.fallback', 'Not found');

describe('Router', () => {
  const routes: Routes = {
    'overview': () => m('.overview', 'Overview'),
    'object/:id': ({params}) => m('.object', params.id),
    'a/:x/b/:y': ({params}) => m('.pair', `${params.x},${params.y}`),
  };

  describe('when matching a path', () => {
    test('renders the handler for a literal route', () => {
      render({path: 'overview', routes, fallback});
      expect(textOf('overview'), dumpDom()).toBe('Overview');
      expect(textOf('fallback'), dumpDom()).toBeUndefined();
    });

    test('ignores leading and trailing slashes', () => {
      render({path: '/overview/', routes, fallback});
      expect(textOf('overview'), dumpDom()).toBe('Overview');
    });

    test('renders the fallback on a segment-count mismatch', () => {
      render({path: '/object/1/extra', routes, fallback});
      expect(textOf('object'), dumpDom()).toBeUndefined();
      expect(textOf('fallback'), dumpDom()).toBe('Not found');
    });

    test('handles empty paths', () => {
      render({
        path: '',
        routes: {'': () => m('.root', 'Root'), ...routes},
        fallback,
      });
      expect(textOf('root'), dumpDom()).toBe('Root');
    });

    test('prefers the first matching route', () => {
      render({
        path: '/object/special',
        routes: {
          'object/special': () => m('.special', 'Special'),
          'object/:id': ({params}) => m('.object', params.id),
        },
        fallback,
      });
      expect(textOf('special'), dumpDom()).toBe('Special');
      expect(textOf('object'), dumpDom()).toBeUndefined();
    });

    test('calls only the matched handler', () => {
      const overview = vi.fn(() => m('.overview'));
      const object = vi.fn(() => m('.object'));
      const fb = vi.fn(() => m('.fallback'));
      render({
        path: '/object/1',
        routes: {'overview': overview, 'object/:id': object},
        fallback: fb,
      });
      expect(overview).not.toHaveBeenCalled();
      expect(object).toHaveBeenCalledTimes(1);
      expect(object).toHaveBeenCalledWith({
        path: '/object/1',
        pattern: 'object/:id',
        params: {id: '1'},
        query: {},
      });
      expect(fb).not.toHaveBeenCalled();
    });
  });

  describe('with parameterised routes', () => {
    test('captures :param segments', () => {
      render({path: '/object/0x1a', routes, fallback});
      expect(textOf('object'), dumpDom()).toBe('0x1a');
    });

    test('captures multiple :param segments', () => {
      render({path: '/a/1/b/2', routes, fallback});
      expect(textOf('pair'), dumpDom()).toBe('1,2');
    });

    test('URI-decodes captured params', () => {
      render({path: '/object/foo%20bar%2Fbaz', routes, fallback});
      expect(textOf('object'), dumpDom()).toBe('foo bar/baz');
    });

    test('renders the fallback on malformed percent-encoding', () => {
      render({path: '/object/%E0%A4', routes, fallback});
      expect(textOf('object'), dumpDom()).toBeUndefined();
      expect(textOf('fallback'), dumpDom()).toBe('Not found');
    });
  });

  describe('when no route matches', () => {
    test('renders the fallback', () => {
      render({path: '/nope', routes, fallback});
      expect(textOf('fallback'), dumpDom()).toBe('Not found');
    });

    test('renders nothing if there is no fallback', () => {
      render({path: '/nope', routes});
      expect(container.childNodes.length, dumpDom()).toBe(0);
    });

    test('passes empty params to the fallback', () => {
      const fb = vi.fn(() => m('.fallback'));
      render({path: '/nope', routes, fallback: fb});
      expect(fb).toHaveBeenCalledWith({path: '/nope', params: {}, query: {}});
    });
  });

  describe('when uncached', () => {
    test('unmounts the previous route on navigation', () => {
      let inits = 0;
      let removes = 0;
      const Stateful: m.Component = {
        oninit: () => {
          inits++;
        },
        onremove: () => {
          removes++;
        },
        view: () => m('.stateful'),
      };
      const statefulRoutes: Routes = {
        stateful: () => m(Stateful),
        other: () => m('.other'),
      };

      render({path: '/stateful', routes: statefulRoutes});
      expect(inits).toBe(1);

      render({path: '/other', routes: statefulRoutes});
      expect(container.querySelector('.stateful'), dumpDom()).toBeNull();
      expect(removes).toBe(1);

      // Navigating back mounts a fresh instance.
      render({path: '/stateful', routes: statefulRoutes});
      expect(inits).toBe(2);
    });
  });

  describe('when cached', () => {
    const routes: Routes = {
      'overview': () => m('.overview', 'Overview'),
      'object/:id': ({params}) => m('.object', params.id),
    };

    test('keeps previously matched routes mounted but hidden', () => {
      render({path: '/overview', routes, fallback, cached: true});
      const overviewEl = container.querySelector('.overview');
      expect(gateOf('overview')?.dataset.gateOpen, dumpDom()).toBe('true');

      render({path: '/object/1', routes, fallback, cached: true});
      // Same DOM node, still connected, but its gate is closed.
      expect(container.querySelector('.overview'), dumpDom()).toBe(overviewEl);
      expect(gateOf('overview')?.dataset.gateOpen, dumpDom()).toBe('false');
      expect(gateOf('overview')?.style.display, dumpDom()).toBe('none');
      expect(gateOf('object')?.dataset.gateOpen, dumpDom()).toBe('true');

      render({path: '/overview', routes, fallback, cached: true});
      expect(container.querySelector('.overview'), dumpDom()).toBe(overviewEl);
      expect(gateOf('overview')?.dataset.gateOpen, dumpDom()).toBe('true');
      expect(gateOf('object')?.dataset.gateOpen, dumpDom()).toBe('false');
    });

    test('preserves component state across navigation', () => {
      let inits = 0;
      const Stateful: m.Component = {
        oninit: () => {
          inits++;
        },
        view: () => m('.stateful'),
      };
      const statefulRoutes: Routes = {
        stateful: () => m(Stateful),
        other: () => m('.other'),
      };

      render({path: '/stateful', routes: statefulRoutes, cached: true});
      render({path: '/other', routes: statefulRoutes, cached: true});
      render({path: '/stateful', routes: statefulRoutes, cached: true});
      expect(inits).toBe(1);
    });

    test('keeps at most one cached Gate per route pattern and unmounts replaced paths', () => {
      let inits = 0;
      let removes = 0;
      const Obj: m.Component<{readonly id?: string}> = {
        oninit: () => {
          inits++;
        },
        onremove: () => {
          removes++;
        },
        view: ({attrs}) => m('.object', attrs.id),
      };
      const objHandler = vi.fn(
        ({params}: {readonly params: Record<string, string>}) =>
          m(Obj, {id: params.id}),
      );
      const slottedRoutes: Routes = {
        'overview': () => m('.overview', 'Overview'),
        'object/:id': objHandler,
      };

      render({
        path: '/object/1',
        routes: slottedRoutes,
        fallback,
        cached: true,
      });
      const object1El = container.querySelector('.object');
      expect(object1El?.textContent, dumpDom()).toBe('1');
      expect(inits).toBe(1);
      expect(removes).toBe(0);
      expect(objHandler).toHaveBeenCalledTimes(1);

      // Navigating to another pattern hides object/1 without unmounting it.
      render({
        path: '/overview',
        routes: slottedRoutes,
        fallback,
        cached: true,
      });
      expect(container.querySelector('.object'), dumpDom()).toBe(object1El);
      expect(gateOf('object')?.dataset.gateOpen, dumpDom()).toBe('false');
      expect(removes).toBe(0);
      expect(objHandler).toHaveBeenCalledTimes(2); // 1 closing render.

      // Navigating back to /object/1 reuses the cached Gate.
      render({
        path: '/object/1',
        routes: slottedRoutes,
        fallback,
        cached: true,
      });
      expect(container.querySelector('.object'), dumpDom()).toBe(object1El);
      expect(inits).toBe(1);
      expect(removes).toBe(0);
      expect(objHandler).toHaveBeenCalledTimes(3);

      // Matching the same pattern with a new concrete path replaces the slot:
      // object/1 unmounts cleanly (no closing render) and object/2 mounts.
      render({
        path: '/object/2',
        routes: slottedRoutes,
        fallback,
        cached: true,
      });
      const objects = Array.from(container.querySelectorAll('.object'));
      expect(objects.length, dumpDom()).toBe(1);
      expect(objects[0]?.textContent, dumpDom()).toBe('2');
      expect(inits).toBe(2);
      expect(removes).toBe(1);
      expect(objHandler).toHaveBeenCalledTimes(4);
    });

    test('evicts cached routes when their pattern is removed from routes', () => {
      const makeRoutes = (openIds: string[]): Routes => ({
        'overview': () => m('.overview', 'Overview'),
        ...Object.fromEntries(
          openIds.map((id) => [`object/${id}`, () => m('.object', id)]),
        ),
        'object/:id': ({params}) => m('.object', params.id),
      });

      render({path: '/object/1', routes: makeRoutes(['1', '2']), cached: true});
      render({path: '/object/2', routes: makeRoutes(['1', '2']), cached: true});
      expect(container.querySelectorAll('.object').length, dumpDom()).toBe(2);

      // Remove literal route object/1 while viewing object/2 (even though
      // catch-all object/:id remains in routes).
      render({path: '/object/2', routes: makeRoutes(['2']), cached: true});
      const remaining = Array.from(container.querySelectorAll('.object'));
      expect(remaining.length, dumpDom()).toBe(1);
      expect(remaining[0]?.textContent, dumpDom()).toBe('2');
    });

    test('preserves Gate when promoted from catch-all to literal route', () => {
      let inits = 0;
      let removes = 0;
      const Obj: m.Component<{readonly id?: string}> = {
        oninit: () => {
          inits++;
        },
        onremove: () => {
          removes++;
        },
        view: ({attrs}) => m('.object', attrs.id),
      };
      const catchAllRoutes: Routes = {
        'overview': () => m('.overview', 'Overview'),
        'object/:id': ({params}) => m(Obj, {id: params.id}),
      };
      const promotedRoutes: Routes = {
        'overview': () => m('.overview', 'Overview'),
        'object/1': () => m(Obj, {id: '1'}),
        'object/:id': ({params}) => m(Obj, {id: params.id}),
      };

      render({path: '/object/1', routes: catchAllRoutes, cached: true});
      expect(inits).toBe(1);

      render({path: '/object/1', routes: promotedRoutes, cached: true});
      expect(inits).toBe(1);
      expect(removes).toBe(0);
      expect(container.querySelectorAll('.object').length, dumpDom()).toBe(1);
      expect(textOf('object'), dumpDom()).toBe('1');

      // Closing the promoted literal route evicts it completely (no duplicate
      // copy left behind in the catch-all slot).
      render({path: '/overview', routes: catchAllRoutes, cached: true});
      expect(removes).toBe(1);
      expect(container.querySelector('.object'), dumpDom()).toBeNull();
    });

    test('renders cached routes in declaration order', () => {
      render({path: '/object/1', routes, fallback, cached: true});
      render({path: '/overview', routes, fallback, cached: true});
      const order = Array.from(
        container.querySelectorAll('.overview, .object'),
      ).map((el) => el.className);
      expect(order, dumpDom()).toEqual(['overview', 'object']);
    });

    test('renders the fallback alongside hidden cached routes', () => {
      render({path: '/overview', routes, fallback, cached: true});
      render({path: '/nope', routes, fallback, cached: true});
      expect(textOf('fallback'), dumpDom()).toBe('Not found');
      expect(gateOf('fallback'), dumpDom()).toBeNull();
      expect(gateOf('overview')?.dataset.gateOpen, dumpDom()).toBe('false');
    });

    test('does not cache the fallback', () => {
      render({path: '/nope', routes, fallback, cached: true});
      expect(textOf('fallback'), dumpDom()).toBe('Not found');

      render({path: '/overview', routes, fallback, cached: true});
      expect(textOf('fallback'), dumpDom()).toBeUndefined();
    });

    test('re-renders a closing route once and skips already-hidden routes', () => {
      const overview = vi.fn(() => m('.overview'));
      const cachedRoutes: Routes = {...routes, overview};
      render({path: '/overview', routes: cachedRoutes, cached: true});
      expect(overview).toHaveBeenCalledTimes(1);

      // Navigating away triggers one final closing render for Gate's wasOpen pass.
      render({path: '/object/1', routes: cachedRoutes, cached: true});
      expect(overview).toHaveBeenCalledTimes(2);

      // Subsequent navigations do not re-render already-hidden routes.
      render({path: '/object/2', routes: cachedRoutes, cached: true});
      render({path: '/object/3', routes: cachedRoutes, cached: true});
      expect(overview).toHaveBeenCalledTimes(2);
    });

    test('fires child onupdate once after its Gate closes with display: none', () => {
      const observedGateStates: Array<{
        open: string | undefined;
        display: string;
      }> = [];
      const Child: m.Component = {
        onupdate(vnode) {
          const gate = vnode.dom.closest<HTMLElement>('[data-gate-open]');
          observedGateStates.push({
            open: gate?.dataset.gateOpen,
            display: gate?.style.display ?? '',
          });
        },
        view: () => m('.child'),
      };
      const childRoutes: Routes = {
        'first': () => m(Child),
        'second/:id': ({params}) => m('.second', params.id),
      };

      render({path: '/first', routes: childRoutes, cached: true});
      expect(observedGateStates).toEqual([]);

      // Closing transition fires onupdate once after display: none is applied.
      render({path: '/second/1', routes: childRoutes, cached: true});
      expect(observedGateStates).toEqual([{open: 'false', display: 'none'}]);

      // Further updates while hidden do not fire onupdate again.
      render({path: '/second/2', routes: childRoutes, cached: true});
      expect(observedGateStates).toEqual([{open: 'false', display: 'none'}]);
    });

    test('drops the cache when cached is turned off', () => {
      render({path: '/overview', routes, fallback, cached: true});
      render({path: '/object/1', routes, fallback, cached: false});
      expect(container.querySelector('.overview'), dumpDom()).toBeNull();
      expect(textOf('object'), dumpDom()).toBe('1');
    });
  });

  describe('with paramsDelimiter', () => {
    const matrixRoutes: Routes = {
      'objects': ({query}) => m('.objects', query.cls ?? 'all'),
      'bitmaps': ({query}) =>
        m('.bitmaps', `${query.id ?? 'none'}:${query.fk ?? 'none'}`),
      'object/:id': ({params, query}) =>
        m('.object', `${params.id}:${query.tab ?? ''}`),
    };

    test('strips inline params before matching and decodes into query', () => {
      render({
        path: '/objects;cls=java.lang.String%5B%5D',
        routes: matrixRoutes,
        paramsDelimiter: ';',
        fallback,
      });
      expect(textOf('objects'), dumpDom()).toBe('java.lang.String[]');
    });

    test('decodes multiple inline params including encoded separators', () => {
      render({
        path: '/bitmaps;id=0x2a;fk=a%2Fb%3Bc%3Dd',
        routes: matrixRoutes,
        paramsDelimiter: ';',
        fallback,
      });
      expect(textOf('bitmaps'), dumpDom()).toBe('0x2a:a/b;c=d');
    });

    test('combines :param path captures with inline params', () => {
      render({
        path: '/object/0x10;tab=fields',
        routes: matrixRoutes,
        paramsDelimiter: ';',
        fallback,
      });
      expect(textOf('object'), dumpDom()).toBe('0x10:fields');
    });

    test('shares one cached Gate across different inline params on the same path', () => {
      render({
        path: '/objects;cls=Foo',
        routes: matrixRoutes,
        paramsDelimiter: ';',
        cached: true,
      });
      const el = container.querySelector('.objects');
      expect(el?.textContent, dumpDom()).toBe('Foo');

      render({
        path: '/objects;cls=Bar',
        routes: matrixRoutes,
        paramsDelimiter: ';',
        cached: true,
      });
      const all = container.querySelectorAll('.objects');
      expect(all.length, dumpDom()).toBe(1);
      expect(all[0], dumpDom()).toBe(el);
      expect(all[0]?.textContent, dumpDom()).toBe('Bar');
    });

    test('falls back on malformed percent-encoding in inline params', () => {
      render({
        path: '/objects;cls=%E0%A4',
        routes: matrixRoutes,
        paramsDelimiter: ';',
        fallback,
      });
      expect(textOf('objects'), dumpDom()).toBeUndefined();
      expect(textOf('fallback'), dumpDom()).toBe('Not found');
    });
  });

  describe('with layout', () => {
    test('renders layout once outside cached Gates with matched context', () => {
      let sidebarInits = 0;
      const Sidebar: m.Component<{readonly active?: string}> = {
        oninit: () => {
          sidebarInits++;
        },
        view: ({attrs}) => m('.sidebar', attrs.active ?? 'none'),
      };

      const layout = (ctx: {readonly pattern?: string}, outlet: m.Children) =>
        m('.shell', [m(Sidebar, {active: ctx.pattern}), outlet]);

      render({path: '/overview', routes, cached: true, layout, fallback});
      expect(textOf('sidebar'), dumpDom()).toBe('overview');
      expect(textOf('overview'), dumpDom()).toBe('Overview');

      render({path: '/object/0x1', routes, cached: true, layout, fallback});
      expect(textOf('sidebar'), dumpDom()).toBe('object/:id');
      expect(sidebarInits).toBe(1);
      expect(container.querySelectorAll('.sidebar').length, dumpDom()).toBe(1);
      // Both Gates stay mounted inside .shell.
      expect(container.querySelector('.overview'), dumpDom()).not.toBeNull();
      expect(textOf('object'), dumpDom()).toBe('0x1');
    });
  });

  describe('with redirects', () => {
    test('renders the target route immediately', () => {
      const redirectRoutes: Routes = {
        '': {redirect: 'overview'},
        'overview': () => m('.overview', 'Overview'),
        'object/:id': ({params}) => m('.object', params.id),
      };

      render({path: '', routes: redirectRoutes, fallback});
      expect(textOf('overview'), dumpDom()).toBe('Overview');
      expect(textOf('fallback'), dumpDom()).toBeUndefined();
    });

    test('supports dynamic redirect functions using captured params and query', () => {
      const redirectRoutes: Routes = {
        'legacy/:id': {
          redirect: ({params, query}) =>
            `object/${params.id}${query.tab ? `;tab=${query.tab}` : ''}`,
        },
        'object/:id': ({params, query}) =>
          m('.object', `${params.id}:${query.tab ?? 'none'}`),
      };

      render({
        path: '/legacy/42;tab=fields',
        routes: redirectRoutes,
        paramsDelimiter: ';',
        fallback,
      });
      expect(textOf('object'), dumpDom()).toBe('42:fields');
    });

    test('follows chained redirects', () => {
      const chainedRoutes: Routes = {
        a: {redirect: 'b'},
        b: {redirect: 'c'},
        c: () => m('.dest', 'Arrived'),
      };

      render({path: '/a', routes: chainedRoutes, fallback});
      expect(textOf('dest'), dumpDom()).toBe('Arrived');
    });

    test('falls back without looping when redirects form a cycle', () => {
      const cyclicRoutes: Routes = {
        a: {redirect: 'b'},
        b: {redirect: 'a'},
      };

      render({path: '/a', routes: cyclicRoutes, fallback});
      expect(textOf('fallback'), dumpDom()).toBe('Not found');
    });

    test('falls back when a dynamic redirect returns undefined', () => {
      const guardedRoutes: Routes = {
        'item/:id': {
          redirect: ({params}) => (params.id === '1' ? 'overview' : undefined),
        },
        'overview': () => m('.overview', 'Overview'),
      };

      render({path: '/item/999', routes: guardedRoutes, fallback});
      expect(textOf('fallback'), dumpDom()).toBe('Not found');
    });

    test('passes the resolved target path to fallback when target is outside routes', () => {
      const outerRoutes: Routes = {
        '': {redirect: 'upid/5/snapshot/3'},
      };

      render({
        path: '',
        routes: outerRoutes,
        fallback: ({path}) => m('.resolved', path),
      });
      expect(textOf('resolved'), dumpDom()).toBe('upid/5/snapshot/3');
    });

    test('shares the target cached Gate and never caches redirect routes', () => {
      let inits = 0;
      const Overview: m.Component = {
        oninit: () => {
          inits++;
        },
        view: () => m('.overview', 'Overview'),
      };
      const redirectRoutes: Routes = {
        '': {redirect: 'overview'},
        'overview': () => m(Overview),
        'other': () => m('.other', 'Other'),
      };

      render({path: '', routes: redirectRoutes, cached: true});
      expect(textOf('overview'), dumpDom()).toBe('Overview');
      expect(inits).toBe(1);
      expect(
        container.querySelectorAll('[data-gate-open]').length,
        dumpDom(),
      ).toBe(1);

      // Navigating to the canonical target reuses the exact same cached Gate.
      render({path: '/overview', routes: redirectRoutes, cached: true});
      expect(inits).toBe(1);
      expect(
        container.querySelectorAll('[data-gate-open]').length,
        dumpDom(),
      ).toBe(1);

      render({path: '/other', routes: redirectRoutes, cached: true});
      expect(
        container.querySelectorAll('[data-gate-open]').length,
        dumpDom(),
      ).toBe(2);

      // Returning via the redirect reuses the cached target again.
      render({path: '', routes: redirectRoutes, cached: true});
      expect(inits).toBe(1);
      expect(gateOf('overview')?.dataset.gateOpen, dumpDom()).toBe('true');
      expect(gateOf('other')?.dataset.gateOpen, dumpDom()).toBe('false');
    });
  });

  describe('matchRoute', () => {
    test('returns pattern, normalized cacheKey, params, and query', () => {
      expect(
        matchRoute(
          '/5/heap/objects;cls=java.lang.String',
          [':upid', ':upid/heap/objects'],
          ';',
        ),
      ).toEqual({
        pattern: ':upid/heap/objects',
        cacheKey: '5/heap/objects',
        params: {upid: '5'},
        query: {cls: 'java.lang.String'},
      });
    });

    test('preserves percent-encoding in cacheKey while decoding params', () => {
      expect(
        matchRoute(
          '/5/heap/flamegraph_objects/1/10%2C20',
          [':upid/heap/flamegraph_objects/:dom/:hashes'],
          ';',
        ),
      ).toEqual({
        pattern: ':upid/heap/flamegraph_objects/:dom/:hashes',
        cacheKey: '5/heap/flamegraph_objects/1/10%2C20',
        params: {upid: '5', dom: '1', hashes: '10,20'},
        query: {},
      });
    });
  });
});
