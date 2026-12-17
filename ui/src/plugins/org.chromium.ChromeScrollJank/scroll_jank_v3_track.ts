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
import {Duration, Time} from '../../base/time';
import {getColorForSlice} from '../../components/colorizer';
import {SliceTrack} from '../../components/tracks/slice_track';
import type {Trace} from '../../public/trace';
import {
  defineTrackComponent,
  defineTrackRendererId,
  type TrackComponentInstance,
} from '../../public/track';
import {SourceDataset} from '../../trace_processor/dataset';
import {LONG, NUM, NUM_NULL, STR} from '../../trace_processor/query_result';
import {JANK_COLOR} from './jank_colors';
import {ScrollJankV3DetailsPanel} from './scroll_jank_v3_details_panel';

const UNKNOWN_SLICE_NAME = 'Unknown';
const JANK_SLICE_NAME = ' Jank';

export const SCROLL_JANK_V3_TRACK_PARAMS_SCHEMA = z.object({});

export type ScrollJankV3TrackParams = z.infer<
  typeof SCROLL_JANK_V3_TRACK_PARAMS_SCHEMA
>;

export const SCROLL_JANK_V3_TRACK_RENDERER = defineTrackRendererId(
  'org.chromium.ChromeScrollJank.ScrollJankV3Track',
  SCROLL_JANK_V3_TRACK_PARAMS_SCHEMA,
);

const SCROLL_JANK_V3_SQL = `
  SELECT
    IIF(
      cause_of_jank IS NOT NULL,
      cause_of_jank || IIF(
        sub_cause_of_jank IS NOT NULL, "::" || sub_cause_of_jank, ""
        ), "${UNKNOWN_SLICE_NAME}") || "${JANK_SLICE_NAME}" AS name,
    id,
    ts,
    dur,
    event_latency_id
  FROM chrome_janky_frame_presentation_intervals
`;

export function registerScrollJankV3TrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(SCROLL_JANK_V3_TRACK_RENDERER.id) !==
    undefined
  ) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<ScrollJankV3TrackParams>({
      id: SCROLL_JANK_V3_TRACK_RENDERER.id,
      schema: SCROLL_JANK_V3_TRACK_PARAMS_SCHEMA,
      createInstance: ({
        trackKey,
      }): TrackComponentInstance<ScrollJankV3TrackParams> => {
        const sliceTrack = SliceTrack.create({
          trace,
          uri: trackKey,
          dataset: new SourceDataset({
            schema: {
              id: NUM,
              ts: LONG,
              dur: LONG,
              name: STR,
            },
            src: SCROLL_JANK_V3_SQL,
          }),
          colorizer: (row) => {
            let stage = row.name.substring(
              0,
              row.name.indexOf(JANK_SLICE_NAME),
            );
            // Stage may include substage, in which case we use the substage for
            // color selection.
            const separator = '::';
            if (stage.indexOf(separator) != -1) {
              stage = stage.substring(
                stage.indexOf(separator) + separator.length,
              );
            }

            if (stage == UNKNOWN_SLICE_NAME) {
              return JANK_COLOR;
            } else {
              return getColorForSlice(stage);
            }
          },
          detailsPanel: (row) => new ScrollJankV3DetailsPanel(trace, row.id),
        });

        return {
          render(ctx, _params) {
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
          onMouseMove(event, _params) {
            sliceTrack.onMouseMove(event);
          },
          onMouseClick(event, _params) {
            return sliceTrack.onMouseClick(event);
          },
          onMouseDoubleClick(event, _params) {
            return sliceTrack.onMouseDoubleClick(event);
          },
          onMouseOut(_params) {
            sliceTrack.onMouseOut();
          },
          renderTooltip(_params) {
            return sliceTrack.renderTooltip();
          },
          getSnapPoint(targetTime, thresholdPx, timescale, _params) {
            return sliceTrack.getSnapPoint(targetTime, thresholdPx, timescale);
          },
          [Symbol.dispose]() {
            sliceTrack[Symbol.dispose]();
          },
        };
      },
      async resolveEventBounds(eventId) {
        const res = await trace.engine.query(`
          SELECT ts, dur
          FROM chrome_janky_frame_presentation_intervals
          WHERE id = ${eventId}
        `);
        const row = res.maybeFirstRow({ts: LONG, dur: LONG});
        if (row === undefined) return undefined;
        return {
          ts: Time.fromRaw(row.ts),
          dur: Duration.fromRaw(row.dur),
        };
      },
      async findAdjacentEvent(eventId, direction) {
        const windowFunc = direction === 'next' ? 'LEAD' : 'LAG';
        const res = await trace.engine.query(`
          WITH cte AS (
            SELECT
              id,
              ${windowFunc}(id) OVER (ORDER BY ts, id) AS adjacentId
            FROM chrome_janky_frame_presentation_intervals
          )
          SELECT adjacentId FROM cte WHERE id = ${eventId}
        `);
        const adjacentId = res.maybeFirstRow({
          adjacentId: NUM_NULL,
        })?.adjacentId;
        return adjacentId ?? undefined;
      },
      detailsPanel(sel) {
        return new ScrollJankV3DetailsPanel(trace, sel.eventId);
      },
    }),
  );
}
