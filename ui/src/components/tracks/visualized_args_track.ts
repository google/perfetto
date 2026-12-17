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
import {BigintMath} from '../../base/bigint_math';
import {clamp} from '../../base/math_utils';
import {Icons} from '../../base/semantic_icons';
import {sqliteString} from '../../base/string_utils';
import {Duration, Time} from '../../base/time';
import type {Trace} from '../../public/trace';
import {
  defineTrackComponent,
  defineTrackRendererId,
  type TrackComponentInstance,
} from '../../public/track';
import {SourceDataset} from '../../trace_processor/dataset';
import {
  LONG,
  LONG_NULL,
  NUM,
  NUM_NULL,
  STR,
} from '../../trace_processor/query_result';
import {Button} from '../../widgets/button';
import {ThreadSliceDetailsPanel} from '../details/thread_slice_details_tab';
import {SliceTrack} from './slice_track';

export const VISUALIZED_ARGS_TRACK_PARAMS_SCHEMA = z.object({
  trackId: z.number(),
  argName: z.string(),
});

export type VisualizedArgsTrackParams = z.infer<
  typeof VISUALIZED_ARGS_TRACK_PARAMS_SCHEMA
>;

export const VISUALIZED_ARGS_TRACK_RENDERER = defineTrackRendererId(
  'dev.perfetto.VisualizedArgsTrack',
  VISUALIZED_ARGS_TRACK_PARAMS_SCHEMA,
);

function removeVisualizedArgsTracksForArg(trace: Trace, argName: string): void {
  const toRemove = [];
  for (const ws of trace.workspaces.all) {
    for (const node of ws.flatTracks) {
      const params = node.getRendererParams(VISUALIZED_ARGS_TRACK_RENDERER);
      if (params?.argName === argName) {
        toRemove.push(node);
      }
    }
  }
  for (const node of toRemove) {
    node.remove();
  }
}

function buildVisualizedArgsDataset(params: VisualizedArgsTrackParams) {
  return new SourceDataset({
    schema: {
      id: NUM,
      ts: LONG,
      dur: LONG,
      name: STR,
      track_id: LONG,
      thread_dur: LONG_NULL,
    },
    src: `
      select s.id, s.ts, s.dur, args.display_value as name, s.track_id, s.thread_dur
      from slice s
      join args using (arg_set_id)
      where args.key = ${sqliteString(params.argName)}
    `,
    filter: {
      col: 'track_id',
      eq: params.trackId,
    },
  });
}

/**
 * Registers the reusable `VISUALIZED_ARGS_TRACK_RENDERER` TrackComponent on
 * `trace`. Registered automatically by core during trace load; safe to call
 * multiple times on the same trace.
 */
export function registerVisualizedArgsTrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(VISUALIZED_ARGS_TRACK_RENDERER.id) !==
    undefined
  ) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<VisualizedArgsTrackParams>({
      id: VISUALIZED_ARGS_TRACK_RENDERER.id,
      schema: VISUALIZED_ARGS_TRACK_PARAMS_SCHEMA,
      createInstance: ({
        trackKey,
      }): TrackComponentInstance<VisualizedArgsTrackParams> => {
        let currentParams: VisualizedArgsTrackParams | undefined;

        const sliceTrack = SliceTrack.create({
          trace,
          uri: trackKey,
          dataset: () =>
            buildVisualizedArgsDataset(
              currentParams ?? {trackId: -1, argName: ''},
            ),
          detailsPanel: () => new ThreadSliceDetailsPanel(trace),
          fillRatio: (row) => {
            if (row.dur > 0n && row.thread_dur !== null) {
              return clamp(BigintMath.ratio(row.thread_dur, row.dur), 0, 1);
            }
            return 1;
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
          getTrackShellButtons(params) {
            return m(Button, {
              onclick: () =>
                removeVisualizedArgsTracksForArg(trace, params.argName),
              icon: Icons.Close,
              title: 'Close all visualised args tracks for this arg',
              compact: true,
            });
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
          SELECT s.ts, s.dur
          FROM slice s
          JOIN args USING (arg_set_id)
          WHERE args.key = ${sqliteString(params.argName)}
            AND s.track_id = ${params.trackId}
            AND s.id = ${eventId}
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
              s.id,
              ${windowFunc}(s.id) OVER (ORDER BY s.ts, s.id) AS adjacentId
            FROM slice s
            JOIN args USING (arg_set_id)
            WHERE args.key = ${sqliteString(params.argName)}
              AND s.track_id = ${params.trackId}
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
