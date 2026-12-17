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

import {z} from 'zod';
import {HSLColor} from '../../base/color';
import {Duration, Time} from '../../base/time';
import {makeColorScheme} from '../../components/colorizer';
import type {Trace} from '../../public/trace';
import {
  defineTrackComponent,
  defineTrackRendererId,
  type TrackComponentInstance,
} from '../../public/track';
import {SourceDataset} from '../../trace_processor/dataset';
import {LONG, NUM, NUM_NULL, STR} from '../../trace_processor/query_result';
import {SliceTrack} from '../../components/tracks/slice_track';
import {ThreadSliceDetailsPanel} from '../../components/details/thread_slice_details_tab';
import {sqlValueToSqliteString} from '../../trace_processor/sql_utils';
import {frameTrackRootTableName} from './actual_frames_track';

export const EXPECTED_FRAMES_TRACK_PARAMS_SCHEMA = z.object({
  upid: z.number(),
  maxDepth: z.number(),
  layerName: z.string().optional(),
});

export type ExpectedFramesTrackParams = z.infer<
  typeof EXPECTED_FRAMES_TRACK_PARAMS_SCHEMA
>;

export const EXPECTED_FRAMES_TRACK_RENDERER = defineTrackRendererId(
  'dev.perfetto.ExpectedFramesTrack',
  EXPECTED_FRAMES_TRACK_PARAMS_SCHEMA,
);

export function registerExpectedFramesTrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(EXPECTED_FRAMES_TRACK_RENDERER.id) !==
    undefined
  ) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<ExpectedFramesTrackParams>({
      id: EXPECTED_FRAMES_TRACK_RENDERER.id,
      schema: EXPECTED_FRAMES_TRACK_PARAMS_SCHEMA,
      rootTableName: (params) => frameTrackRootTableName(params.layerName),
      createInstance: ({
        trackKey,
      }): TrackComponentInstance<ExpectedFramesTrackParams> => {
        let track: ReturnType<typeof createExpectedFramesTrack> | undefined;

        const getOrCreateTrack = (params: ExpectedFramesTrackParams) => {
          if (track === undefined) {
            track = createExpectedFramesTrack(
              trace,
              trackKey,
              params.maxDepth,
              params.upid,
              params.layerName,
            );
          }
          return track;
        };

        return {
          render(ctx, params) {
            return getOrCreateTrack(params).render(ctx);
          },
          getHeight(params) {
            return getOrCreateTrack(params).getHeight();
          },
          getSliceVerticalBounds(depth, params) {
            return getOrCreateTrack(params).getSliceVerticalBounds(depth);
          },
          getTrackShellButtons(params) {
            return getOrCreateTrack(params).getTrackShellButtons();
          },
          onMouseMove(event, params) {
            getOrCreateTrack(params).onMouseMove(event);
          },
          onMouseClick(event, params) {
            return getOrCreateTrack(params).onMouseClick(event);
          },
          onMouseDoubleClick(event, params) {
            return getOrCreateTrack(params).onMouseDoubleClick(event);
          },
          onMouseOut(params) {
            getOrCreateTrack(params).onMouseOut();
          },
          renderTooltip(params) {
            return getOrCreateTrack(params).renderTooltip();
          },
          getSnapPoint(targetTime, thresholdPx, timescale, params) {
            return getOrCreateTrack(params).getSnapPoint(
              targetTime,
              thresholdPx,
              timescale,
            );
          },
          [Symbol.dispose]() {
            track?.[Symbol.dispose]();
          },
        };
      },
      async resolveEventBounds(eventId, params) {
        const src =
          params.layerName === undefined
            ? `select id, ts, dur from expected_frame_timeline_slice where upid = ${params.upid}`
            : expectedFramesForLayer(params.layerName, params.upid);
        const res = await trace.engine.query(`
          SELECT ts, dur
          FROM (${src})
          WHERE id = ${eventId}
        `);
        const row = res.maybeFirstRow({ts: LONG, dur: LONG});
        if (row === undefined) return undefined;
        return {
          ts: Time.fromRaw(row.ts),
          dur: Duration.fromRaw(row.dur),
        };
      },
      async findAdjacentEvent(eventId, direction, params) {
        const src =
          params.layerName === undefined
            ? `select id, ts from expected_frame_timeline_slice where upid = ${params.upid}`
            : expectedFramesForLayer(params.layerName, params.upid);
        const windowFunc = direction === 'next' ? 'LEAD' : 'LAG';
        const res = await trace.engine.query(`
          WITH cte AS (
            SELECT
              id,
              ${windowFunc}(id) OVER (ORDER BY ts, id) AS adjacentId
            FROM (${src})
          )
          SELECT adjacentId FROM cte WHERE id = ${eventId}
        `);
        const adjacentId = res.maybeFirstRow({
          adjacentId: NUM_NULL,
        })?.adjacentId;
        return adjacentId ?? undefined;
      },
      detailsPanel() {
        return new ThreadSliceDetailsPanel(trace);
      },
    }),
  );
}

const GREEN = makeColorScheme(new HSLColor('#4CAF50')); // Green 500

// Expected frames, each annotated with the layer they belong to.
//
// Expected frames are usually tagged with the name of the layer they belong to,
// but some traces only emit them for one of the layers of a process. Frames
// tagged with another layer name are attributed to this layer via the surface
// frame token of the corresponding actual frame, which is unique in a process.
//
// Shared by the track dataset below and by the query which discovers the layers
// of each process, so that the two can never disagree on which frames belong to
// a layer.
export const EXPECTED_FRAMES_BY_LAYER = `
  select
    exp.id,
    exp.ts,
    exp.dur,
    exp.name,
    exp.track_id,
    exp.arg_set_id,
    exp.depth,
    exp.upid,
    exp.layer_name
  from expected_frame_timeline_slice exp
  where exp.layer_name is not null and exp.layer_name != ''

  union

  select
    exp.id,
    exp.ts,
    exp.dur,
    exp.name,
    exp.track_id,
    exp.arg_set_id,
    exp.depth,
    exp.upid,
    act.layer_name
  from actual_frame_timeline_slice act
  join expected_frame_timeline_slice exp
    on act.upid = exp.upid
    and act.surface_frame_token = exp.surface_frame_token
  where act.layer_name is not null and act.layer_name != ''
    and act.surface_frame_token is not null
`;

/**
 * Creates a track renderer for Expected Frame Timeline slices.
 *
 * See createActualFramesTrack for why the process is selected in the source
 * query rather than with a dataset filter.
 *
 * @param trace - The trace context.
 * @param uri - Unique URI for the track.
 * @param maxDepth - Initial best guess of the depth of the track, used to
 * avoid pop-in while the track loads. Replaced by the actual depth once known.
 * @param upid - The process whose frames to show.
 * @param layerName - If set, only show the frames of this layer of the process.
 */
export function createExpectedFramesTrack(
  trace: Trace,
  uri: string,
  maxDepth: number,
  upid: number,
  layerName?: string,
) {
  return SliceTrack.create({
    trace,
    uri,
    initialMaxDepth: maxDepth,
    rootTableName: frameTrackRootTableName(layerName),
    dataset: new SourceDataset({
      src:
        layerName === undefined
          ? `select * from expected_frame_timeline_slice where upid = ${upid}`
          : expectedFramesForLayer(layerName, upid),
      schema: {
        ts: LONG,
        dur: LONG,
        name: STR,
        id: NUM,
        track_id: NUM,
        arg_set_id: NUM_NULL,
      },
    }),
    colorizer: () => GREEN,
    detailsPanel: () => new ThreadSliceDetailsPanel(trace),
  });
}

// Scopes the expected frames to a single layer of a single process.
function expectedFramesForLayer(layerName: string, upid: number): string {
  return `
    select * from (${EXPECTED_FRAMES_BY_LAYER})
    where layer_name = ${sqlValueToSqliteString(layerName)} and upid = ${upid}
  `;
}
