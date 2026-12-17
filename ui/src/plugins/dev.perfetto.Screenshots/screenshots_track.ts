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

import m from 'mithril';
import {z} from 'zod';
import {AsyncMemo} from '../../base/async_memo';
import {Duration, Time} from '../../base/time';
import {materialColorScheme} from '../../components/colorizer';
import {SliceTrack} from '../../components/tracks/slice_track';
import type {Trace} from '../../public/trace';
import {
  defineTrackComponent,
  defineTrackRendererId,
  type TrackComponentInstance,
} from '../../public/track';
import {SourceDataset} from '../../trace_processor/dataset';
import {LONG, NUM, NUM_NULL, STR} from '../../trace_processor/query_result';
import {ScreenshotDetailsPanel} from './screenshot_panel';

export const SCREENSHOTS_TRACK_PARAMS_SCHEMA = z.object({});

export type ScreenshotsTrackParams = z.infer<
  typeof SCREENSHOTS_TRACK_PARAMS_SCHEMA
>;

export const SCREENSHOTS_TRACK_RENDERER = defineTrackRendererId(
  'dev.perfetto.ScreenshotsTrack',
  SCREENSHOTS_TRACK_PARAMS_SCHEMA,
);

export function registerScreenshotsTrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(SCREENSHOTS_TRACK_RENDERER.id) !== undefined
  ) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<ScreenshotsTrackParams>({
      id: SCREENSHOTS_TRACK_RENDERER.id,
      schema: SCREENSHOTS_TRACK_PARAMS_SCHEMA,
      createInstance: ({
        trackKey,
      }): TrackComponentInstance<ScreenshotsTrackParams> => {
        const sliceTrack = createScreenshotsTrack(trace, trackKey);

        return {
          render(ctx) {
            return sliceTrack.render(ctx);
          },
          getHeight() {
            return sliceTrack.getHeight();
          },
          getSliceVerticalBounds(depth) {
            return sliceTrack.getSliceVerticalBounds(depth);
          },
          getTrackShellButtons() {
            return sliceTrack.getTrackShellButtons();
          },
          onMouseMove(event) {
            sliceTrack.onMouseMove(event);
          },
          onMouseClick(event) {
            return sliceTrack.onMouseClick(event);
          },
          onMouseDoubleClick(event) {
            return sliceTrack.onMouseDoubleClick(event);
          },
          onMouseOut() {
            sliceTrack.onMouseOut();
          },
          renderTooltip() {
            return sliceTrack.renderTooltip();
          },
          getSnapPoint(targetTime, thresholdPx, timescale) {
            return sliceTrack.getSnapPoint(targetTime, thresholdPx, timescale);
          },
          [Symbol.dispose]() {
            sliceTrack[Symbol.dispose]();
          },
        };
      },
      async resolveEventBounds(eventId) {
        const res = await trace.engine.query(`
          SELECT ts FROM android_screenshots WHERE id = ${eventId}
        `);
        const row = res.maybeFirstRow({ts: LONG});
        if (row === undefined) return undefined;
        return {ts: Time.fromRaw(row.ts), dur: Duration.fromRaw(-1n)};
      },
      async findAdjacentEvent(eventId, direction) {
        const windowFunc = direction === 'next' ? 'LEAD' : 'LAG';
        const res = await trace.engine.query(`
          WITH cte AS (
            SELECT
              id,
              ${windowFunc}(id) OVER (ORDER BY ts, id) AS adjacentId
            FROM android_screenshots
          )
          SELECT adjacentId FROM cte WHERE id = ${eventId}
        `);
        return (
          res.maybeFirstRow({adjacentId: NUM_NULL})?.adjacentId ?? undefined
        );
      },
      detailsPanel() {
        return new ScreenshotDetailsPanel(trace.engine);
      },
    }),
  );
}

export function createScreenshotsTrack(trace: Trace, uri: string) {
  const imageSlot = new AsyncMemo<string>();

  // Screenshot slices are instants (0 dur), but we want the tooltip to show up
  // not only when hovering over the instant event exactly, but also when
  // hovering the area to the right of it, up until the next screenshot.
  //
  // To achieve this, we set dur to -1 and force depth to 0, which renders the
  // slices as incomplete slices: a rect from the screenshot timestamp up until
  // the timestamp of the following screenshot, fading out to the right. The
  // fade indicates that the screenshot is correct at the start of the slice and
  // is simply extrapolated towards the end, as opposed to a fully opaque slice
  // which would imply homogeneity across the entire span.
  //
  // ROW_NUMBER() gives each slice a monotonically increasing name, which is
  // also used for colorization so adjacent slices get contrasting colors.
  //
  // Note: we could use `COALESCE(LEAD(ts) OVER (ORDER BY ts) - ts, -1) AS dur`
  // for solid rectangles instead of fading ones.
  const query = `
    SELECT
      id,
      ts,
      '📷 ' || CAST(ROW_NUMBER() OVER (ORDER BY ts) AS TEXT) AS name,
      -1 AS dur,
      0 AS depth
    FROM android_screenshots
  `;
  return SliceTrack.create({
    trace,
    uri,
    dataset: new SourceDataset({
      schema: {
        id: NUM,
        ts: LONG,
        dur: LONG,
        name: STR,
        depth: NUM,
      },
      src: query,
    }),
    detailsPanel: () => {
      return new ScreenshotDetailsPanel(trace.engine);
    },
    colorizer: (row) => {
      return materialColorScheme(row.name);
    },
    tooltip: (data) => {
      const screenshot = imageSlot.use({
        key: {id: data.id},
        retainOn: ['id'],
        compute: async () => {
          const result = await trace.engine.query(`
            select extract_arg(arg_set_id, 'screenshot.jpg_image') as image_data
            from slice
            where id = ${data.id}
          `);
          const row = result.firstRow({image_data: STR});
          return row.image_data;
        },
      });

      if (screenshot.data) {
        return [
          m('img.pf-screenshot-tooltip__img', {
            src: 'data:image/png;base64, ' + screenshot.data,
          }),
        ];
      } else {
        return 'Loading...';
      }
    },
  });
}
