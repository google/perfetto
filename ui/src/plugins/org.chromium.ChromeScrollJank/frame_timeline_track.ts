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
import {HSLColor} from '../../base/color';
import type {ColorScheme} from '../../base/color_scheme';
import {Duration, Time} from '../../base/time';
import {getColorForSlice, makeColorScheme} from '../../components/colorizer';
import {SliceTrack} from '../../components/tracks/slice_track';
import {SliceTrackDetailsPanel} from '../../components/tracks/slice_track_details_panel';
import type {Trace} from '../../public/trace';
import {
  defineTrackComponent,
  defineTrackRendererId,
  type TrackComponentInstance,
} from '../../public/track';
import {SourceDataset} from '../../trace_processor/dataset';
import {
  type InferRowType,
  LONG,
  NUM,
  NUM_NULL,
  STR,
} from '../../trace_processor/query_result';
import {FrameTimelineSliceClassification} from './frame_timeline_model';

const COLOR_LIGHTER_SLATE = makeColorScheme(new HSLColor([215, 16, 47]));
const COLOR_VIBRANT_MINT = makeColorScheme(new HSLColor([160, 84, 39]));
const COLOR_SOFT_LAVENDER = makeColorScheme(new HSLColor([254, 49, 77]));
const COLOR_ELECTRIC_SKY_BLUE = makeColorScheme(new HSLColor([217, 91, 60]));

export const FRAME_TIMELINE_TRACK_PARAMS_SCHEMA = z.object({
  tableName: z.string(),
});

export type FrameTimelineTrackParams = z.infer<
  typeof FRAME_TIMELINE_TRACK_PARAMS_SCHEMA
>;

export const FRAME_TIMELINE_TRACK_RENDERER = defineTrackRendererId(
  'org.chromium.ChromeScrollJank.FrameTimelineTrack',
  FRAME_TIMELINE_TRACK_PARAMS_SCHEMA,
);

const FRAME_TIMELINE_SCHEMA = {
  id: NUM,
  ts: LONG,
  dur: LONG,
  name: STR,
  type: NUM,
  depth: NUM,
};

function buildDataset(tableName: string) {
  return new SourceDataset({
    src: tableName,
    schema: FRAME_TIMELINE_SCHEMA,
  });
}

function toColorScheme(
  classification: FrameTimelineSliceClassification,
): ColorScheme | undefined {
  switch (classification) {
    case FrameTimelineSliceClassification.HEADER:
      return COLOR_LIGHTER_SLATE;
    case FrameTimelineSliceClassification.FRAME_TIME:
      return COLOR_ELECTRIC_SKY_BLUE;
    case FrameTimelineSliceClassification.EXTEND_VSYNC:
      // Don't override the color because we want it to match the default color
      // of 'Extend_VSync' slices on the other track.
      return undefined;
    case FrameTimelineSliceClassification.PREFERRED_TIMELINE:
      return COLOR_VIBRANT_MINT;
    case FrameTimelineSliceClassification.NON_PREFERRED_TIMELINE:
      return COLOR_SOFT_LAVENDER;
  }
}

export function registerFrameTimelineTrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(FRAME_TIMELINE_TRACK_RENDERER.id) !==
    undefined
  ) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<FrameTimelineTrackParams>({
      id: FRAME_TIMELINE_TRACK_RENDERER.id,
      schema: FRAME_TIMELINE_TRACK_PARAMS_SCHEMA,
      rootTableName: (params) => params.tableName,
      createInstance: ({
        trackKey,
      }): TrackComponentInstance<FrameTimelineTrackParams> => {
        let currentParams: FrameTimelineTrackParams | undefined;

        const sliceTrack = SliceTrack.create({
          trace,
          uri: trackKey,
          rootTableName: currentParams?.tableName,
          dataset: () => buildDataset(currentParams?.tableName ?? ''),
          colorizer: (row) => {
            return toColorScheme(row.type) ?? getColorForSlice(row.name);
          },
        });

        return {
          render(ctx, params) {
            currentParams = params;
            return sliceTrack.render(ctx);
          },
          getHeight(_params) {
            return sliceTrack.getHeight();
          },
          getSliceVerticalBounds(depth, _params) {
            return sliceTrack.getSliceVerticalBounds(depth);
          },
          getTrackShellButtons(_params) {
            return sliceTrack.getTrackShellButtons();
          },
          onMouseMove(event, params) {
            currentParams = params;
            sliceTrack.onMouseMove(event);
          },
          onMouseClick(event, params) {
            currentParams = params;
            return sliceTrack.onMouseClick(event);
          },
          onMouseDoubleClick(event, params) {
            currentParams = params;
            return sliceTrack.onMouseDoubleClick(event);
          },
          onMouseOut(params) {
            currentParams = params;
            sliceTrack.onMouseOut();
          },
          renderTooltip(params) {
            currentParams = params;
            return sliceTrack.renderTooltip();
          },
          getSnapPoint(targetTime, thresholdPx, timescale, params) {
            currentParams = params;
            return sliceTrack.getSnapPoint(targetTime, thresholdPx, timescale);
          },
          [Symbol.dispose]() {
            sliceTrack[Symbol.dispose]();
          },
        };
      },
      async resolveEventBounds(eventId, params) {
        const res = await trace.engine.query(`
          SELECT id, ts, dur, name, type, depth
          FROM ${params.tableName}
          WHERE id = ${eventId}
        `);
        const row = res.maybeFirstRow(FRAME_TIMELINE_SCHEMA);
        if (row === undefined) return undefined;
        return {
          ...row,
          ts: Time.fromRaw(row.ts),
          dur: Duration.fromRaw(row.dur),
        };
      },
      async findAdjacentEvent(eventId, direction, params) {
        const windowFunc = direction === 'next' ? 'LEAD' : 'LAG';
        const res = await trace.engine.query(`
          WITH cte AS (
            SELECT
              id,
              ${windowFunc}(id) OVER (ORDER BY ts, id) AS adjacentId
            FROM ${params.tableName}
          )
          SELECT adjacentId FROM cte WHERE id = ${eventId}
        `);
        const adjacentId = res.maybeFirstRow({
          adjacentId: NUM_NULL,
        })?.adjacentId;
        return adjacentId ?? undefined;
      },
      detailsPanel(sel, params) {
        return new SliceTrackDetailsPanel(
          trace,
          buildDataset(params.tableName),
          sel as unknown as InferRowType<typeof FRAME_TIMELINE_SCHEMA>,
        );
      },
    }),
  );
}
