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
import {featureName} from '../../../base/feature_name';
import {
  TrackTree,
  type TrackTreeItem,
  type TrackTreeRowProps,
  type TrackTreeVirtualization,
} from './track_tree';

let container: HTMLElement;

beforeEach(() => {
  // Stub canvas 2D and matchMedia so VirtualOverlayCanvas can mount in jsdom.
  vi.spyOn(HTMLCanvasElement.prototype, 'getContext').mockReturnValue(
    {} as unknown as CanvasRenderingContext2D,
  );
  if (typeof window.matchMedia !== 'function') {
    Object.defineProperty(window, 'matchMedia', {
      configurable: true,
      value: () => ({
        matches: false,
        addEventListener: () => {},
        removeEventListener: () => {},
      }),
    });
  }
  container = document.createElement('div');
  document.body.appendChild(container);
});

afterEach(() => {
  m.render(container, null);
  container.remove();
  vi.restoreAllMocks();
});

function renderTree(
  tracks: ReadonlyArray<TrackTreeItem>,
  opts: {
    readonly virtualization?: TrackTreeVirtualization;
    readonly rowPropsById?: ReadonlyMap<string, TrackTreeRowProps>;
    readonly renderShell?: (item: TrackTreeItem) => m.Children;
    readonly scrollToTrackId?: string;
    readonly onScrolledToTrack?: (id: string) => void;
    readonly emptyState?: m.Children;
  } = {},
) {
  m.render(
    container,
    m(TrackTree, {
      tracks,
      virtualization: opts.virtualization ?? 'none',
      scrollToTrackId: opts.scrollToTrackId,
      onScrolledToTrack: opts.onScrolledToTrack,
      emptyState: opts.emptyState,
      getRowProps: opts.rowPropsById
        ? (item) => opts.rowPropsById!.get(item.id)
        : undefined,
      renderShell: opts.renderShell ?? ((item) => item.liteLabel ?? item.id),
    }),
  );
}

describe('TrackTree', () => {
  test('labels the header, not its children, with the owner', () => {
    renderTree(
      [
        {
          id: 'parent',
          liteLabel: 'Parent',
          collapsed: false,
          heightPx: 20,
          children: [{id: 'child', liteLabel: 'Child', heightPx: 20}],
        },
      ],
      {rowPropsById: new Map([['parent', {pluginId: 'com.example.Parent'}]])},
    );

    const parentHeader = container.querySelector('#parent > .pf-track__header');
    expect(parentHeader?.getAttribute('data-owner')).toBe('com.example.Parent');
    expect(container.querySelector('#child')?.closest('[data-owner]')).toBe(
      null,
    );
  });

  test('omits data-owner on lite tracks and sets it on non-lite tracks', () => {
    const tracks: ReadonlyArray<TrackTreeItem> = [
      {id: 't', liteLabel: 'T', heightPx: 20},
    ];
    const rowPropsById = new Map<string, TrackTreeRowProps>([
      ['t', {pluginId: 'com.example.A'}],
    ]);
    const header = () => container.querySelector('#t > .pf-track__header');

    // With virtualization='lite' and no layout rect yet, tracks render in lite mode.
    const renderShell = vi.fn((item: TrackTreeItem) => item.liteLabel ?? '');
    renderTree(tracks, {virtualization: 'lite', rowPropsById, renderShell});
    expect(header()?.hasAttribute('data-owner')).toBe(false);
    expect(renderShell).not.toHaveBeenCalled();

    renderTree(tracks, {virtualization: 'none', rowPropsById, renderShell});
    expect(header()?.getAttribute('data-owner')).toBe('com.example.A');
    expect(renderShell).toHaveBeenCalledTimes(1);
  });

  test('labels non-lite track headers with data-feature and omits it on lite or unowned tracks', () => {
    const feature = featureName('cpu_frequency');
    const render = (opts: {lite: boolean; pluginId?: string}) =>
      renderTree([{id: 't', liteLabel: 'T', heightPx: 20}], {
        virtualization: opts.lite ? 'lite' : 'none',
        rowPropsById: new Map([['t', {pluginId: opts.pluginId, feature}]]),
      });

    const header = () => container.querySelector('#t > .pf-track__header');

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

  test('positions tracks with --top and --subtree-height layout vars', () => {
    renderTree([
      {
        id: 'parent',
        liteLabel: 'Parent',
        heightPx: 20,
        children: [
          {id: 'c1', liteLabel: 'Child 1', heightPx: 30},
          {id: 'c2', liteLabel: 'Child 2', heightPx: 40},
        ],
      },
      {id: 'sibling', liteLabel: 'Sibling', heightPx: 25},
    ]);

    const parent = container.querySelector('#parent') as HTMLElement | null;
    expect(parent?.classList.contains('pf-track--positioned')).toBe(true);
    expect(parent?.style.getPropertyValue('--top')).toBe('0');
    expect(parent?.style.getPropertyValue('--subtree-height')).toBe('90');

    const c2 = container.querySelector('#c2') as HTMLElement | null;
    expect(c2?.style.getPropertyValue('--top')).toBe('30');
    expect(c2?.style.getPropertyValue('--subtree-height')).toBe('40');

    const sibling = container.querySelector('#sibling') as HTMLElement | null;
    expect(sibling?.style.getPropertyValue('--top')).toBe('90');
    expect(sibling?.style.getPropertyValue('--subtree-height')).toBe('25');
  });

  test('omits off-screen tracks from DOM in full virtualization mode while keeping total height', () => {
    const tracks: ReadonlyArray<TrackTreeItem> = [
      {id: 'a', liteLabel: 'A', heightPx: 20},
      {id: 'b', liteLabel: 'B', heightPx: 30},
      {id: 'c', liteLabel: 'C', heightPx: 50},
    ];
    const onScrolled = vi.fn();

    renderTree(tracks, {
      virtualization: 'full',
      emptyState: m('.empty-marker', 'Empty'),
    });

    // No empty state should be rendered when tracks exist, even if none are
    // currently mounted in the DOM.
    expect(container.querySelector('.empty-marker')).toBe(null);
    expect(container.querySelectorAll('.pf-track').length).toBe(0);

    const inner = container.querySelector(
      '.pf-track-tree__container',
    ) as HTMLElement | null;
    expect(inner?.style.getPropertyValue('--total-height')).toBe('100');

    // scrollToTrackId works even when the track is not mounted in the DOM.
    const scroller = container.querySelector('.pf-track-tree') as HTMLElement;
    Object.defineProperty(scroller, 'clientHeight', {
      configurable: true,
      value: 20,
    });
    renderTree(tracks, {
      virtualization: 'full',
      scrollToTrackId: 'c',
      onScrolledToTrack: onScrolled,
    });
    expect(onScrolled).toHaveBeenCalledWith('c');
    // top=50, height=50, viewport=20 -> 50 - (20 - 50)/2 = 65
    expect(scroller.scrollTop).toBe(65);
  });
});
