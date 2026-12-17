// Copyright (C) 2023 The Android Open Source Project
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

import type {Mock} from 'vitest';
import {z} from 'zod';
import {ensureExists} from '../base/assert';
import {HighPrecisionTime} from '../base/high_precision_time';
import {HighPrecisionTimeSpan} from '../base/high_precision_time_span';
import type {Renderer, RowLayout} from '../base/renderer';
import {Duration, Time} from '../base/time';
import {TimeScale} from '../base/time_scale';
import {
  defineTrackComponent,
  defineTrackParamSetting,
  defineTrackRendererId,
  type TrackGeometry,
  type TrackRenderContext,
  type TrackSettingDescriptor,
} from '../public/track';
import {TrackNode} from '../public/workspace';
import {TrackManagerImpl} from './track_manager';
import {WorkspaceManagerImpl} from './workspace_manager';

interface MockTrack {
  render: Mock;
  getSliceVerticalBounds: Mock;
  getHeight: Mock;
  getTrackShellButtons: Mock;
  onMouseMove: Mock;
  onMouseClick: Mock;
  onMouseOut: Mock;
}

function makeMockTrack(): MockTrack {
  return {
    render: vi.fn(),
    getSliceVerticalBounds: vi.fn(),
    getHeight: vi.fn(),
    getTrackShellButtons: vi.fn(),
    onMouseMove: vi.fn(),
    onMouseClick: vi.fn(),
    onMouseOut: vi.fn(),
  };
}

function makeMockRenderer(): Renderer {
  return {
    pushTransform: vi.fn().mockReturnValue({
      dispose: vi.fn(),
    }),
    clip: vi.fn().mockReturnValue({
      dispose: vi.fn(),
    }),
    drawMarkers: vi.fn(),
    drawSlices: vi.fn(),
    drawStepArea: vi.fn(),
    resetTransform: vi.fn(),
    clear: vi.fn(),
  };
}

const BASIC_RENDERER = defineTrackRendererId('test.basic', z.object({}));

let mockTrack: ReturnType<typeof makeMockTrack>;
let workspaces: WorkspaceManagerImpl;
let trackNode: TrackNode;
let trackManager: TrackManagerImpl;
const visibleWindow = new HighPrecisionTimeSpan(HighPrecisionTime.ZERO, 0);
const dummyTrackNode = new TrackNode({id: 'foo', name: 'test'});
const dummyCtx: TrackRenderContext = {
  trackUri: 'foo',
  trackNode: dummyTrackNode,
  ctx: {} as unknown as CanvasRenderingContext2D,
  size: {width: 123, height: 123},
  visibleWindow,
  resolution: Duration.ZERO,
  timescale: new TimeScale(visibleWindow, {left: 0, right: 0}),
  colors: {
    COLOR_BORDER: 'hotpink',
    COLOR_BORDER_SECONDARY: 'hotpink',
    COLOR_BACKGROUND_SECONDARY: 'hotpink',
    COLOR_ACCENT: 'hotpink',
    COLOR_BACKGROUND: 'hotpink',
    COLOR_TEXT: 'hotpink',
    COLOR_TEXT_MUTED: 'hotpink',
    COLOR_NEUTRAL: 'hotpink',
    COLOR_TIMELINE_OVERLAY: 'hotpink',
  },
  renderer: makeMockRenderer(),
};

beforeEach(() => {
  mockTrack = makeMockTrack();
  workspaces = new WorkspaceManagerImpl();
  trackManager = new TrackManagerImpl(workspaces);
  trackManager.registerTrackRenderer(
    defineTrackComponent({
      id: BASIC_RENDERER.id,
      schema: BASIC_RENDERER.schema,
      pluginId: 'test.plugin',
      createInstance: () => ({
        render: (ctx) => mockTrack.render(ctx),
        getHeight: () => mockTrack.getHeight(),
        getSliceVerticalBounds: (d) => mockTrack.getSliceVerticalBounds(d),
        getTrackShellButtons: () => mockTrack.getTrackShellButtons(),
        onMouseMove: (e) => mockTrack.onMouseMove(e),
        onMouseClick: (e) => mockTrack.onMouseClick(e),
        onMouseOut: () => mockTrack.onMouseOut(),
      }),
    }),
  );
  trackNode = new TrackNode({
    name: 'test',
    renderer: BASIC_RENDERER.bind({}),
  });
  workspaces.currentWorkspace.addChildLast(trackNode);
});

describe('TrackManager', () => {
  it('calls render on the track', () => {
    const entry = ensureExists(trackManager.getWrappedTrack(trackNode.id));

    entry.render(dummyCtx);
    expect(mockTrack.render).toHaveBeenCalledTimes(1);
    expect(mockTrack.render).toHaveBeenCalledWith(dummyCtx);
  });

  it('reuses mounted instance across render cycles', () => {
    const first = ensureExists(trackManager.getWrappedTrack(trackNode.id));
    first.render(dummyCtx);

    const second = ensureExists(trackManager.getWrappedTrack(trackNode.id));
    second.render(dummyCtx);

    expect(trackManager.mountedInstanceCount).toBe(1);
    expect(mockTrack.render).toHaveBeenCalledTimes(2);
  });

  it('contains crash inside render()', () => {
    const entry = ensureExists(trackManager.getWrappedTrack(trackNode.id));
    const e = new Error('test error');

    // Mock crash inside render
    mockTrack.render.mockImplementationOnce(() => {
      throw e;
    });

    entry.render(dummyCtx);

    expect(mockTrack.render).toHaveBeenCalledTimes(1);
    expect(entry.getError()).toBe(e);
  });

  it('does not call render after crash', () => {
    const entry = ensureExists(trackManager.getWrappedTrack(trackNode.id));
    const e = new Error('test error');

    // Mock crash inside render
    mockTrack.render.mockImplementationOnce(() => {
      throw e;
    });

    entry.render(dummyCtx);
    expect(entry.getError()).toBe(e);

    // Subsequent renders should be no-ops
    entry.render(dummyCtx);
    expect(mockTrack.render).toHaveBeenCalledTimes(1);
  });

  it('exposes track key and pluginId', () => {
    const entry = ensureExists(trackManager.getWrappedTrack(trackNode.id));
    expect(entry.key).toBe(trackNode.id);
    expect(entry.pluginId).toBe('test.plugin');
  });
});

describe('TrackManager ECS TrackComponent lifecycle and TrackGeometry', () => {
  const PARAMS_SCHEMA = z.object({
    query: z.string(),
    height: z.number(),
  });
  type TestParams = z.infer<typeof PARAMS_SCHEMA>;

  const TEST_RENDERER = defineTrackRendererId('test.ecs.track', PARAMS_SCHEMA);

  const HEIGHT_SETTING_DESC: TrackSettingDescriptor<number> = {
    name: 'Height',
    description: 'Track height in pixels',
    render: () => undefined,
  };

  it('mounts once, reuses instance across param updates and pinned twins, and disposes on removal', () => {
    const workspaces = new WorkspaceManagerImpl();
    const tm = new TrackManagerImpl(workspaces);

    const renderSpy = vi.fn();
    const disposeSpy = vi.fn();
    const onNodesChangedSpy = vi.fn();
    const createInstanceSpy = vi.fn(() => ({
      render: (ctx: TrackRenderContext, params: TestParams) => {
        renderSpy(ctx, params);
      },
      getHeight: (params: TestParams) => params.height,
      [Symbol.dispose]: disposeSpy,
    }));

    tm.registerTrackRenderer(
      defineTrackComponent({
        id: TEST_RENDERER.id,
        schema: PARAMS_SCHEMA,
        createInstance: createInstanceSpy,
        onNodesChanged: onNodesChangedSpy,
      }),
    );

    const node = new TrackNode({
      name: 'My ECS Track',
      renderer: TEST_RENDERER.bind({query: 'SELECT 1', height: 40}),
    });
    workspaces.defaultWorkspace.addChildLast(node);

    // Lazy: not mounted until getWrappedTrackForNode is called
    expect(createInstanceSpy).not.toHaveBeenCalled();

    const w1 = ensureExists(tm.getWrappedTrackForNode(node));
    expect(createInstanceSpy).toHaveBeenCalledTimes(1);
    expect(w1.track.getHeight?.()).toBe(40);
    w1.render({...dummyCtx, trackUri: node.id, trackNode: node});
    expect(renderSpy).toHaveBeenLastCalledWith(expect.anything(), {
      query: 'SELECT 1',
      height: 40,
    });

    // Mutating params must NOT recreate the instance
    node.updateRendererParams(TEST_RENDERER, {query: 'SELECT 2', height: 80});
    const w2 = ensureExists(tm.getWrappedTrackForNode(node));
    expect(createInstanceSpy).toHaveBeenCalledTimes(1);
    expect(disposeSpy).not.toHaveBeenCalled();
    expect(w2.track.getHeight?.()).toBe(80);
    w2.render({...dummyCtx, trackUri: node.id, trackNode: node});
    expect(renderSpy).toHaveBeenLastCalledWith(expect.anything(), {
      query: 'SELECT 2',
      height: 80,
    });

    // Pinning references the same TrackNode by ID; shares the mounted instance
    node.pin();
    const pinned = ensureExists(workspaces.defaultWorkspace.pinnedTracks[0]);
    expect(pinned).toBe(node);
    const wPinned = ensureExists(tm.getWrappedTrackForNode(pinned));
    expect(createInstanceSpy).toHaveBeenCalledTimes(1);
    expect(wPinned.track.getHeight?.()).toBe(80);

    // Unpinning while the node still exists in the tree must NOT dispose the instance
    pinned.unpin();
    expect(disposeSpy).not.toHaveBeenCalled();
    expect(onNodesChangedSpy).not.toHaveBeenCalled();

    // Removing the node disposes the mounted instance and notifies listeners
    node.remove();
    expect(disposeSpy).toHaveBeenCalledTimes(1);
    expect(onNodesChangedSpy).toHaveBeenCalledTimes(1);
    expect(tm.mountedInstanceCount).toBe(0);
  });

  it('disposes all remaining mounted instances when TrackManagerImpl is disposed', () => {
    const workspaces = new WorkspaceManagerImpl();
    const tm = new TrackManagerImpl(workspaces);
    const disposeSpy = vi.fn();

    tm.registerTrackRenderer(
      defineTrackComponent({
        id: TEST_RENDERER.id,
        schema: PARAMS_SCHEMA,
        createInstance: () => ({
          render: () => {},
          [Symbol.dispose]: disposeSpy,
        }),
      }),
    );

    const node = new TrackNode({
      name: 'Track',
      renderer: TEST_RENDERER.bind({query: 'SELECT 1', height: 30}),
    });
    workspaces.defaultWorkspace.addChildLast(node);
    tm.getWrappedTrackForNode(node);
    expect(tm.mountedInstanceCount).toBe(1);

    tm[Symbol.dispose]();
    expect(disposeSpy).toHaveBeenCalledTimes(1);
    expect(tm.mountedInstanceCount).toBe(0);
  });

  it('contains Zod validation and unregistered-renderer errors without calling createInstance', () => {
    const workspaces = new WorkspaceManagerImpl();
    const tm = new TrackManagerImpl(workspaces);
    const createInstanceSpy = vi.fn(() => ({render: () => {}}));

    tm.registerTrackRenderer(
      defineTrackComponent({
        id: TEST_RENDERER.id,
        schema: PARAMS_SCHEMA,
        createInstance: createInstanceSpy,
      }),
    );

    // Unregistered renderer ID
    const unknownNode = new TrackNode({
      name: 'Unknown',
      renderer: {id: 'missing.plugin.renderer', params: {}},
    });
    const unknownWrapper = ensureExists(tm.getWrappedTrackForNode(unknownNode));
    expect(unknownWrapper.getError()?.message).toContain(
      'missing.plugin.renderer',
    );
    expect(createInstanceSpy).not.toHaveBeenCalled();

    // Invalid params failing Zod schema
    const invalidNode = new TrackNode({
      name: 'Invalid Params',
      renderer: {id: TEST_RENDERER.id, params: {query: 123, height: 'bad'}},
    });
    const invalidWrapper = ensureExists(tm.getWrappedTrackForNode(invalidNode));
    expect(invalidWrapper.getError()?.message).toContain(
      `Invalid params for track renderer '${TEST_RENDERER.id}'`,
    );
    expect(createInstanceSpy).not.toHaveBeenCalled();
  });

  it('bridges TrackParamSetting updates into node.renderer.params without remounting', () => {
    const workspaces = new WorkspaceManagerImpl();
    const tm = new TrackManagerImpl(workspaces);
    const createInstanceSpy = vi.fn(() => ({render: () => {}}));

    tm.registerTrackRenderer(
      defineTrackComponent({
        id: TEST_RENDERER.id,
        schema: PARAMS_SCHEMA,
        settings: [
          defineTrackParamSetting({
            descriptor: HEIGHT_SETTING_DESC,
            getValue: (p: TestParams) => p.height,
            setValue: (p: TestParams, height: number) => ({...p, height}),
          }),
        ],
        createInstance: createInstanceSpy,
      }),
    );

    const node = new TrackNode({
      name: 'Configurable Track',
      renderer: TEST_RENDERER.bind({query: 'SELECT 1', height: 24}),
    });
    workspaces.defaultWorkspace.addChildLast(node);

    const w1 = ensureExists(tm.getWrappedTrackForNode(node));
    const setting = ensureExists(w1.track.settings?.[0]);
    expect(setting.value).toBe(24);

    setting.update(64);
    expect(node.getRendererParams(TEST_RENDERER)).toEqual({
      query: 'SELECT 1',
      height: 64,
    });
    expect(createInstanceSpy).toHaveBeenCalledTimes(1);

    const w2 = ensureExists(tm.getWrappedTrackForNode(node));
    expect(ensureExists(w2.track.settings?.[0]).value).toBe(64);
  });

  it('captures TrackGeometry from render() to power snapping, vertical bounds, hit testing, and 2D event navigation', async () => {
    const workspaces = new WorkspaceManagerImpl();
    const tm = new TrackManagerImpl(workspaces);
    const rowLayout: RowLayout = {
      paddingTop: 2,
      firstRowHeight: 16,
      rowHeight: 16,
      rowGap: 2,
    };
    const geometry: TrackGeometry = {
      rowLayout,
      primitives: [
        {
          kind: 'slices',
          baseTime: Time.fromRaw(0n),
          rowLayout,
          count: 3,
          ids: new Float64Array([1, 2, 3]),
          starts: new Float32Array([100, 300, 120]),
          ends: new Float32Array([200, 400, 180]),
          depths: new Uint16Array([0, 0, 1]),
        },
      ],
    };

    tm.registerTrackRenderer(
      defineTrackComponent({
        id: TEST_RENDERER.id,
        schema: PARAMS_SCHEMA,
        createInstance: () => ({
          render: () => geometry,
        }),
      }),
    );

    const node = new TrackNode({
      name: 'Geometry Track',
      renderer: TEST_RENDERER.bind({query: 'SELECT 1', height: 40}),
    });
    workspaces.defaultWorkspace.addChildLast(node);

    const wrapper = ensureExists(tm.getWrappedTrackForNode(node));
    const windowSpan = new HighPrecisionTimeSpan(
      new HighPrecisionTime(Time.fromRaw(0n)),
      1000,
    );
    const timescale = new TimeScale(windowSpan, {left: 0, right: 1000});

    wrapper.render({
      ...dummyCtx,
      trackUri: node.id,
      trackNode: node,
      visibleWindow: windowSpan,
      timescale,
    });

    // Vertical bounds by eventId
    expect(tm.getEventVerticalBounds(node.id, {eventId: 3})).toEqual({
      top: 20,
      bottom: 36,
    });

    // Snap point
    expect(wrapper.getSnapPoint(Time.fromRaw(198n), 6, timescale)).toEqual({
      time: Time.fromRaw(200n),
    });

    // Hit test
    expect(wrapper.hitTestGeometry(150, 25, timescale)?.eventId).toBe(3);

    // 2D & horizontal navigation without getDataset()
    expect(await tm.findAdjacentEvent(node.id, 1, 'next')).toBe(2);
    expect(await tm.findAdjacentEvent(node.id, 2, 'prev')).toBe(1);
    expect(await tm.findAdjacentEvent(node.id, 1, 'down')).toBe(3);
    expect(await tm.findAdjacentEvent(node.id, 3, 'up')).toBe(1);
  });
});
