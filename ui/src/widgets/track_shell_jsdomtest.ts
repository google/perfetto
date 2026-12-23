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
import {featureName} from '../base/feature_name';
import {TrackShell} from './track_shell';

let container: HTMLElement;

beforeEach(() => {
  container = document.createElement('div');
  document.body.appendChild(container);
});

afterEach(() => {
  m.render(container, null);
  container.remove();
});

describe('TrackShell', () => {
  test('labels the header, not its children, with the owner', () => {
    m.render(
      container,
      m(
        TrackShell,
        {
          title: 'Parent',
          collapsed: false,
          heightPx: 20,
          pluginId: 'com.example.Parent',
        },
        m('.child-track'),
      ),
    );

    const header = container.querySelector('.pf-track__header');
    expect(header?.getAttribute('data-owner')).toBe('com.example.Parent');
    // Children may belong to other plugins, so they must not inherit the
    // parent's label.
    expect(
      container.querySelector('.child-track')?.closest('[data-owner]'),
    ).toBeNull();
  });

  test('omits data-owner on lite tracks and sets it on non-lite tracks', () => {
    const render = (lite: boolean) =>
      m.render(
        container,
        m(TrackShell, {
          title: 'T',
          collapsed: true,
          heightPx: 20,
          pluginId: 'com.example.A',
          lite,
        }),
      );

    render(true);
    const header = () => container.querySelector('.pf-track__header');
    expect(header()?.hasAttribute('data-owner')).toBe(false);

    render(false);
    expect(header()?.getAttribute('data-owner')).toBe('com.example.A');
  });

  test('labels non-lite track headers with data-feature and omits it on lite or unowned tracks', () => {
    const feature = featureName('cpu_frequency');
    const render = (opts: {lite: boolean; pluginId?: string}) =>
      m.render(
        container,
        m(TrackShell, {
          title: 'T',
          collapsed: true,
          heightPx: 20,
          pluginId: opts.pluginId,
          feature,
          lite: opts.lite,
        }),
      );

    const header = () => container.querySelector('.pf-track__header');

    render({lite: false, pluginId: 'com.example.A'});
    expect(header()?.getAttribute('data-owner')).toBe('com.example.A');
    expect(header()?.getAttribute('data-feature')).toBe('cpu_frequency');

    render({lite: true, pluginId: 'com.example.A'});
    expect(header()?.hasAttribute('data-owner')).toBe(false);
    expect(header()?.hasAttribute('data-feature')).toBe(false);

    render({lite: false, pluginId: undefined});
    expect(header()?.hasAttribute('data-owner')).toBe(false);
    expect(header()?.hasAttribute('data-feature')).toBe(false);
  });

  test('applies positioned class and layout vars only when topPx is provided', () => {
    m.render(
      container,
      m(TrackShell, {
        title: 'Normal flow',
        collapsed: true,
        heightPx: 24,
      }),
    );

    const track = container.querySelector('.pf-track') as HTMLElement | null;
    expect(track?.classList.contains('pf-track--positioned')).toBe(false);
    expect(track?.style.getPropertyValue('--top')).toBe('');
    expect(track?.style.getPropertyValue('--subtree-height')).toBe('');

    m.render(
      container,
      m(TrackShell, {
        title: 'Positioned',
        collapsed: false,
        heightPx: 18,
        topPx: 0,
        subtreeHeightPx: 90,
      }),
    );

    expect(track?.classList.contains('pf-track--positioned')).toBe(true);
    expect(track?.style.getPropertyValue('--top')).toBe('0');
    expect(track?.style.getPropertyValue('--subtree-height')).toBe('90');
  });
});
