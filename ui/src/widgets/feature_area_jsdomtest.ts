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
import {afterEach, beforeEach, describe, expect, test} from 'vitest';
import {FEATURE_ATTRIBUTE, featureName} from '../base/feature_name';
import {FeatureArea} from './feature_area';

let container: HTMLElement;

beforeEach(() => {
  container = document.createElement('div');
  document.body.appendChild(container);
});

afterEach(() => {
  m.render(container, null);
  container.remove();
});

describe('FeatureArea', () => {
  test('wraps children in a display: contents element carrying data-feature', () => {
    m.render(
      container,
      m(
        FeatureArea,
        {name: featureName('estimates_tab/cpu_chart')},
        m('.first'),
        m('.second'),
      ),
    );
    const first = container.querySelector('.first');
    const second = container.querySelector('.second');
    const wrapper = first?.parentElement;
    expect(wrapper).toBe(second?.parentElement);
    expect(wrapper?.getAttribute(FEATURE_ATTRIBUTE)).toBe(
      'estimates_tab/cpu_chart',
    );
    expect(wrapper?.style.display).toBe('contents');
  });

  test('nests cleanly so the innermost feature label is nearest', () => {
    m.render(
      container,
      m(
        FeatureArea,
        {name: featureName('estimates_tab')},
        m('.outer-only'),
        m(
          FeatureArea,
          {name: featureName('estimates_tab/cpu_chart')},
          m('.inner'),
        ),
      ),
    );
    expect(
      container
        .querySelector('.outer-only')
        ?.closest(`[${FEATURE_ATTRIBUTE}]`)
        ?.getAttribute(FEATURE_ATTRIBUTE),
    ).toBe('estimates_tab');
    expect(
      container
        .querySelector('.inner')
        ?.closest(`[${FEATURE_ATTRIBUTE}]`)
        ?.getAttribute(FEATURE_ATTRIBUTE),
    ).toBe('estimates_tab/cpu_chart');
  });

  test('updates data-feature when name changes', () => {
    m.render(
      container,
      m(FeatureArea, {name: featureName('tab_a')}, m('.child')),
    );
    expect(
      container
        .querySelector('.child')
        ?.parentElement?.getAttribute(FEATURE_ATTRIBUTE),
    ).toBe('tab_a');

    m.render(
      container,
      m(FeatureArea, {name: featureName('tab_b')}, m('.child')),
    );
    expect(
      container
        .querySelector('.child')
        ?.parentElement?.getAttribute(FEATURE_ATTRIBUTE),
    ).toBe('tab_b');
  });
});
