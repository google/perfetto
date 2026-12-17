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

import {z} from 'zod';
import {featureName} from '../base/feature_name';
import {Time} from '../base/time';
import type {
  AreaSelectionTab,
  ContentWithLoadingFlag,
  TrackEventDetailsPanelProvider,
} from '../public/selection';
import {defineTrackComponent, defineTrackRendererId} from '../public/track';
import {TrackNode} from '../public/workspace';
import {createFakeTraceImpl} from './fake_trace_impl';
import {getOwner, setOwner} from './ownership';

const PLUGIN = 'com.example.Owner';
const CONTENT: ContentWithLoadingFlag = {isLoading: false, content: 'x'};

describe('SelectionManagerImpl ownership', () => {
  test('area selection tab adapter carries the owner', () => {
    const {selection} = createFakeTraceImpl();
    const tab: AreaSelectionTab = {
      id: 'area',
      name: 'Area',
      feature: featureName('area_summary'),
      render: () => CONTENT,
    };
    setOwner(tab, PLUGIN);
    selection.registerAreaSelectionTab(tab);
    const stored = selection.selectionTabs.at(-1)!;
    expect(stored).not.toBe(tab);
    expect(getOwner(stored)).toBe(PLUGIN);
    expect(stored.feature).toBe('area_summary');
  });

  test('track event details panel provider preserves the owner', () => {
    const {selection} = createFakeTraceImpl();
    const provider: TrackEventDetailsPanelProvider = {
      id: 'track_event',
      name: 'Track event',
      feature: featureName('event_details'),
      create: () => ({render: () => 'x'}),
    };
    setOwner(provider, PLUGIN);
    selection.registerTrackEventDetailsPanel(provider);
    const stored = selection.trackEventDetailsPanelProviders.at(-1)!;
    expect(stored).toBe(provider);
    expect(getOwner(stored)).toBe(PLUGIN);
    expect(stored.feature).toBe('event_details');
  });

  test('adapter leaves an unowned tab unowned', () => {
    const {selection} = createFakeTraceImpl();
    selection.registerAreaSelectionTab({
      id: 'area',
      name: 'Area',
      render: () => CONTENT,
    });
    expect(getOwner(selection.selectionTabs.at(-1)!)).toBeUndefined();
  });
});

describe('SelectionManagerImpl track event details panels', () => {
  const TEST_RENDERER = defineTrackRendererId('test.Track', z.object({}));

  function setupTrack(trace: ReturnType<typeof createFakeTraceImpl>) {
    trace.tracks.registerTrackRenderer(
      defineTrackComponent({
        id: TEST_RENDERER.id,
        schema: TEST_RENDERER.schema,
        createInstance: () => ({render: () => {}}),
        resolveEventBounds: async () => ({
          ts: Time.fromRaw(100n),
          dur: 50n,
        }),
      }),
    );
    const node = new TrackNode({
      uri: 'test.track',
      name: 'Test Track',
      renderer: TEST_RENDERER.bind({}),
    });
    trace.defaultWorkspace.addChildLast(node);
    return node;
  }

  test('orders matching details panels by descending priority and skips non-matching', async () => {
    const trace = createFakeTraceImpl();
    setupTrack(trace);

    const low: TrackEventDetailsPanelProvider = {
      id: 'low',
      name: 'Low',
      priority: 0,
      create: () => ({render: () => 'low'}),
    };
    const high: TrackEventDetailsPanelProvider = {
      id: 'high',
      name: 'High',
      priority: 10,
      feature: featureName('high_feature'),
      create: () => ({render: () => 'high'}),
    };
    setOwner(high, PLUGIN);
    const skipped: TrackEventDetailsPanelProvider = {
      id: 'skipped',
      name: 'Skipped',
      priority: 20,
      create: () => undefined,
    };

    trace.selection.registerTrackEventDetailsPanel(low);
    const dispHigh = trace.selection.registerTrackEventDetailsPanel(high);
    trace.selection.registerTrackEventDetailsPanel(skipped);

    await trace.selection.selectTrackEvent('test.track', 1);
    const panels = trace.selection.getDetailsPanelsForSelection();
    expect(panels.map((p) => p.id)).toEqual(['high', 'low']);
    expect(panels[0]!.owner).toBe(PLUGIN);
    expect(panels[0]!.feature).toBe('high_feature');
    expect(panels[0]!.render()).toBe('high');
    expect(panels[1]!.render()).toBe('low');

    dispHigh[Symbol.dispose]();
    await trace.selection.selectTrackEvent('test.track', 2);
    expect(
      trace.selection.getDetailsPanelsForSelection().map((p) => p.id),
    ).toEqual(['low']);
  });

  test('loads async details panels and clears isLoading', async () => {
    const trace = createFakeTraceImpl();
    setupTrack(trace);

    let loadedEventId: number | undefined;
    trace.selection.registerTrackEventDetailsPanel({
      id: 'async',
      name: 'Async',
      create: () => ({
        async load(sel) {
          loadedEventId = sel.eventId;
        },
        render: () => 'loaded',
      }),
    });

    await trace.selection.selectTrackEvent('test.track', 42);
    await vi.waitFor(() => {
      const panels = trace.selection.getDetailsPanelsForSelection();
      expect(panels).toHaveLength(1);
      expect(panels[0]!.isLoading).toBe(false);
    });
    expect(loadedEventId).toBe(42);
  });
});
