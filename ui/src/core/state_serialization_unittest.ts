// Copyright (C) 2024 The Android Open Source Project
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
import {ensureExists} from '../base/assert';
import {Time} from '../base/time';
import {
  DEBUG_COUNTER_TRACK_RENDERER,
  DEBUG_SLICE_TRACK_RENDERER,
  deserializeSqlValue,
  serializeSqlValue,
} from '../components/tracks/debug_tracks';
import type {TrackEventDetailsPanel} from '../public/details_panel';
import {
  defineTrackComponent,
  defineTrackRendererId,
  PROCESS_FACET,
  THREAD_FACET,
} from '../public/track';
import {TrackNode} from '../public/workspace';
import {createFakeTraceImpl} from './fake_trace_impl';
import {
  deserializeAppStatePhase1,
  deserializeAppStatePhase2,
  deserializeTrackNode,
  JsonSerialize,
  parseAppState,
  serializeAppState,
  serializeTrackNode,
} from './state_serialization';

vi.hoisted(() => {
  const store = new Map<string, string>();
  const mockStorage = {
    getItem: (k: string) => store.get(k) ?? null,
    setItem: (k: string, v: string) => store.set(k, v),
    removeItem: (k: string) => store.delete(k),
    clear: () => store.clear(),
    key: (i: number) => Array.from(store.keys())[i] ?? null,
    length: 0,
  };
  Object.defineProperty(globalThis, 'localStorage', {
    value: mockStorage,
    configurable: true,
    writable: true,
  });
});

const MOCK_TRACK_RENDERER = defineTrackRendererId(
  'test.MockTrack',
  z.object({}),
);

const DETAILS_PANEL_TRACK_RENDERER = defineTrackRendererId(
  'test.DetailsPanelTrack',
  z.object({}),
);

function registerMockTrack(
  trace: ReturnType<typeof createFakeTraceImpl>,
  name: string,
): TrackNode {
  if (trace.tracks.getTrackRenderer(MOCK_TRACK_RENDERER.id) === undefined) {
    trace.tracks.registerTrackRenderer(
      defineTrackComponent({
        id: MOCK_TRACK_RENDERER.id,
        schema: MOCK_TRACK_RENDERER.schema,
        createInstance: () => ({render: () => {}}),
        async resolveEventBounds(eventId: number) {
          if (eventId === 123) {
            return {
              ts: Time.fromRaw(1000n),
              dur: 500n,
            };
          }
          return undefined;
        },
      }),
    );
  }
  const node = new TrackNode({
    name,
    renderer: MOCK_TRACK_RENDERER.bind({}),
  });
  trace.defaultWorkspace.addChildLast(node);
  return node;
}

// Registers a track whose renderer provides a details panel that supports
// permalink serialization. The most recently created panel is exposed via
// getPanel() so tests can inspect/mutate its serialized state.
function registerDetailsPanelTrack(
  trace: ReturnType<typeof createFakeTraceImpl>,
  name: string,
  withDetailsPanel = true,
): {
  node: TrackNode;
  getPanel: () => TrackEventDetailsPanel | undefined;
} {
  let latestPanel: TrackEventDetailsPanel | undefined;
  trace.tracks.registerTrackRenderer(
    defineTrackComponent({
      id: DETAILS_PANEL_TRACK_RENDERER.id,
      schema: DETAILS_PANEL_TRACK_RENDERER.schema,
      createInstance: () => ({render: () => {}}),
      async resolveEventBounds(eventId: number) {
        if (eventId === 123) {
          return {
            ts: Time.fromRaw(1000n),
            dur: 500n,
          };
        }
        return undefined;
      },
    }),
  );
  if (withDetailsPanel) {
    trace.selection.registerTrackEventDetailsPanel({
      id: 'test.DetailsPanel',
      name: 'Details',
      create(_sel, node) {
        if (
          node.getRendererParams(DETAILS_PANEL_TRACK_RENDERER) === undefined
        ) {
          return undefined;
        }
        const panel: TrackEventDetailsPanel = {
          render: () => null,
          serialization: {
            schema: z.object({tab: z.string()}),
            state: {tab: 'cpu'},
          },
        };
        latestPanel = panel;
        return panel;
      },
    });
  }
  const node = new TrackNode({
    name,
    renderer: DETAILS_PANEL_TRACK_RENDERER.bind({}),
  });
  trace.defaultWorkspace.addChildLast(node);
  return {
    node,
    getPanel: () => latestPanel,
  };
}

describe('state serialization', () => {
  test('restores track event selection', async () => {
    const trace1 = createFakeTraceImpl({allowQueries: true});
    const node1 = registerMockTrack(trace1, 'test_track');

    await trace1.selection.selectTrackEvent(node1.key, 123);
    expect(trace1.selection.selection).toEqual({
      kind: 'track_event',
      trackUri: node1.key,
      eventId: 123,
      ts: Time.fromRaw(1000n),
      dur: 500n,
    });

    const serialized = serializeAppState(trace1);
    const json = JsonSerialize(serialized);
    const parsed = JSON.parse(json);
    const parseResult = parseAppState(parsed);
    expect(parseResult.ok).toBe(true);
    if (!parseResult.ok) return;

    const trace2 = createFakeTraceImpl({allowQueries: true});
    registerMockTrack(trace2, 'other_track');

    deserializeAppStatePhase1(parseResult.value, trace2);
    deserializeAppStatePhase2(parseResult.value, trace2);

    await vi.waitFor(() => {
      expect(trace2.selection.selection).toEqual({
        kind: 'track_event',
        trackUri: node1.key,
        eventId: 123,
        ts: Time.fromRaw(1000n),
        dur: 500n,
      });
    });
  });

  test('restores details panel state', async () => {
    const trace1 = createFakeTraceImpl({allowQueries: true});
    const {node: node1, getPanel} = registerDetailsPanelTrack(
      trace1,
      'test_track',
    );

    await trace1.selection.selectTrackEvent(node1.key, 123);
    // Simulate the user switching the details panel to a non-default tab.
    getPanel()!.serialization!.state = {tab: 'mem'};

    const serialized = serializeAppState(trace1);
    const json = JsonSerialize(serialized);
    const parsed = JSON.parse(json);
    const parseResult = parseAppState(parsed);
    expect(parseResult.ok).toBe(true);
    if (!parseResult.ok) return;
    // The details panel state must be captured in the serialized selection.
    expect(parseResult.value.selection[0]).toMatchObject({
      kind: 'TRACK_EVENT',
      detailsPanel: {tab: 'mem'},
    });

    const trace2 = createFakeTraceImpl({allowQueries: true});
    registerDetailsPanelTrack(trace2, 'test_track');

    deserializeAppStatePhase1(parseResult.value, trace2);
    deserializeAppStatePhase2(parseResult.value, trace2);

    await vi.waitFor(() => {
      expect(
        trace2.selection.getDetailsPanelsForSelection()[0]?.serializatonState(),
      ).toEqual({tab: 'mem'});
    });
  });

  test('survives when the details panel is not present on restore', async () => {
    const trace1 = createFakeTraceImpl({allowQueries: true});
    const {node: node1, getPanel} = registerDetailsPanelTrack(
      trace1,
      'test_track',
    );

    await trace1.selection.selectTrackEvent(node1.key, 123);
    getPanel()!.serialization!.state = {tab: 'mem'};

    const serialized = serializeAppState(trace1);
    const json = JsonSerialize(serialized);
    const parsed = JSON.parse(json);
    const parseResult = parseAppState(parsed);
    expect(parseResult.ok).toBe(true);
    if (!parseResult.ok) return;
    expect(parseResult.value.selection[0]).toMatchObject({
      kind: 'TRACK_EVENT',
      detailsPanel: {tab: 'mem'},
    });

    // The receiving trace has the track renderer registered WITHOUT a details panel.
    const trace2 = createFakeTraceImpl({allowQueries: true});
    registerDetailsPanelTrack(trace2, 'test_track', false);

    deserializeAppStatePhase1(parseResult.value, trace2);
    deserializeAppStatePhase2(parseResult.value, trace2);

    // The selection is still restored; there is simply no details panel.
    await vi.waitFor(() => {
      expect(trace2.selection.selection).toEqual({
        kind: 'track_event',
        trackUri: node1.key,
        eventId: 123,
        ts: Time.fromRaw(1000n),
        dur: 500n,
      });
    });
    expect(trace2.selection.getDetailsPanelsForSelection()).toEqual([]);
  });

  test('serialize and deserialize TrackNode', () => {
    const root = new TrackNode({
      name: 'Group A',
      collapsed: false,
      isSummary: true,
      subtitle: 'example.com',
      chips: ['debuggable'],
    });
    const child = new TrackNode({
      name: 'Track 1',
      collapsed: true,
      removable: true,
      renderer: MOCK_TRACK_RENDERER.bind({}),
    });
    root.addChildLast(child);

    const serialized = serializeTrackNode(root);
    expect(serialized.name).toBe('Group A');
    expect(serialized.collapsed).toBe(false);
    expect(serialized.isSummary).toBe(true);
    expect(serialized.subtitle).toBe('example.com');
    expect(serialized.chips).toEqual(['debuggable']);
    expect(serialized.children).toHaveLength(1);
    expect(serialized.children![0]!.id).toBe(child.id);
    expect(serialized.children![0]!.name).toBe('Track 1');
    expect(serialized.children![0]!.renderer).toEqual({
      id: MOCK_TRACK_RENDERER.id,
      params: {},
    });

    const deserialized = deserializeTrackNode(serialized);
    expect(deserialized.name).toBe('Group A');
    expect(deserialized.collapsed).toBe(false);
    expect(deserialized.isSummary).toBe(true);
    expect(deserialized.subtitle).toBe('example.com');
    expect(deserialized.chips).toEqual(['debuggable']);
    expect(deserialized.children).toHaveLength(1);
    expect(deserialized.children[0]!.id).toBe(child.id);
    expect(deserialized.children[0]!.name).toBe('Track 1');
    expect(deserialized.children[0]!.removable).toBe(true);
    expect(
      deserialized.children[0]!.getRendererParams(MOCK_TRACK_RENDERER),
    ).toEqual({});
  });

  test('serialize and deserialize default and non-default workspaces', () => {
    const trace = createFakeTraceImpl();

    const defaultGroup = new TrackNode({
      name: 'Process Group',
      collapsed: false,
    });
    const defaultTrack = new TrackNode({
      name: 'Default Track',
      renderer: MOCK_TRACK_RENDERER.bind({}),
      facets: [PROCESS_FACET.bind({upid: 7})],
    });
    defaultGroup.addChildLast(defaultTrack);
    trace.defaultWorkspace.tracks.addChildLast(defaultGroup);
    defaultTrack.pin();

    const customWs = trace.workspaces.createEmptyWorkspace('Custom Workspace');
    customWs.userEditable = false;

    const track = new TrackNode({
      name: 'Custom Track',
      renderer: MOCK_TRACK_RENDERER.bind({}),
    });
    customWs.tracks.addChildLast(track);

    const pinnedTrack = new TrackNode({
      name: 'Pinned Track',
      renderer: MOCK_TRACK_RENDERER.bind({}),
    });
    customWs.pinnedTracksNode.addChildLast(pinnedTrack);

    const serialized = serializeAppState(trace);
    expect(serialized.workspaces).toHaveLength(2);

    const sDefaultWs = serialized.workspaces!.find(
      (w) => w.id === trace.defaultWorkspace.id,
    );
    expect(sDefaultWs).toBeDefined();
    expect(sDefaultWs!.tracks).toHaveLength(1);
    expect(sDefaultWs!.tracks[0]!.name).toBe('Process Group');
    expect(sDefaultWs!.tracks[0]!.children).toHaveLength(1);
    expect(sDefaultWs!.tracks[0]!.children![0]!.id).toBe(defaultTrack.id);
    expect(sDefaultWs!.pinnedTracks).toHaveLength(1);
    expect(sDefaultWs!.pinnedTracks[0]!.pinnedSourceId).toBe(defaultTrack.id);

    const sCustomWs = serialized.workspaces!.find(
      (w) => w.title === 'Custom Workspace',
    );
    expect(sCustomWs).toBeDefined();
    expect(sCustomWs!.userEditable).toBe(false);
    expect(sCustomWs!.tracks).toHaveLength(1);
    expect(sCustomWs!.tracks[0]!.id).toBe(track.id);
    expect(sCustomWs!.tracks[0]!.name).toBe('Custom Track');
    expect(sCustomWs!.pinnedTracks).toHaveLength(1);
    expect(sCustomWs!.pinnedTracks[0]!.id).toBe(pinnedTrack.id);

    const targetTrace = createFakeTraceImpl();
    // Pre-populate targetTrace.defaultWorkspace to verify it gets replaced
    targetTrace.defaultWorkspace.addChildLast(
      new TrackNode({name: 'Stale Track'}),
    );
    deserializeAppStatePhase2(serialized, targetTrace);

    expect(targetTrace.defaultWorkspace.tracks.children).toHaveLength(1);
    const restoredGroup = ensureExists(
      targetTrace.defaultWorkspace.tracks.children[0],
    );
    expect(restoredGroup.name).toBe('Process Group');
    expect(restoredGroup.collapsed).toBe(false);
    const restoredDefaultTrack = ensureExists(restoredGroup.children[0]);
    expect(restoredDefaultTrack.id).toBe(defaultTrack.id);
    expect(restoredDefaultTrack.getFacet(PROCESS_FACET)).toEqual({upid: 7});
    expect(restoredDefaultTrack.isPinned).toBe(true);
    expect(targetTrace.defaultWorkspace.pinnedTracks).toHaveLength(1);
    expect(targetTrace.defaultWorkspace.pinnedTracks[0]!.pinnedSourceId).toBe(
      defaultTrack.id,
    );

    const workspaces = targetTrace.workspaces.all;
    const restoredWs = workspaces.find((w) => w.title === 'Custom Workspace');
    expect(restoredWs).toBeDefined();
    expect(restoredWs!.userEditable).toBe(false);
    expect(restoredWs!.tracks.children).toHaveLength(1);
    expect(restoredWs!.tracks.children[0]!.id).toBe(track.id);
    expect(restoredWs!.tracks.children[0]!.name).toBe('Custom Track');
    expect(restoredWs!.pinnedTracks).toHaveLength(1);
    expect(restoredWs!.pinnedTracks[0]!.id).toBe(pinnedTrack.id);
    expect(restoredWs!.pinnedTracks[0]!.name).toBe('Pinned Track');
  });

  test('serialize and deserialize current workspace', () => {
    const trace = createFakeTraceImpl();

    const customWs = trace.workspaces.createEmptyWorkspace('Active Workspace');
    trace.workspaces.switchWorkspace(customWs);

    const serialized = serializeAppState(trace);
    expect(serialized.currentWorkspace).toBe(customWs.id);

    const targetTrace = createFakeTraceImpl();
    deserializeAppStatePhase2(serialized, targetTrace);

    expect(targetTrace.workspaces.currentWorkspace.title).toBe(
      'Active Workspace',
    );
    expect(targetTrace.workspaces.currentWorkspace.id).toBe(customWs.id);
  });

  test('serialize and deserialize default workspace as current workspace', () => {
    const trace = createFakeTraceImpl();

    const serialized = serializeAppState(trace);
    expect(serialized.currentWorkspace).toBe(trace.defaultWorkspace.id);

    const targetTrace = createFakeTraceImpl();
    const otherWs =
      targetTrace.workspaces.createEmptyWorkspace('Other Workspace');
    targetTrace.workspaces.switchWorkspace(otherWs);

    deserializeAppStatePhase2(serialized, targetTrace);

    expect(targetTrace.workspaces.currentWorkspace).toBe(
      targetTrace.defaultWorkspace,
    );
    expect(targetTrace.workspaces.currentWorkspace.id).toBe(
      serialized.currentWorkspace,
    );
  });

  test('replaces non-default workspaces when loading multiple times', () => {
    const trace = createFakeTraceImpl();

    const customWs = trace.workspaces.createEmptyWorkspace(
      'Plugin Workspace',
      'stable-plugin-id-1234',
    );
    customWs.tracks.addChildLast(
      new TrackNode({name: 'Track A', renderer: MOCK_TRACK_RENDERER.bind({})}),
    );

    const serialized = serializeAppState(trace);
    const sCustom = serialized.workspaces!.find(
      (w) => w.id === 'stable-plugin-id-1234',
    );
    expect(sCustom).toBeDefined();

    const targetTrace = createFakeTraceImpl();
    deserializeAppStatePhase2(serialized, targetTrace);
    deserializeAppStatePhase2(serialized, targetTrace);

    const nonDefaultWorkspaces = targetTrace.workspaces.all.filter(
      (w) => w !== targetTrace.defaultWorkspace,
    );
    expect(nonDefaultWorkspaces).toHaveLength(1);
    expect(nonDefaultWorkspaces[0]!.id).toBe('stable-plugin-id-1234');
    expect(nonDefaultWorkspaces[0]!.title).toBe('Plugin Workspace');
    expect(nonDefaultWorkspaces[0]!.tracks.children).toHaveLength(1);
  });

  test('legacy state without workspaces preserves existing non-default workspaces', () => {
    const targetTrace = createFakeTraceImpl();
    targetTrace.workspaces.createEmptyWorkspace('Plugin Workspace');

    const legacyState = parseAppState({version: 1});
    expect(legacyState.ok).toBe(true);
    if (!legacyState.ok) return;
    expect(legacyState.value.workspaces).toBeUndefined();

    deserializeAppStatePhase2(legacyState.value, targetTrace);

    const nonDefaultWorkspaces = targetTrace.workspaces.all.filter(
      (w) => w !== targetTrace.defaultWorkspace,
    );
    expect(nonDefaultWorkspaces).toHaveLength(1);
    expect(nonDefaultWorkspaces[0]!.title).toBe('Plugin Workspace');
  });

  test('state with empty workspaces removes existing non-default workspaces', () => {
    const targetTrace = createFakeTraceImpl();
    targetTrace.workspaces.createEmptyWorkspace('Plugin Workspace');

    const state = parseAppState({version: 1, workspaces: []});
    expect(state.ok).toBe(true);
    if (!state.ok) return;
    expect(state.value.workspaces).toEqual([]);

    deserializeAppStatePhase2(state.value, targetTrace);

    const nonDefaultWorkspaces = targetTrace.workspaces.all.filter(
      (w) => w !== targetTrace.defaultWorkspace,
    );
    expect(nonDefaultWorkspaces).toHaveLength(0);
  });

  test('round-trips standalone pinned Debug Slice and Counter tracks in defaultWorkspace', () => {
    const trace1 = createFakeTraceImpl();

    const bigPivot = 9007199254740995n;
    const debugSlice = new TrackNode({
      name: 'Debug Slice: 9007199254740995',
      removable: true,
      renderer: DEBUG_SLICE_TRACK_RENDERER.bind({
        sqlSource: 'SELECT ts, dur, name, utid FROM slice',
        pivotColumn: 'utid',
        pivotValue: serializeSqlValue(bigPivot),
        argSetIdColumn: 'arg_set_id',
      }),
    });
    const debugCounter = new TrackNode({
      name: 'Debug Counter',
      removable: true,
      renderer: DEBUG_COUNTER_TRACK_RENDERER.bind({
        sqlSource: 'SELECT ts, value FROM counter',
        yMode: 'rate',
        yDisplay: 'minmax',
        chartHeightSize: 4,
      }),
    });

    trace1.defaultWorkspace.pinnedTracksNode.addChildLast(debugSlice);
    trace1.defaultWorkspace.pinnedTracksNode.addChildLast(debugCounter);

    const serialized = serializeAppState(trace1);
    const json = JsonSerialize(serialized);
    const parseRes = parseAppState(JSON.parse(json));
    expect(parseRes.ok).toBe(true);
    if (!parseRes.ok) return;

    const trace2 = createFakeTraceImpl();
    deserializeAppStatePhase1(parseRes.value, trace2);
    deserializeAppStatePhase2(parseRes.value, trace2);

    expect(trace2.defaultWorkspace.pinnedTracks).toHaveLength(2);

    const restoredSlice = ensureExists(trace2.defaultWorkspace.pinnedTracks[0]);
    expect(restoredSlice.id).toBe(debugSlice.id);
    expect(restoredSlice.key).toBe(debugSlice.key);
    expect(restoredSlice.removable).toBe(true);
    const sliceParams = ensureExists(
      restoredSlice.getRendererParams(DEBUG_SLICE_TRACK_RENDERER),
    );
    expect(sliceParams.sqlSource).toBe('SELECT ts, dur, name, utid FROM slice');
    expect(sliceParams.pivotColumn).toBe('utid');
    expect(deserializeSqlValue(ensureExists(sliceParams.pivotValue))).toBe(
      bigPivot,
    );

    const restoredCounter = ensureExists(
      trace2.defaultWorkspace.pinnedTracks[1],
    );
    expect(restoredCounter.id).toBe(debugCounter.id);
    const counterParams = ensureExists(
      restoredCounter.getRendererParams(DEBUG_COUNTER_TRACK_RENDERER),
    );
    expect(counterParams).toEqual({
      sqlSource: 'SELECT ts, value FROM counter',
      yMode: 'rate',
      yDisplay: 'minmax',
      chartHeightSize: 4,
    });
  });

  test('round-trips URI-less ECS TrackNodes, facets, pinned twins, and track event selection across workspaces', async () => {
    const CUSTOM_RENDERER = defineTrackRendererId(
      'test.custom.slice',
      z.object({trackId: z.number()}),
    );

    const registerComponent = (trace: ReturnType<typeof createFakeTraceImpl>) =>
      trace.tracks.registerTrackRenderer(
        defineTrackComponent({
          id: CUSTOM_RENDERER.id,
          schema: CUSTOM_RENDERER.schema,
          createInstance: () => ({render: () => {}}),
          resolveEventBounds: async (eventId, params) => {
            if (eventId === 77 && params.trackId === 5) {
              return {ts: Time.fromRaw(2000n), dur: 300n};
            }
            return undefined;
          },
        }),
      );

    const trace1 = createFakeTraceImpl({allowQueries: true});
    registerComponent(trace1);

    const ws1 = trace1.workspaces.createEmptyWorkspace('ECS Workspace');
    trace1.workspaces.switchWorkspace(ws1);

    const ecsNode = new TrackNode({
      name: 'ECS Slice Track',
      renderer: CUSTOM_RENDERER.bind({trackId: 5}),
      facets: [
        PROCESS_FACET.bind({upid: 12}),
        THREAD_FACET.bind({utid: 34, isMainThread: true}),
      ],
    });
    ws1.tracks.addChildLast(ecsNode);
    ecsNode.pin();

    await trace1.selection.selectTrackEvent(ecsNode.key, 77);
    expect(trace1.selection.selection).toEqual({
      kind: 'track_event',
      trackUri: ecsNode.key,
      eventId: 77,
      ts: Time.fromRaw(2000n),
      dur: 300n,
    });

    const json = JsonSerialize(serializeAppState(trace1));
    const parseRes = parseAppState(JSON.parse(json));
    expect(parseRes.ok).toBe(true);
    if (!parseRes.ok) return;

    const trace2 = createFakeTraceImpl({allowQueries: true});
    registerComponent(trace2);

    deserializeAppStatePhase1(parseRes.value, trace2);
    deserializeAppStatePhase2(parseRes.value, trace2);

    const restoredWs = trace2.workspaces.currentWorkspace;
    expect(restoredWs.title).toBe('ECS Workspace');
    const restoredTreeNode = ensureExists(restoredWs.tracks.children[0]);
    expect(restoredTreeNode.id).toBe(ecsNode.id);
    expect(restoredTreeNode.key).toBe(ecsNode.key);
    expect(restoredTreeNode.getRendererParams(CUSTOM_RENDERER)).toEqual({
      trackId: 5,
    });
    expect(restoredTreeNode.getFacet(PROCESS_FACET)).toEqual({upid: 12});
    expect(restoredTreeNode.getFacet(THREAD_FACET)).toEqual({
      utid: 34,
      isMainThread: true,
    });
    expect(restoredTreeNode.isPinned).toBe(true);

    const restoredPinnedTwin = ensureExists(restoredWs.pinnedTracks[0]);
    expect(restoredPinnedTwin.pinnedSourceId).toBe(ecsNode.id);
    expect(restoredPinnedTwin.key).toBe(ecsNode.key);

    await vi.waitFor(() => {
      expect(trace2.selection.selection).toEqual({
        kind: 'track_event',
        trackUri: ecsNode.key,
        eventId: 77,
        ts: Time.fromRaw(2000n),
        dur: 300n,
      });
    });
  });
});
