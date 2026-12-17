// Copyright (C) 2025 The Android Open Source Project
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

import m from 'mithril';
import {z} from 'zod';
import {HSLColor} from '../../base/color';
import {clamp} from '../../base/math_utils';
import {Duration, type duration, Time, type time} from '../../base/time';
import {makeColorScheme} from '../../components/colorizer';
import {SliceTrack} from '../../components/tracks/slice_track';
import {DurationWidget} from '../../components/widgets/duration';
import {Timestamp} from '../../components/widgets/timestamp';
import type {TrackEventDetailsPanel} from '../../public/details_panel';
import type {Trace} from '../../public/trace';
import {
  defineTrackComponent,
  defineTrackRendererId,
  type TrackComponentInstance,
} from '../../public/track';
import {SourceDataset} from '../../trace_processor/dataset';
import {LONG, NUM, NUM_NULL, STR} from '../../trace_processor/query_result';
import {Section} from '../../widgets/section';
import {Tree, TreeNode} from '../../widgets/tree';

export const FLAT_COLORED_DURATION_TRACK_PARAMS_SCHEMA = z.object({
  sqlSrc: z.string(),
});

export type FlatColoredDurationTrackParams = z.infer<
  typeof FLAT_COLORED_DURATION_TRACK_PARAMS_SCHEMA
>;

export const FLAT_COLORED_DURATION_TRACK_RENDERER = defineTrackRendererId(
  'org.chromium.ChromeScrollJank.FlatColoredDurationTrack',
  FLAT_COLORED_DURATION_TRACK_PARAMS_SCHEMA,
);

function buildSql(sqlSrc: string): string {
  return `
    SELECT
      id,
      ts,
      dur,
      printf('%.3fms', dur / 1e6) AS name,
      0 as depth
    FROM (${sqlSrc})
  `;
}

function createDurationDetailsPanel(
  trace: Trace,
  id: number,
  ts: time,
  dur: duration,
): TrackEventDetailsPanel {
  return {
    render() {
      return m(
        Section,
        {title: 'Details'},
        m(
          Tree,
          m(TreeNode, {
            left: 'ID',
            right: id,
          }),
          m(TreeNode, {
            left: 'Timestamp',
            right: m(Timestamp, {trace, ts}),
          }),
          m(TreeNode, {
            left: 'Duration',
            right: m(DurationWidget, {trace, dur}),
          }),
          // TODO: Consider adding a link to the original event.
        ),
      );
    },
  };
}

/*
  This is a custom track which displays the intervals between uniform events
  and colors the durations based on the duration of the interval, focusing
  on the [4ms, 32ms] range.
*/
export function registerFlatColoredDurationTrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(FLAT_COLORED_DURATION_TRACK_RENDERER.id) !==
    undefined
  ) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<FlatColoredDurationTrackParams>({
      id: FLAT_COLORED_DURATION_TRACK_RENDERER.id,
      schema: FLAT_COLORED_DURATION_TRACK_PARAMS_SCHEMA,
      createInstance: ({
        trackKey,
      }): TrackComponentInstance<FlatColoredDurationTrackParams> => {
        let currentParams: FlatColoredDurationTrackParams | undefined;

        const sliceTrack = SliceTrack.create({
          trace,
          uri: trackKey,
          dataset: () =>
            new SourceDataset({
              schema: {
                id: NUM,
                ts: LONG,
                dur: LONG,
                name: STR,
                depth: NUM,
              },
              src: buildSql(currentParams?.sqlSrc ?? ''),
            }),
          colorizer: (row) => {
            // Use the log2 of the duration in ms as the value, as we want to
            // focus on differentiating between 4ms, 8ms, 16ms and 32ms values.
            const rawValue = Math.log2(Math.max(Number(row.dur) / 1e6, 1));
            // Normalise this to [0, 5] range.
            const value = clamp(rawValue, 1, 6) - 1;
            // 60 offset in hue forces the colors to be visually distinct.
            return makeColorScheme(new HSLColor([60 * value, 80, 70]));
          },
          detailsPanel: (row) =>
            createDurationDetailsPanel(
              trace,
              row.id,
              Time.fromRaw(row.ts),
              Duration.fromRaw(row.dur),
            ),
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
          SELECT ts, dur
          FROM (${buildSql(params.sqlSrc)})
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
        const windowFunc = direction === 'next' ? 'LEAD' : 'LAG';
        const res = await trace.engine.query(`
          WITH cte AS (
            SELECT
              id,
              ${windowFunc}(id) OVER (ORDER BY ts, id) AS adjacentId
            FROM (${buildSql(params.sqlSrc)})
          )
          SELECT adjacentId FROM cte WHERE id = ${eventId}
        `);
        const adjacentId = res.maybeFirstRow({
          adjacentId: NUM_NULL,
        })?.adjacentId;
        return adjacentId ?? undefined;
      },
      detailsPanel(sel) {
        return createDurationDetailsPanel(
          trace,
          sel.eventId,
          sel.ts,
          sel.dur ?? Duration.ZERO,
        );
      },
    }),
  );
}
