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
import {SliceTrack} from '../../components/tracks/slice_track';
import type {Trace} from '../../public/trace';
import {
  defineTrackComponent,
  defineTrackRendererId,
  type TrackComponentInstance,
} from '../../public/track';
import {SourceDataset} from '../../trace_processor/dataset';
import {LONG, NUM, NUM_NULL, STR} from '../../trace_processor/query_result';
import {ScrollDetailsPanel} from './scroll_details_panel';

export const TOP_LEVEL_SCROLL_TRACK_PARAMS_SCHEMA = z.object({});

export type TopLevelScrollTrackParams = z.infer<
  typeof TOP_LEVEL_SCROLL_TRACK_PARAMS_SCHEMA
>;

export const TOP_LEVEL_SCROLL_TRACK_RENDERER = defineTrackRendererId(
  'org.chromium.ChromeScrollJank.TopLevelScrollTrack',
  TOP_LEVEL_SCROLL_TRACK_PARAMS_SCHEMA,
);

const TOP_LEVEL_SCROLL_SQL = `
  SELECT
    ROW_NUMBER() OVER (ORDER BY ts) as id,
    id as rawId,
    printf("Scroll %s", CAST(id AS STRING)) AS name,
    ts,
    dur
  FROM chrome_scrolls
  -- If the scroll has started before the trace started, we won't have
  -- an id for it, so skip it to ensure that we can show the remaining
  -- traces.
  WHERE id IS NOT NULL
`;

export function registerTopLevelScrollTrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(TOP_LEVEL_SCROLL_TRACK_RENDERER.id) !==
    undefined
  ) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<TopLevelScrollTrackParams>({
      id: TOP_LEVEL_SCROLL_TRACK_RENDERER.id,
      schema: TOP_LEVEL_SCROLL_TRACK_PARAMS_SCHEMA,
      createInstance: ({
        trackKey,
      }): TrackComponentInstance<TopLevelScrollTrackParams> => {
        const sliceTrack = SliceTrack.create({
          trace,
          uri: trackKey,
          dataset: new SourceDataset({
            schema: {
              id: NUM,
              rawId: LONG,
              ts: LONG,
              dur: LONG,
              name: STR,
            },
            src: TOP_LEVEL_SCROLL_SQL,
          }),
          detailsPanel: (row) => new ScrollDetailsPanel(trace, row.rawId),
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
          SELECT ts, dur, rawId
          FROM (${TOP_LEVEL_SCROLL_SQL})
          WHERE id = ${eventId}
        `);
        const row = res.maybeFirstRow({ts: LONG, dur: LONG, rawId: LONG});
        if (row === undefined) return undefined;
        return {
          ts: Time.fromRaw(row.ts),
          dur: Duration.fromRaw(row.dur),
          rawId: row.rawId,
        };
      },
      async findAdjacentEvent(eventId, direction) {
        const windowFunc = direction === 'next' ? 'LEAD' : 'LAG';
        const res = await trace.engine.query(`
          WITH cte AS (
            SELECT
              id,
              ${windowFunc}(id) OVER (ORDER BY ts, id) AS adjacentId
            FROM (${TOP_LEVEL_SCROLL_SQL})
          )
          SELECT adjacentId FROM cte WHERE id = ${eventId}
        `);
        const adjacentId = res.maybeFirstRow({
          adjacentId: NUM_NULL,
        })?.adjacentId;
        return adjacentId ?? undefined;
      },
      detailsPanel(sel) {
        const rawId =
          'rawId' in sel && typeof sel.rawId === 'bigint'
            ? sel.rawId
            : BigInt(sel.eventId);
        return new ScrollDetailsPanel(trace, rawId);
      },
    }),
  );
}
