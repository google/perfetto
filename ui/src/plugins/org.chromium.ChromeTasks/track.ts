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
import {escapeSearchQuery} from '../../trace_processor/query_utils';
import {ChromeTasksDetailsPanel} from './details';

export const CHROME_TASKS_TRACK_PARAMS_SCHEMA = z.object({
  utid: z.number(),
});

export type ChromeTasksTrackParams = z.infer<
  typeof CHROME_TASKS_TRACK_PARAMS_SCHEMA
>;

export const CHROME_TASKS_TRACK_RENDERER = defineTrackRendererId(
  'org.chromium.ChromeTasks.Track',
  CHROME_TASKS_TRACK_PARAMS_SCHEMA,
);

export function registerChromeTasksTrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(CHROME_TASKS_TRACK_RENDERER.id) !== undefined
  ) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<ChromeTasksTrackParams>({
      id: CHROME_TASKS_TRACK_RENDERER.id,
      schema: CHROME_TASKS_TRACK_PARAMS_SCHEMA,
      createInstance: ({
        trackKey,
      }): TrackComponentInstance<ChromeTasksTrackParams> => {
        let currentParams: ChromeTasksTrackParams | undefined;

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
              },
              src: 'chrome_tasks',
              filter: {
                col: 'utid',
                eq: currentParams?.utid ?? -1,
              },
            }),
          detailsPanel: (row) => new ChromeTasksDetailsPanel(trace, row.id),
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
          FROM chrome_tasks
          WHERE id = ${eventId} AND utid = ${params.utid}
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
            FROM chrome_tasks
            WHERE utid = ${params.utid}
          )
          SELECT adjacentId FROM cte WHERE id = ${eventId}
        `);
        const adjacentId = res.maybeFirstRow({
          adjacentId: NUM_NULL,
        })?.adjacentId;
        return adjacentId ?? undefined;
      },
      detailsPanel(sel) {
        return new ChromeTasksDetailsPanel(trace, sel.eventId);
      },
    }),
  );

  trace.search?.registerNodeSearchProvider({
    name: 'Chrome Tasks tracks',
    async search(nodes, searchTerm, engine) {
      const trackKeyByUtid = new Map<number, string>();
      for (const node of nodes) {
        const params = node.getRendererParams(CHROME_TASKS_TRACK_RENDERER);
        if (params !== undefined) {
          trackKeyByUtid.set(params.utid, node.key);
        }
      }
      if (trackKeyByUtid.size === 0) return [];

      const utids = Array.from(trackKeyByUtid.keys()).join(',');
      const searchLiteral = escapeSearchQuery(searchTerm);
      const res = await engine.query(`
        SELECT id, ts, utid
        FROM chrome_tasks
        WHERE utid IN (${utids}) AND name GLOB ${searchLiteral}
        ORDER BY ts
      `);
      const matches = [];
      const it = res.iter({id: NUM, ts: LONG, utid: NUM});
      for (; it.valid(); it.next()) {
        const trackKey = trackKeyByUtid.get(it.utid);
        if (trackKey !== undefined) {
          matches.push({
            eventId: it.id,
            ts: Time.fromRaw(it.ts),
            trackKey,
          });
        }
      }
      return matches;
    },
  });
}
