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
import {type time, Time} from '../../base/time';
import {
  COUNTER_DISPLAY_PARAMS_SCHEMA,
  counterDisplayParamSettings,
  CounterTrack,
} from '../../components/tracks/counter_track';
import type {TrackEventDetails} from '../../public/selection';
import type {Trace} from '../../public/trace';
import {defineTrackRendererId, type TrackMouseEvent} from '../../public/track';
import {LONG, LONG_NULL, NUM} from '../../trace_processor/query_result';
import {CounterDetailsPanel} from './counter_details_panel';
import {COUNTER_TRACK_SCHEMAS} from './counter_tracks';

export const TP_COUNTER_TRACK_PARAMS_SCHEMA =
  COUNTER_DISPLAY_PARAMS_SCHEMA.extend({
    trackId: z.number(),
    trackName: z.string(),
    rootTable: z.string().optional(),
    sqlSource: z.string().optional(),
    unit: z.string().optional(),
    rateUnit: z.string().optional(),
    yOverrideMinimum: z.number().optional(),
    yOverrideMaximum: z.number().optional(),
    yRangeSharingKey: z.string().optional(),
    description: z.string().optional(),
    schemaType: z.string().optional(),
  });

export type TraceProcessorCounterTrackParams = z.infer<
  typeof TP_COUNTER_TRACK_PARAMS_SCHEMA
>;

export const TP_COUNTER_TRACK_RENDERER = defineTrackRendererId(
  'dev.perfetto.TraceProcessorCounterTrack',
  TP_COUNTER_TRACK_PARAMS_SCHEMA,
);

const counterSchemaByType = new Map(
  COUNTER_TRACK_SCHEMAS.map((s) => [s.type, s]),
);

function resolveCounterSqlSource(params: TraceProcessorCounterTrackParams) {
  const rootTable = params.rootTable ?? 'counter';
  return (
    params.sqlSource ??
    `
      select id, ts, value, arg_set_id
      from ${rootTable}
      where track_id = ${params.trackId}
    `
  );
}

export function handleTpCounterClick(
  trace: Trace,
  trackKey: string,
  {x, timescale}: TrackMouseEvent,
  trackId: number,
  rootTable = 'counter',
): boolean {
  const time = timescale.pxToHpTime(x).toTime('floor');

  const query = `
    select
      id
    from ${rootTable}
    where
      track_id = ${trackId}
      and ts < ${time}
    order by ts DESC
    limit 1
  `;

  trace.engine.query(query).then((result) => {
    const it = result.iter({
      id: NUM,
    });
    if (!it.valid()) {
      return;
    }
    trace.selection.selectTrackEvent(trackKey, it.id);
  });

  return true;
}

export async function resolveTpCounterEventBounds(
  trace: Trace,
  eventId: number,
  trackId: number,
  rootTable = 'counter',
  fallbackEndTs?: time,
): Promise<TrackEventDetails | undefined> {
  const query = `
    WITH CTE AS (
      SELECT
        id,
        ts as leftTs
      FROM ${rootTable}
      WHERE track_id = ${trackId} AND id = ${eventId}
    )
    SELECT
      *,
      (
        SELECT
          ts
        FROM ${rootTable}
        WHERE track_id = ${trackId} AND ts > leftTs
        ORDER BY ts ASC
        LIMIT 1
      ) as rightTs
    FROM CTE
  `;
  const counter = await trace.engine.query(query);
  const row = counter.maybeFirstRow({
    leftTs: LONG,
    rightTs: LONG_NULL,
  });
  if (row === undefined) return undefined;
  const leftTs = Time.fromRaw(row.leftTs);
  const rightTs =
    row.rightTs !== null
      ? Time.fromRaw(row.rightTs)
      : (fallbackEndTs ?? leftTs);
  return {ts: leftTs, dur: Time.sub(rightTs, leftTs)};
}

export function registerTraceProcessorCounterTrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(TP_COUNTER_TRACK_RENDERER.id) !== undefined
  ) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    CounterTrack.defineComponent<TraceProcessorCounterTrackParams>({
      id: TP_COUNTER_TRACK_RENDERER.id,
      schema: TP_COUNTER_TRACK_PARAMS_SCHEMA,
      trace,
      description: (params) => {
        const schema =
          params.schemaType !== undefined
            ? counterSchemaByType.get(params.schemaType)
            : undefined;
        const renderer = schema?.description?.({
          name: params.trackName,
          description: params.description,
        });
        if (renderer !== undefined) {
          return renderer();
        }
        return params.description;
      },
      settings: counterDisplayParamSettings<TraceProcessorCounterTrackParams>(),
      sqlSource: (params) => resolveCounterSqlSource(params),
      options: (params) => ({
        yMode: params.yMode ?? 'value',
        yRange: params.yRange ?? 'all',
        yDisplay: params.yDisplay ?? 'zero',
        yRangeRounding: params.yRangeRounding ?? 'human_readable',
        chartHeightSize: params.chartHeightSize ?? 1,
        unit: params.unit,
        rateUnit: params.rateUnit,
        yOverrideMinimum: params.yOverrideMinimum,
        yOverrideMaximum: params.yOverrideMaximum,
        yRangeSharingKey: params.yRangeSharingKey,
      }),
      onMouseClick: (event, params, trackKey) =>
        handleTpCounterClick(
          trace,
          trackKey,
          event,
          params.trackId,
          params.rootTable ?? 'counter',
        ),
      resolveEventBounds: (eventId, params) =>
        resolveTpCounterEventBounds(
          trace,
          eventId,
          params.trackId,
          params.rootTable ?? 'counter',
        ),
    }),
  );

  trace.selection.registerTrackEventDetailsPanel({
    id: 'dev.perfetto.TpCounterDetails',
    name: 'Counter Details',
    priority: 0,
    create(_sel, node) {
      const params = node.getRendererParams(TP_COUNTER_TRACK_RENDERER);
      if (params === undefined) return undefined;
      const unit = params.unit ?? '';
      const rateUnit = params.rateUnit ?? `\u0394${unit}/s`;
      return new CounterDetailsPanel(
        trace,
        params.trackName,
        unit,
        rateUnit,
        resolveCounterSqlSource(params),
      );
    },
  });
}
