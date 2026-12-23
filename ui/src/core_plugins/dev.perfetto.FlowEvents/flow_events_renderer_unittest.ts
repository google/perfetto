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

import {HighPrecisionTime} from '../../base/high_precision_time';
import {HighPrecisionTimeSpan} from '../../base/high_precision_time_span';
import {Time} from '../../base/time';
import {TimeScale} from '../../base/time_scale';
import {asSliceSqlId} from '../../components/sql_utils/core_types';
import type {TraceImpl} from '../../core/trace_impl';
import type {Track, TrackTags} from '../../public/track';
import {TrackNode} from '../../public/workspace';
import {renderFlows, type TrackInfo} from './flow_events_renderer';
import type {FlowManager} from './flow_manager';
import {ALL_CATEGORIES, type Flow} from './flow_types';

function makeFlow(
  id: number,
  beginTrackUri: string,
  endTrackUri: string,
): Flow {
  return {
    id,
    dur: 10n,
    flowToDescendant: false,
    begin: {
      trackId: 1,
      trackUri: beginTrackUri,
      sliceId: asSliceSqlId(100 + id),
      sliceName: 'begin',
      sliceCategory: 'cat',
      sliceStartTs: Time.fromRaw(10n),
      sliceEndTs: Time.fromRaw(20n),
      threadName: 't1',
      processName: 'p1',
      depth: 0,
    },
    end: {
      trackId: 2,
      trackUri: endTrackUri,
      sliceId: asSliceSqlId(200 + id),
      sliceName: 'end',
      sliceCategory: 'cat',
      sliceStartTs: Time.fromRaw(30n),
      sliceEndTs: Time.fromRaw(40n),
      threadName: 't2',
      processName: 'p1',
      depth: 0,
    },
  };
}

function makeFakeCanvasContext() {
  const strokes: string[] = [];
  const ctx = {
    strokeStyle: '',
    fillStyle: '',
    lineWidth: 0,
    beginPath: () => {},
    moveTo: () => {},
    lineTo: () => {},
    bezierCurveTo: () => {},
    arc: () => {},
    closePath: () => {},
    fill: () => {},
    stroke: () => {
      strokes.push(String(ctx.strokeStyle));
    },
  };
  return {ctx: ctx as unknown as CanvasRenderingContext2D, strokes};
}

function renderWithTracks(opts: {
  trackTags: Readonly<Record<string, TrackTags>>;
  connectedFlows?: ReadonlyArray<Flow>;
  selectedFlows?: ReadonlyArray<Flow>;
}): string[] {
  const root = new TrackNode({name: 'root'});
  const trackInfos: TrackInfo[] = [];
  const trackMap = new Map<string, Track>();

  let y = 0;
  for (const [uri, tags] of Object.entries(opts.trackTags)) {
    const node = new TrackNode({uri, name: uri});
    root.addChildLast(node);
    trackInfos.push({
      node,
      verticalBounds: {top: y, bottom: y + 30},
    });
    trackMap.set(uri, {
      uri,
      renderer: {
        render: () => {},
        getSliceVerticalBounds: () => ({top: 5, bottom: 25}),
      },
      tags,
    });
    y += 30;
  }

  const trace = {
    timeline: {highlightedSliceId: undefined},
    tracks: {
      getTrack: (uri: string) => trackMap.get(uri),
    },
  } as unknown as TraceImpl;

  const flows = {
    connectedFlows: opts.connectedFlows ?? [],
    selectedFlows: opts.selectedFlows ?? [],
    visibleCategories: new Map([[ALL_CATEGORIES, true]]),
    focusedFlowIdLeft: -1,
    focusedFlowIdRight: -1,
  } as unknown as FlowManager;

  const timescale = new TimeScale(
    new HighPrecisionTimeSpan(new HighPrecisionTime(Time.ZERO), 100),
    {left: 0, right: 200},
  );
  const {ctx, strokes} = makeFakeCanvasContext();

  renderFlows(
    trace,
    flows,
    ctx,
    {width: 200, height: 200},
    trackInfos,
    root,
    timescale,
  );
  return strokes;
}

describe('renderFlows incomingFlowHue', () => {
  test('uses destination track incomingFlowHue for connected flows', () => {
    const strokes = renderWithTracks({
      trackTags: {
        '/src': {},
        '/dst_custom': {incomingFlowHue: 120},
        '/dst_default': {},
      },
      connectedFlows: [
        makeFlow(1, '/src', '/dst_custom'),
        makeFlow(2, '/src', '/dst_default'),
      ],
    });

    expect(strokes).toEqual(['hsl(120, 50%, 70%)', 'hsl(10, 50%, 70%)']);
  });

  test('uses destination track incomingFlowHue for area-selected flows', () => {
    const strokes = renderWithTracks({
      trackTags: {
        '/src': {},
        '/dst_custom': {incomingFlowHue: 120},
        '/dst_default': {},
      },
      selectedFlows: [
        makeFlow(1, '/src', '/dst_custom'),
        makeFlow(2, '/src', '/dst_default'),
      ],
    });

    expect(strokes).toEqual(['hsl(120, 50%, 70%)', 'hsl(230, 50%, 70%)']);
  });
});
