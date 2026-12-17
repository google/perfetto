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
import {ScrollTimelineDetailsPanel} from './scroll_timeline_details_panel';
import {ScrollUpdateClassification} from './scroll_timeline_model';
import {SCROLL_TIMELINE_TRACK} from './tracks';

const INDIGO = makeColorScheme(new HSLColor([231, 48, 48]));
const GRAY = makeColorScheme(new HSLColor([0, 0, 62]));
const DARK_GREEN = makeColorScheme(new HSLColor([120, 44, 34]));
const TEAL = makeColorScheme(new HSLColor([187, 90, 42]));

export const SCROLL_TIMELINE_TRACK_PARAMS_SCHEMA = z.object({});

export type ScrollTimelineTrackParams = z.infer<
  typeof SCROLL_TIMELINE_TRACK_PARAMS_SCHEMA
>;

export const SCROLL_TIMELINE_TRACK_RENDERER = defineTrackRendererId(
  'org.chromium.ChromeScrollJank.ScrollTimelineTrack',
  SCROLL_TIMELINE_TRACK_PARAMS_SCHEMA,
);

function toColorScheme(
  classification: ScrollUpdateClassification,
): ColorScheme | undefined {
  switch (classification) {
    case ScrollUpdateClassification.DEFAULT:
      return INDIGO;
    case ScrollUpdateClassification.JANKY:
      return JANK_COLOR;
    case ScrollUpdateClassification.COALESCED:
      return GRAY;
    case ScrollUpdateClassification.FIRST_SCROLL_UPDATE_IN_FRAME:
      return DARK_GREEN;
    case ScrollUpdateClassification.INERTIAL:
      return TEAL;
    case ScrollUpdateClassification.STEP:
      return undefined;
  }
}

export function registerScrollTimelineTrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(SCROLL_TIMELINE_TRACK_RENDERER.id) !==
    undefined
  ) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<ScrollTimelineTrackParams>({
      id: SCROLL_TIMELINE_TRACK_RENDERER.id,
      schema: SCROLL_TIMELINE_TRACK_PARAMS_SCHEMA,
      rootTableName: SCROLL_TIMELINE_TRACK.tableName,
      createInstance: ({
        trackKey,
      }): TrackComponentInstance<ScrollTimelineTrackParams> => {
        const sliceTrack = SliceTrack.create({
          trace,
          uri: trackKey,
          rootTableName: SCROLL_TIMELINE_TRACK.tableName,
          dataset: new SourceDataset({
            src: SCROLL_TIMELINE_TRACK.tableName,
            schema: {
              id: NUM,
              ts: LONG,
              dur: LONG,
              name: STR,
              classification: NUM,
              depth: NUM,
            },
          }),
          colorizer: (row) => {
            return (
              toColorScheme(row.classification) ?? getColorForSlice(row.name)
            );
          },
          detailsPanel: (row) => new ScrollTimelineDetailsPanel(trace, row.id),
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
          FROM ${SCROLL_TIMELINE_TRACK.tableName}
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
            FROM ${SCROLL_TIMELINE_TRACK.tableName}
          )
          SELECT adjacentId FROM cte WHERE id = ${eventId}
        `);
        const adjacentId = res.maybeFirstRow({
          adjacentId: NUM_NULL,
        })?.adjacentId;
        return adjacentId ?? undefined;
      },
      detailsPanel(sel) {
        return new ScrollTimelineDetailsPanel(trace, sel.eventId);
      },
    }),
  );

  trace.selection.registerSqlSelectionResolver({
    sqlTableName: SCROLL_TIMELINE_TRACK.tableName,
    async resolve(ids, nodes) {
      const node = nodes.find(
        (n) =>
          n.getRendererParams(SCROLL_TIMELINE_TRACK_RENDERER) !== undefined,
      );
      if (node === undefined) return [];
      const res = await trace.engine.query(`
        SELECT id
        FROM ${SCROLL_TIMELINE_TRACK.tableName}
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
