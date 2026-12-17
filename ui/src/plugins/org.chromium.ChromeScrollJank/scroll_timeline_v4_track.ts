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
import type {Trace} from '../../public/trace';
import {
  defineTrackComponent,
  defineTrackRendererId,
  type TrackComponentInstance,
} from '../../public/track';
import {SourceDataset} from '../../trace_processor/dataset';
import {LONG, NUM, NUM_NULL, STR} from '../../trace_processor/query_result';
import {JANK_COLOR} from './jank_colors';
import {ScrollTimelineV4DetailsPanel} from './scroll_timeline_v4_details_panel';
import {ScrollFrameClassification} from './scroll_timeline_v4_model';
import {SCROLL_TIMELINE_V4_TRACK} from './tracks';

const INDIGO = makeColorScheme(new HSLColor([231, 48, 48]));
const GOLD = makeColorScheme(new HSLColor([48, 95, 55]));
const TANGERINE = makeColorScheme(new HSLColor([32, 100, 50]));
const DARK_GREEN = makeColorScheme(new HSLColor([120, 44, 34]));
const TEAL = makeColorScheme(new HSLColor([187, 90, 42]));

export const SCROLL_TIMELINE_V4_TRACK_PARAMS_SCHEMA = z.object({});

export type ScrollTimelineV4TrackParams = z.infer<
  typeof SCROLL_TIMELINE_V4_TRACK_PARAMS_SCHEMA
>;

export const SCROLL_TIMELINE_V4_TRACK_RENDERER = defineTrackRendererId(
  'org.chromium.ChromeScrollJank.ScrollTimelineV4Track',
  SCROLL_TIMELINE_V4_TRACK_PARAMS_SCHEMA,
);

function toColorScheme(
  classification: ScrollFrameClassification,
): ColorScheme | undefined {
  switch (classification) {
    case ScrollFrameClassification.DEFAULT:
      return INDIGO;
    case ScrollFrameClassification.JANKY:
      return JANK_COLOR;
    case ScrollFrameClassification.NON_DAMAGING:
      return GOLD;
    case ScrollFrameClassification.SYNTHETIC:
      return TANGERINE;
    case ScrollFrameClassification.FIRST_FRAME_IN_SCROLL:
      return DARK_GREEN;
    case ScrollFrameClassification.INERTIAL:
      return TEAL;
    case ScrollFrameClassification.DESCENDANT_SLICE:
      return undefined;
  }
}

export function registerScrollTimelineV4TrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(SCROLL_TIMELINE_V4_TRACK_RENDERER.id) !==
    undefined
  ) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<ScrollTimelineV4TrackParams>({
      id: SCROLL_TIMELINE_V4_TRACK_RENDERER.id,
      schema: SCROLL_TIMELINE_V4_TRACK_PARAMS_SCHEMA,
      rootTableName: SCROLL_TIMELINE_V4_TRACK.tableName,
      createInstance: ({
        trackKey,
      }): TrackComponentInstance<ScrollTimelineV4TrackParams> => {
        const sliceTrack = SliceTrack.create({
          trace,
          uri: trackKey,
          rootTableName: SCROLL_TIMELINE_V4_TRACK.tableName,
          dataset: new SourceDataset({
            src: SCROLL_TIMELINE_V4_TRACK.tableName,
            schema: {
              id: NUM,
              ts: LONG,
              dur: LONG,
              depth: NUM,
              name: STR,
              classification: NUM,
            },
          }),
          colorizer: (row) => {
            return (
              toColorScheme(row.classification) ?? getColorForSlice(row.name)
            );
          },
          detailsPanel: (row) =>
            new ScrollTimelineV4DetailsPanel(trace, row.id),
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
          FROM ${SCROLL_TIMELINE_V4_TRACK.tableName}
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
            FROM ${SCROLL_TIMELINE_V4_TRACK.tableName}
          )
          SELECT adjacentId FROM cte WHERE id = ${eventId}
        `);
        const adjacentId = res.maybeFirstRow({
          adjacentId: NUM_NULL,
        })?.adjacentId;
        return adjacentId ?? undefined;
      },
      detailsPanel(sel) {
        return new ScrollTimelineV4DetailsPanel(trace, sel.eventId);
      },
    }),
  );

  trace.selection.registerSqlSelectionResolver({
    sqlTableName: SCROLL_TIMELINE_V4_TRACK.tableName,
    async resolve(ids, nodes) {
      const node = nodes.find(
        (n) =>
          n.getRendererParams(SCROLL_TIMELINE_V4_TRACK_RENDERER) !== undefined,
      );
      if (node === undefined) return [];
      const res = await trace.engine.query(`
        SELECT id
        FROM ${SCROLL_TIMELINE_V4_TRACK.tableName}
        WHERE id IN (${ids.join(',')})
      `);
      const matches: {trackUri: string; eventId: number}[] = [];
      for (const it = res.iter({id: NUM}); it.valid(); it.next()) {
        matches.push({trackUri: node.key, eventId: it.id});
      }
      return matches;
    },
  });
}
