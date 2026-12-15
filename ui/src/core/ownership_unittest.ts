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
import {featureName} from '../base/feature_name';
import {withOwner} from '../base/owner_attribute';
import {FeatureArea} from '../widgets/feature_area';
import {Portal} from '../widgets/portal';
import {
  attributionKey,
  carryOwner,
  findAttributionForElement,
  findAttributionForEventTarget,
  formatAttribution,
  getOwner,
  parseAttributionKey,
  setOwner,
  UNATTRIBUTED,
} from './ownership';

describe('setOwner / getOwner', () => {
  test('plain object', () => {
    const obj = {uri: 'a'};
    setOwner(obj, 'com.example.A');
    expect(getOwner(obj)).toBe('com.example.A');
  });

  test('unmarked object has no owner', () => {
    expect(getOwner({})).toBeUndefined();
  });

  test('first owner wins', () => {
    const obj = {};
    setOwner(obj, 'com.example.A');
    setOwner(obj, 'com.example.B');
    expect(getOwner(obj)).toBe('com.example.A');
  });

  test('frozen, sealed and non-extensible objects are skipped', () => {
    const frozen = Object.freeze({});
    const sealed = Object.seal({});
    const locked = Object.preventExtensions({});
    expect(() => setOwner(frozen, 'com.example.A')).not.toThrow();
    expect(() => setOwner(sealed, 'com.example.A')).not.toThrow();
    expect(() => setOwner(locked, 'com.example.A')).not.toThrow();
    expect(getOwner(frozen)).toBeUndefined();
    expect(getOwner(sealed)).toBeUndefined();
    expect(getOwner(locked)).toBeUndefined();
  });

  test('class instance keeps its methods and gets an owner', () => {
    class MyTab {
      private readonly title = 'Mine';
      getTitle() {
        return this.title;
      }
    }
    const tab = new MyTab();
    setOwner(tab, 'com.example.A');
    expect(getOwner(tab)).toBe('com.example.A');
    expect(tab.getTitle()).toBe('Mine');
    expect(tab).toBeInstanceOf(MyTab);
  });

  test('owner survives object spread', () => {
    const item = {text: 'Item'};
    setOwner(item, 'com.example.A');
    const copy = {...item, id: 'sidebar_1'};
    expect(getOwner(copy)).toBe('com.example.A');
  });

  test('owner is not visible to string-keyed iteration or JSON', () => {
    const obj = {a: 1};
    setOwner(obj, 'com.example.A');
    expect(Object.keys(obj)).toEqual(['a']);
    expect(JSON.stringify(obj)).toBe('{"a":1}');
  });
});

describe('carryOwner', () => {
  test('copies the owner to a rebuilt object', () => {
    const original = {id: 'x'};
    setOwner(original, 'com.example.A');
    const rebuilt = carryOwner(original, {id: 'x', render: () => undefined});
    expect(getOwner(rebuilt)).toBe('com.example.A');
  });

  test('does nothing when the source has no owner', () => {
    expect(getOwner(carryOwner({}, {}))).toBeUndefined();
  });

  test('keeps an owner already set on the target', () => {
    const original = {};
    setOwner(original, 'com.example.A');
    const target = {};
    setOwner(target, 'com.example.B');
    expect(getOwner(carryOwner(original, target))).toBe('com.example.B');
  });
});

describe('findAttributionForElement', () => {
  let container: HTMLElement;

  beforeEach(() => {
    container = document.createElement('div');
    document.body.appendChild(container);
  });

  afterEach(() => {
    m.render(container, null);
    container.remove();
  });

  function ownerOf(selector: string): string {
    return findAttributionForElement(document.querySelector(selector)).owner;
  }

  test('an element without a label is unattributed', () => {
    m.render(container, m('.target'));
    expect(ownerOf('.target')).toBe(UNATTRIBUTED);
  });

  test('no element is unattributed', () => {
    expect(findAttributionForElement(null).owner).toBe(UNATTRIBUTED);
  });

  test('an element gets its own label', () => {
    m.render(container, m('.target', {'data-owner': 'com.example.A'}));
    expect(ownerOf('.target')).toBe('com.example.A');
  });

  test('the innermost label wins', () => {
    m.render(
      container,
      m(
        '',
        {'data-owner': 'com.example.Outer'},
        m('', {'data-owner': 'com.example.Inner'}, m('.target')),
      ),
    );
    expect(ownerOf('.target')).toBe('com.example.Inner');
  });

  test('finds a label on a withOwner() wrapper', () => {
    m.render(container, withOwner('com.example.A', m('.target')));
    expect(ownerOf('.target')).toBe('com.example.A');
  });

  test('content moved by a portal gets the label it was opened from', () => {
    m.render(
      container,
      m('', {'data-owner': 'com.example.A'}, m(Portal, m('.target'))),
    );
    expect(ownerOf('.target')).toBe('com.example.A');
  });

  test('finds a feature inside an owner and on the same element as the owner', () => {
    const f = featureName('estimates_tab');
    m.render(
      container,
      m(
        '',
        {'data-owner': 'com.example.A'},
        m(FeatureArea, {name: f}, m('.inside')),
      ),
    );
    expect(
      findAttributionForElement(document.querySelector('.inside')),
    ).toEqual({
      owner: 'com.example.A',
      feature: f,
    });

    m.render(container, withOwner('com.example.A', m('.same'), f));
    expect(findAttributionForElement(document.querySelector('.same'))).toEqual({
      owner: 'com.example.A',
      feature: f,
    });
  });

  test('the innermost feature label wins within an owner', () => {
    const outer = featureName('estimates_tab');
    const inner = featureName('estimates_tab/cpu_chart');
    m.render(
      container,
      m(
        '',
        {'data-owner': 'com.example.A'},
        m(
          FeatureArea,
          {name: outer},
          m(FeatureArea, {name: inner}, m('.target')),
        ),
      ),
    );
    expect(
      findAttributionForElement(document.querySelector('.target')),
    ).toEqual({
      owner: 'com.example.A',
      feature: inner,
    });
  });

  test('a nested owner does not inherit a feature from an outer owner', () => {
    const outerFeature = featureName('outer_feature');
    m.render(
      container,
      m(
        '',
        {'data-owner': 'com.example.Outer'},
        m(
          FeatureArea,
          {name: outerFeature},
          m('', {'data-owner': 'com.example.Inner'}, m('.target')),
        ),
      ),
    );
    expect(
      findAttributionForElement(document.querySelector('.target')),
    ).toEqual({
      owner: 'com.example.Inner',
    });
  });

  test('a feature label without an enclosing owner is unattributed', () => {
    m.render(
      container,
      m(FeatureArea, {name: featureName('orphan')}, m('.target')),
    );
    expect(
      findAttributionForElement(document.querySelector('.target')),
    ).toEqual({
      owner: UNATTRIBUTED,
    });
  });

  test('content moved by a portal gets both owner and feature', () => {
    const f = featureName('popup_menu');
    m.render(
      container,
      m(
        '',
        {'data-owner': 'com.example.A'},
        m(FeatureArea, {name: f}, m(Portal, m('.target'))),
      ),
    );
    expect(
      findAttributionForElement(document.querySelector('.target')),
    ).toEqual({
      owner: 'com.example.A',
      feature: f,
    });
  });

  test('nested portals inherit owner and feature through multiple hops', () => {
    const f = featureName('nested_menu');
    m.render(
      container,
      m(
        '',
        {'data-owner': 'com.example.A'},
        m(
          FeatureArea,
          {name: f},
          m(Portal, m('.outer', m(Portal, m('.inner')))),
        ),
      ),
    );
    expect(findAttributionForElement(document.querySelector('.inner'))).toEqual(
      {
        owner: 'com.example.A',
        feature: f,
      },
    );
  });

  test('portal respects owner boundaries for features', () => {
    const outerFeature = featureName('outer_feature');
    m.render(
      container,
      m(
        '',
        {'data-owner': 'com.example.Outer'},
        m(
          FeatureArea,
          {name: outerFeature},
          m('', {'data-owner': 'com.example.Inner'}, m(Portal, m('.target'))),
        ),
      ),
    );
    expect(
      findAttributionForElement(document.querySelector('.target')),
    ).toEqual({
      owner: 'com.example.Inner',
    });

    m.render(
      container,
      m(
        '',
        {'data-owner': 'com.example.Outer'},
        m(
          FeatureArea,
          {name: outerFeature},
          m(Portal, m('', {'data-owner': 'com.example.Inner'}, m('.target'))),
        ),
      ),
    );
    expect(
      findAttributionForElement(document.querySelector('.target')),
    ).toEqual({
      owner: 'com.example.Inner',
    });
  });

  test('reflects ancestor owner and feature changes without portal re-render', () => {
    const f1 = featureName('tab_one');
    const f2 = featureName('tab_two');
    m.render(
      container,
      m(
        '.owner-host',
        {'data-owner': 'com.example.A'},
        m('.feature-host', {'data-feature': f1}, m(Portal, m('.target'))),
      ),
    );
    const ownerHost = container.querySelector('.owner-host')!;
    const featureHost = container.querySelector('.feature-host')!;
    const target = document.querySelector('.target');

    expect(findAttributionForElement(target)).toEqual({
      owner: 'com.example.A',
      feature: f1,
    });

    // Mutate ancestor attributes directly without re-rendering the Portal.
    ownerHost.setAttribute('data-owner', 'com.example.B');
    featureHost.setAttribute('data-feature', f2);
    expect(findAttributionForElement(target)).toEqual({
      owner: 'com.example.B',
      feature: f2,
    });

    featureHost.removeAttribute('data-feature');
    expect(findAttributionForElement(target)).toEqual({
      owner: 'com.example.B',
    });

    ownerHost.removeAttribute('data-owner');
    expect(findAttributionForElement(target)).toEqual({
      owner: UNATTRIBUTED,
    });
  });
});

describe('attributionKey / parseAttributionKey / formatAttribution', () => {
  test('round-trips an owner without a feature', () => {
    const attr = {owner: 'com.example.A'};
    const key = attributionKey(attr);
    expect(key).toBe('com.example.A');
    expect(parseAttributionKey(key)).toEqual(attr);
    expect(formatAttribution(attr)).toBe('com.example.A');
  });

  test('round-trips an owner with a slashed feature path', () => {
    const attr = {
      owner: 'com.example.A',
      feature: featureName('estimates_tab/cpu_chart'),
    };
    const key = attributionKey(attr);
    expect(parseAttributionKey(key)).toEqual(attr);
    expect(formatAttribution(attr)).toBe(
      'com.example.A/estimates_tab/cpu_chart',
    );
  });
});

describe('findAttributionForEventTarget', () => {
  test('resolves an Element, a Text node inside it, and non-Node targets', () => {
    const el = document.createElement('div');
    el.setAttribute('data-owner', 'com.example.A');
    const text = document.createTextNode('hello');
    el.appendChild(text);

    expect(findAttributionForEventTarget(el).owner).toBe('com.example.A');
    expect(findAttributionForEventTarget(text).owner).toBe('com.example.A');
    expect(findAttributionForEventTarget(window).owner).toBe(UNATTRIBUTED);
    expect(findAttributionForEventTarget(null).owner).toBe(UNATTRIBUTED);
  });
});
