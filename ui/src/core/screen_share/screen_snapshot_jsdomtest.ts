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
import {featureName, type FeatureName} from '../../base/feature_name';
import {
  OWNER_IS_OVERLAY_ATTRIBUTE,
  withOwner,
} from '../../base/owner_attribute';
import {Portal} from '../../widgets/portal';
import {attributionKey, CORE_OWNER, UNATTRIBUTED} from '../ownership';
import {ScreenSnapshot} from './screen_snapshot';

let root: HTMLElement;
let defaults: HTMLStyleElement;

beforeEach(() => {
  // jsdom leaves properties nobody set empty, where a browser computes their
  // initial value, and doesn't expand the overflow shorthand.
  defaults = document.createElement('style');
  defaults.textContent =
    '* { overflow-x: visible; overflow-y: visible; position: static; }';
  document.head.appendChild(defaults);
  root = document.createElement('div');
  document.body.appendChild(root);
});

afterEach(() => {
  root.remove();
  defaults.remove();
});

// jsdom has no layout, so give an element a box by hand. Elements without
// one report no client rects, as hidden elements and display: contents
// wrappers do in a browser.
function layout(
  el: HTMLElement,
  left: number,
  top: number,
  right: number,
  bottom: number,
): HTMLElement {
  const rect = new DOMRect(left, top, right - left, bottom - top);
  el.getBoundingClientRect = () => rect;
  el.getClientRects = () => [rect] as unknown as DOMRectList;
  return el;
}

function div(
  attrs: {owner?: string; feature?: string; style?: string} = {},
): HTMLElement {
  const el = document.createElement('div');
  if (attrs.owner !== undefined) el.setAttribute('data-owner', attrs.owner);
  if (attrs.feature !== undefined) {
    el.setAttribute('data-feature', attrs.feature);
  }
  if (attrs.style !== undefined) el.setAttribute('style', attrs.style);
  return el;
}

// The boxes a snapshot of the page reads, as plain objects.
function readBoxes() {
  return ScreenSnapshot.take().boxes.map(({owner, feature, bounds}) => ({
    owner,
    ...(feature !== undefined && {feature}),
    left: bounds.left,
    top: bounds.top,
    right: bounds.right,
    bottom: bounds.bottom,
  }));
}

describe('ScreenSnapshot.take', () => {
  test('returns each labeled element with its box, in page order', () => {
    const outer = layout(div({owner: 'outer'}), 0, 0, 100, 100);
    const inner = layout(div({owner: 'inner'}), 10, 10, 20, 20);
    outer.append(inner);
    root.append(outer);
    expect(readBoxes()).toEqual([
      {owner: 'outer', left: 0, top: 0, right: 100, bottom: 100},
      {owner: 'inner', left: 10, top: 10, right: 20, bottom: 20},
    ]);
  });

  test("credits a wrapper's children to the wrapper's owner", () => {
    const wrapper = div({owner: 'a', style: 'display: contents'});
    wrapper.append(layout(div(), 0, 0, 10, 10), layout(div(), 0, 10, 10, 20));
    root.append(wrapper);
    expect(readBoxes()).toEqual([
      {owner: 'a', left: 0, top: 0, right: 10, bottom: 10},
      {owner: 'a', left: 0, top: 10, right: 10, bottom: 20},
    ]);
  });

  test('a labeled child of a wrapper is listed again with its own owner', () => {
    const wrapper = div({owner: 'a', style: 'display: contents'});
    wrapper.append(layout(div({owner: 'b'}), 0, 0, 10, 10));
    root.append(wrapper);
    expect(readBoxes().map((b) => b.owner)).toEqual(['a', 'b']);
  });

  test('reads data-feature wrappers and stops features at nested owners', () => {
    const outer = layout(div({owner: 'a'}), 0, 0, 100, 100);
    const featureWrapper = div({
      feature: 'estimates_tab',
      style: 'display: contents',
    });
    const chart = layout(div(), 10, 10, 50, 50);
    const nestedOwner = layout(div({owner: 'b'}), 20, 20, 30, 30);
    featureWrapper.append(chart, nestedOwner);
    outer.append(featureWrapper);
    root.append(outer);

    expect(readBoxes()).toEqual([
      {owner: 'a', left: 0, top: 0, right: 100, bottom: 100},
      {
        owner: 'a',
        feature: 'estimates_tab',
        left: 10,
        top: 10,
        right: 50,
        bottom: 50,
      },
      {
        owner: 'a',
        feature: 'estimates_tab',
        left: 20,
        top: 20,
        right: 30,
        bottom: 30,
      },
      {owner: 'b', left: 20, top: 20, right: 30, bottom: 30},
    ]);

    const snapshot = ScreenSnapshot.take();
    expect(snapshot.findAttributionAt(5, 5)).toEqual({owner: 'a'});
    expect(snapshot.findAttributionAt(15, 15)).toEqual({
      owner: 'a',
      feature: 'estimates_tab',
    });
    expect(snapshot.findAttributionAt(25, 25)).toEqual({owner: 'b'});
  });

  describe('overlays', () => {
    test('are painted last, with everything inside them', () => {
      const overlay = layout(div({owner: 'overlay'}), 0, 0, 50, 50);
      overlay.setAttribute('data-owner-is-overlay', '');
      overlay.append(layout(div({owner: 'in overlay'}), 0, 0, 10, 10));
      root.append(overlay, layout(div({owner: 'later'}), 0, 0, 100, 100));
      expect(readBoxes().map((b) => b.owner)).toEqual([
        'later',
        'overlay',
        'in overlay',
      ]);
    });

    test('are painted in page order among themselves', () => {
      const dialog = layout(div(), 0, 0, 100, 100);
      dialog.setAttribute('data-owner-is-overlay', '');
      const menu = layout(div({owner: 'menu'}), 0, 0, 10, 10);
      menu.setAttribute('data-owner-is-overlay', '');
      root.append(dialog, menu);
      expect(readBoxes().map((b) => b.owner)).toEqual([UNATTRIBUTED, 'menu']);
    });

    test('inherit the surrounding owner when unlabeled', () => {
      const overlay = () => {
        const el = layout(div(), 0, 0, 10, 10);
        el.setAttribute('data-owner-is-overlay', '');
        return el;
      };
      const labeled = div({owner: 'a'});
      labeled.append(overlay());
      root.append(overlay(), labeled);
      expect(readBoxes().map((b) => b.owner)).toEqual([UNATTRIBUTED, 'a']);
    });

    test('inherit owner from a withOwner wrapper', () => {
      m.render(root, [
        withOwner(
          CORE_OWNER,
          m('.core-modal', {[OWNER_IS_OVERLAY_ATTRIBUTE]: ''}),
        ),
        withOwner('dev.perfetto.Timeline', m('.background')),
        withOwner(
          'dev.perfetto.Foo',
          m('.plugin-modal', {[OWNER_IS_OVERLAY_ATTRIBUTE]: ''}),
        ),
      ]);
      try {
        layout(
          root.querySelector('.core-modal') as HTMLElement,
          0,
          0,
          100,
          100,
        );
        layout(
          root.querySelector('.background') as HTMLElement,
          0,
          0,
          100,
          100,
        );
        layout(
          root.querySelector('.plugin-modal') as HTMLElement,
          10,
          10,
          90,
          90,
        );
        const snapshot = ScreenSnapshot.take();
        // The fullscreen overlay paints above the later background element
        // with the core owner, while the nested plugin overlay attributes to
        // its plugin.
        expect(snapshot.findOwnerAt(5, 5)).toBe(CORE_OWNER);
        expect(snapshot.findOwnerAt(50, 50)).toBe('dev.perfetto.Foo');
      } finally {
        m.render(root, null);
      }
    });

    test('discovers portals and paints them in the overlay layer with origin attribution', () => {
      const f = featureName('popup_menu');
      const host = div();
      const later = layout(div({owner: 'later'}), 0, 0, 100, 100);
      root.append(host, later);

      m.render(
        host,
        m(
          '',
          {'data-owner': 'com.example.A'},
          m('', {'data-feature': f}, m(Portal, m('.popup'))),
        ),
      );
      try {
        const portalEl = document.querySelector('.popup')!.parentElement!;
        layout(portalEl, 10, 10, 50, 50);

        expect(readBoxes()).toEqual([
          {owner: 'later', left: 0, top: 0, right: 100, bottom: 100},
          {
            owner: 'com.example.A',
            feature: f,
            left: 10,
            top: 10,
            right: 50,
            bottom: 50,
          },
        ]);
      } finally {
        m.render(host, null);
      }
    });
  });

  describe('sticky headers', () => {
    test('are painted over what follows them in their parent', () => {
      // A group: a sticky header, then child tracks that scroll under it.
      const group = div();
      const header = layout(
        div({owner: 'header', style: 'position: sticky'}),
        0,
        0,
        100,
        10,
      );
      header.append(layout(div({owner: 'in header'}), 0, 0, 10, 10));
      group.append(header, layout(div({owner: 'child'}), 0, 0, 100, 10));
      root.append(group, layout(div({owner: 'after group'}), 0, 0, 100, 10));
      expect(readBoxes().map((b) => b.owner)).toEqual([
        'child',
        'header',
        'in header',
        'after group',
      ]);
    });

    test('are painted inner before outer when nested', () => {
      const sticky = (owner: string) =>
        layout(div({owner, style: 'position: sticky'}), 0, 0, 100, 10);
      const inner = div();
      inner.append(
        sticky('inner header'),
        layout(div({owner: 'leaf'}), 0, 0, 100, 10),
      );
      const outer = div();
      outer.append(sticky('outer header'), inner);
      root.append(outer);
      expect(readBoxes().map((b) => b.owner)).toEqual([
        'leaf',
        'inner header',
        'outer header',
      ]);
    });
  });
});

describe('ScreenSnapshot', () => {
  const VIEWPORT = {left: 0, top: 0, right: 100, bottom: 100};
  const box = (
    owner: string,
    left: number,
    top: number,
    right: number,
    bottom: number,
    feature?: FeatureName,
  ) => ({
    owner,
    ...(feature !== undefined && {feature}),
    bounds: {left, top, right, bottom},
  });

  test('parts no box covers are unattributed', () => {
    const snapshot = new ScreenSnapshot(VIEWPORT, [box('a', 0, 0, 50, 50)]);
    expect(snapshot.findOwnerAt(20, 20)).toBe('a');
    expect(snapshot.findOwnerAt(70, 70)).toBe(UNATTRIBUTED);
  });

  test('findAttributionAt and listRegions preserve features', () => {
    const f = featureName('cpu_chart');
    const snapshot = new ScreenSnapshot(VIEWPORT, [
      box('a', 0, 0, 100, 100),
      box('a', 0, 0, 50, 100, f),
    ]);
    expect(snapshot.findAttributionAt(25, 50)).toEqual({
      owner: 'a',
      feature: f,
    });
    expect(snapshot.findAttributionAt(75, 50)).toEqual({owner: 'a'});
    expect(snapshot.listRegions()).toEqual([
      {
        owner: 'a',
        feature: f,
        bounds: {left: 0, top: 0, right: 50, bottom: 100},
      },
      {owner: 'a', bounds: {left: 50, top: 0, right: 100, bottom: 100}},
    ]);
    expect(snapshot.computeShares()).toEqual(
      new Map([
        [attributionKey({owner: 'a', feature: f}), 500],
        ['a', 500],
      ]),
    );
  });

  test('shares are exact, in thousandths, including unattributed', () => {
    // The viewport is 100 x 100, so a thousandth is 10 square pixels.
    const snapshot = new ScreenSnapshot(VIEWPORT, [
      box('a', 0, 0, 50, 100),
      box('b', 50, 0, 100, 40),
      box('c', 20, 20, 70, 70),
    ]);
    expect(snapshot.computeShares()).toEqual(
      new Map([
        ['a', 350],
        ['b', 160],
        ['c', 250],
        [UNATTRIBUTED, 240],
      ]),
    );
  });

  test('shares add up to 1000 and leave out owners that round to zero', () => {
    const snapshot = new ScreenSnapshot(VIEWPORT, [
      box('a', 0, 0, 100, 100),
      box('tiny', 0, 0, 1, 1),
    ]);
    expect(snapshot.computeShares()).toEqual(new Map([['a', 1000]]));
  });

  test('an empty screen has no shares', () => {
    const empty = {left: 0, top: 0, right: 0, bottom: 0};
    expect(new ScreenSnapshot(empty, []).computeShares()).toEqual(new Map());
  });
});

describe('ScreenSnapshot.compareWithPage', () => {
  // The left half belongs to 'a', the right half to 'b'.
  const snapshot = new ScreenSnapshot(
    {left: 0, top: 0, right: 100, bottom: 100},
    [
      {owner: 'a', bounds: {left: 0, top: 0, right: 50, bottom: 100}},
      {owner: 'b', bounds: {left: 50, top: 0, right: 100, bottom: 100}},
    ],
  );
  const elementFromPoint = document.elementFromPoint;
  const a = document.createElement('div');
  a.setAttribute('data-owner', 'a');
  const b = document.createElement('div');
  b.setAttribute('data-owner', 'b');
  const popup = document.createElement('div');
  popup.className = 'popup';

  afterEach(() => {
    document.elementFromPoint = elementFromPoint;
  });

  test('finds no disagreements when the page matches the snapshot', () => {
    document.elementFromPoint = (x: number) => (x < 50 ? a : b);
    const result = snapshot.compareWithPage(10, 2);
    expect(result.compared).toBe(100);
    expect(result.disagreements).toEqual([]);
  });

  test('reports each point where the page differs, with both owners', () => {
    // An unlabeled popup covers the bottom-right corner.
    document.elementFromPoint = (x: number, y: number) =>
      x > 70 && y > 70 ? popup : x < 50 ? a : b;
    const result = snapshot.compareWithPage(10, 2);
    expect(result.disagreements.length).toBe(9);
    expect(result.disagreements[0]).toEqual({
      x: 75,
      y: 75,
      pageOwner: UNATTRIBUTED,
      snapshotOwner: 'b',
      element: 'div.popup',
    });
  });

  test('skips points near a box edge', () => {
    document.elementFromPoint = () => popup;
    // With step 4, x = 50 is right on the edge between 'a' and 'b'.
    const result = snapshot.compareWithPage(4, 2);
    expect(result.disagreements.some((d) => d.x === 50)).toBe(false);
  });

  test('reports a disagreement when the owner matches but the feature differs', () => {
    const aWithFeature = document.createElement('div');
    aWithFeature.setAttribute('data-owner', 'a');
    aWithFeature.setAttribute('data-feature', 'cpu_chart');
    document.elementFromPoint = (x: number) => (x < 50 ? aWithFeature : b);

    const result = snapshot.compareWithPage(25, 2);
    expect(result.disagreements.length).toBeGreaterThan(0);
    expect(result.disagreements[0]).toMatchObject({
      pageOwner: 'a/cpu_chart',
      snapshotOwner: 'a',
    });
  });
});
