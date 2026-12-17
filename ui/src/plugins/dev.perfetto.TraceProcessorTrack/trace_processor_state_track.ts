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

import m from 'mithril';
import {z} from 'zod';
import {Duration, Time} from '../../base/time';
import {exists} from '../../base/utils';
import {getColorForSlice} from '../../components/colorizer';
import {SliceTrack, renderTooltip} from '../../components/tracks/slice_track';
import type {TrackEventDetailsPanel} from '../../public/details_panel';
import type {Trace} from '../../public/trace';
import {
  defineTrackComponent,
  defineTrackRendererId,
  type TrackComponentInstance,
} from '../../public/track';
import {SourceDataset} from '../../trace_processor/dataset';
import {LONG, NUM, NUM_NULL, STR_NULL} from '../../trace_processor/query_result';
import {StateDetailsPanel} from './state_details_panel';

export const TP_STATE_TRACK_PARAMS_SCHEMA = z.object({
  trackId: z.number(),
  trackName: z.string(),
});

export type TraceProcessorStateTrackParams = z.infer<
  typeof TP_STATE_TRACK_PARAMS_SCHEMA
>;

export const TP_STATE_TRACK_RENDERER = defineTrackRendererId(
  'dev.perfetto.TraceProcessorStateTrack',
  TP_STATE_TRACK_PARAMS_SCHEMA,
);

export function registerTraceProcessorStateTrackRenderer(trace: Trace): void {
  if (trace.tracks.getTrackRenderer(TP_STATE_TRACK_RENDERER.id) !== undefined) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<TraceProcessorStateTrackParams>({
      id: TP_STATE_TRACK_RENDERER.id,
      schema: TP_STATE_TRACK_PARAMS_SCHEMA,
      rootTableName: 'state',
      createInstance: ({
        trackKey,
      }): TrackComponentInstance<TraceProcessorStateTrackParams> => {
        let currentParams: TraceProcessorStateTrackParams | undefined;

        const sliceTrack = SliceTrack.create({
          trace,
          uri: trackKey,
          dataset: () =>
            new SourceDataset({
              schema,
              select: {
                id: 'id',
                ts: 'ts',
                dur: 'dur',
                depth: '0',
                value: 'value',
                category: 'category',
              },
              src: "(SELECT * FROM state WHERE value != '')",
              filter: {
                col: 'track_id',
                eq: currentParams?.trackId ?? -1,
              },
            }),
          sliceName: (row) => (row.value === null ? '[null]' : row.value),
          initialMaxDepth: 0,
          rootTableName: 'state',
          fillRatio: () => 1,
          tooltip: (slice) =>
            renderTooltip(trace, slice, {
              title: slice.title,
              extras:
                exists(slice.row.category) &&
                m('', 'Category: ', slice.row.category),
            }),
          detailsPanel: () =>
            new StateDetailsPanel(trace, currentParams?.trackName ?? ''),
          colorizer: (row) => {
            if (row.value) {
              return getColorForSlice(row.value);
            }
            return getColorForSlice(`${row.id}`);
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
          SELECT ts, dur
          FROM state
          WHERE id = ${eventId} AND track_id = ${params.trackId}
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
            FROM state
            WHERE track_id = ${params.trackId} AND value != ''
          )
          SELECT adjacentId FROM cte WHERE id = ${eventId}
        `);
        const adjacentId = res.maybeFirstRow({
          adjacentId: NUM_NULL,
        })?.adjacentId;
        return adjacentId ?? undefined;
      },
      detailsPanel(_sel, params) {
        return new StateDetailsPanel(trace, params.trackName);
      },
    }),
  );
}

export interface TraceProcessorStateTrackAttrs {
  readonly trace: Trace;
  readonly uri: string;
  readonly trackId: number;
  readonly trackName: string;
  readonly detailsPanel?: (row: {id: number}) => TrackEventDetailsPanel;
}

const schema = {
  id: NUM,
  ts: LONG,
  dur: LONG,
  value: STR_NULL,
  depth: NUM, // always 0 in SQL
  category: STR_NULL,
};

export async function createTraceProcessorStateTrack({
  trace,
  uri,
  trackId,
  trackName,
  detailsPanel,
}: TraceProcessorStateTrackAttrs) {
  return SliceTrack.create({
    trace,
    uri,
    dataset: new SourceDataset({
      schema,
      select: {
        id: 'id',
        ts: 'ts',
        dur: 'dur',
        depth: '0',
        value: 'value',
        category: 'category',
      },
      src: "(SELECT * FROM state WHERE value != '')",
      filter: {
        col: 'track_id',
        eq: trackId,
      },
    }),
    sliceName: (row) => (row.value === null ? '[null]' : row.value),
    initialMaxDepth: 0,
    rootTableName: 'state',
    fillRatio: () => 1,
    tooltip: (slice) => {
      return renderTooltip(trace, slice, {
        title: slice.title,
        extras:
          exists(slice.row.category) && m('', 'Category: ', slice.row.category),
      });
    },
    detailsPanel: detailsPanel
      ? (row) => detailsPanel(row)
      : () => new StateDetailsPanel(trace, trackName),
    colorizer: (row) => {
      if (row.value) {
        return getColorForSlice(row.value);
      }
      return getColorForSlice(`${row.id}`);
    },
  });
}
