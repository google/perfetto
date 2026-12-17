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
import {Time} from '../../base/time';
import {
  type ChartHeightSize,
  chartSizeDescriptor,
  CounterTrack,
  type CounterTrackAttrs,
  yDisplayDescriptor,
  type YMode,
  yModeDescriptor,
  type YRange,
  yRangeRoundingDescriptor,
  yRangeSettingDescriptor,
} from '../../components/tracks/counter_track';
import {QUERY_COUNTER_CHART_HEIGHT_SCHEMA} from '../../components/tracks/query_counter_track';
import type {TrackEventDetails} from '../../public/selection';
import type {Trace} from '../../public/trace';
import {
  defineTrackComponent,
  defineTrackParamSetting,
  defineTrackRendererId,
  type TrackComponentInstance,
  type TrackMouseEvent,
} from '../../public/track';
import {LONG, LONG_NULL, NUM} from '../../trace_processor/query_result';
import {CounterDetailsPanel} from './counter_details_panel';
import {COUNTER_TRACK_SCHEMAS} from './counter_tracks';

export const TP_COUNTER_TRACK_PARAMS_SCHEMA = z.object({
  trackId: z.number(),
  trackName: z.string(),
  rootTable: z.string().optional(),
  sqlSource: z.string().optional(),
  unit: z.string().optional(),
  rateUnit: z.string().optional(),
  yMode: z.enum(['value', 'delta', 'rate']).optional(),
  yRange: z.enum(['all', 'viewport']).optional(),
  yDisplay: z.enum(['zero', 'minmax', 'log']).optional(),
  yRangeRounding: z.enum(['strict', 'human_readable']).optional(),
  chartHeightSize: QUERY_COUNTER_CHART_HEIGHT_SCHEMA.optional(),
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

export function registerTraceProcessorCounterTrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(TP_COUNTER_TRACK_RENDERER.id) !== undefined
  ) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<TraceProcessorCounterTrackParams>({
      id: TP_COUNTER_TRACK_RENDERER.id,
      schema: TP_COUNTER_TRACK_PARAMS_SCHEMA,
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
      settings: [
        defineTrackParamSetting({
          descriptor: yModeDescriptor,
          getValue: (p: TraceProcessorCounterTrackParams): YMode =>
            p.yMode ?? 'value',
          setValue: (p, yMode) => ({...p, yMode}),
        }),
        defineTrackParamSetting({
          descriptor: yRangeSettingDescriptor,
          getValue: (p: TraceProcessorCounterTrackParams): YRange =>
            p.yRange ?? 'all',
          setValue: (p, yRange) => ({...p, yRange}),
        }),
        defineTrackParamSetting({
          descriptor: yDisplayDescriptor,
          getValue: (
            p: TraceProcessorCounterTrackParams,
          ): 'zero' | 'minmax' | 'log' => p.yDisplay ?? 'zero',
          setValue: (p, yDisplay) => ({...p, yDisplay}),
        }),
        defineTrackParamSetting({
          descriptor: yRangeRoundingDescriptor,
          getValue: (
            p: TraceProcessorCounterTrackParams,
          ): 'strict' | 'human_readable' =>
            p.yRangeRounding ?? 'human_readable',
          setValue: (p, yRangeRounding) => ({...p, yRangeRounding}),
        }),
        defineTrackParamSetting({
          descriptor: chartSizeDescriptor,
          getValue: (p: TraceProcessorCounterTrackParams): ChartHeightSize =>
            p.chartHeightSize ?? 1,
          setValue: (p, chartHeightSize) => ({...p, chartHeightSize}),
        }),
      ],
      createInstance: ({
        trackKey,
      }): TrackComponentInstance<TraceProcessorCounterTrackParams> => {
        let track: TraceProcessorCounterTrack | undefined;

        const syncTrack = (
          params: TraceProcessorCounterTrackParams,
        ): TraceProcessorCounterTrack => {
          if (track === undefined) {
            track = new TraceProcessorCounterTrack({
              trace,
              uri: trackKey,
              trackId: params.trackId,
              trackName: params.trackName,
              rootTable: params.rootTable,
              sqlSource: params.sqlSource,
              unit: params.unit,
              rateUnit: params.rateUnit,
              yMode: params.yMode,
              yRange: params.yRange,
              yDisplay: params.yDisplay,
              yRangeRounding: params.yRangeRounding,
              chartHeightSize: params.chartHeightSize,
              yOverrideMinimum: params.yOverrideMinimum,
              yOverrideMaximum: params.yOverrideMaximum,
              yRangeSharingKey: params.yRangeSharingKey,
            });
          } else {
            track.setDisplayOptions({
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
            });
          }
          return track;
        };

        return {
          render(ctx, params) {
            return syncTrack(params).render(ctx);
          },
          getHeight(params) {
            return syncTrack(params).getHeight();
          },
          onMouseMove(event, params) {
            syncTrack(params).onMouseMove(event);
          },
          onMouseClick(event, params) {
            return syncTrack(params).onMouseClick(event);
          },
          onMouseOut(params) {
            syncTrack(params).onMouseOut();
          },
          renderTooltip(params) {
            return syncTrack(params).renderTooltip();
          },
          [Symbol.dispose]() {
            track?.[Symbol.dispose]();
          },
        };
      },
      async resolveEventBounds(eventId, params) {
        const rootTable = params.rootTable ?? 'counter';
        const query = `
          WITH CTE AS (
            SELECT
              id,
              ts as leftTs
            FROM ${rootTable}
            WHERE track_id = ${params.trackId} AND id = ${eventId}
          )
          SELECT
            *,
            (
              SELECT
                ts
              FROM ${rootTable}
              WHERE track_id = ${params.trackId} AND ts > leftTs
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
          row.rightTs !== null ? Time.fromRaw(row.rightTs) : leftTs;
        return {ts: leftTs, dur: rightTs - leftTs};
      },
      detailsPanel(_sel, params) {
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
    }),
  );
}

export interface TraceProcessorCounterTrackAttrs extends Omit<
  CounterTrackAttrs,
  'sqlSource'
> {
  /** The trace processor track id. */
  readonly trackId: number;

  /** The display name of the track. */
  readonly trackName: string;

  /** The root table to query. Defaults to 'counter'. */
  readonly rootTable?: string;

  /**
   * SQL source selecting the necessary data.
   * If omitted, defaults to selecting from rootTable where track_id = trackId.
   */
  readonly sqlSource?: string;
}

export class TraceProcessorCounterTrack extends CounterTrack {
  protected readonly trackId: number;
  protected readonly trackName: string;
  protected readonly rootTable: string;

  constructor(attrs: TraceProcessorCounterTrackAttrs) {
    const {trackId, trackName, rootTable = 'counter', sqlSource} = attrs;
    const resolvedSqlSource =
      sqlSource ??
      `
      select id, ts, value, arg_set_id
      from ${rootTable}
      where track_id = ${trackId}
    `;
    super({...attrs, sqlSource: resolvedSqlSource});
    this.trackId = trackId;
    this.trackName = trackName;
    this.rootTable = rootTable;
  }

  onMouseClick({x, timescale}: TrackMouseEvent): boolean {
    const time = timescale.pxToHpTime(x).toTime('floor');

    const query = `
      select
        id
      from ${this.rootTable}
      where
        track_id = ${this.trackId}
        and ts < ${time}
      order by ts DESC
      limit 1
    `;

    this.engine.query(query).then((result) => {
      const it = result.iter({
        id: NUM,
      });
      if (!it.valid()) {
        return;
      }
      const id = it.id;
      this.trace.selection.selectTrackEvent(this.uri, id);
    });

    return true;
  }

  // We must define this here instead of in `CounterTrack` because
  // `CounterTrack` does not require the query to have an id column. Here,
  // however, we make the assumption that `rootTable` has an id column, as we
  // need it ot make selections in `onMouseClick` above. Whether or not we
  // SHOULD assume `rootTable` has an id column is another matter...
  async getSelectionDetails(id: number): Promise<TrackEventDetails> {
    const query = `
      WITH CTE AS (
        SELECT
          id,
          ts as leftTs
        FROM ${this.rootTable}
        WHERE track_id = ${this.trackId} AND id = ${id}
      )
      SELECT
        *,
        (
          SELECT
            ts
          FROM ${this.rootTable}
          WHERE track_id = ${this.trackId} AND ts > leftTs
          ORDER BY ts ASC
          LIMIT 1
        ) as rightTs
      FROM CTE
    `;

    const counter = await this.engine.query(query);
    const row = counter.iter({
      leftTs: LONG,
      rightTs: LONG_NULL,
    });
    const leftTs = Time.fromRaw(row.leftTs);
    const rightTs = row.rightTs !== null ? Time.fromRaw(row.rightTs) : leftTs;
    const duration = rightTs - leftTs;
    return {ts: leftTs, dur: duration};
  }

  detailsPanel() {
    return new CounterDetailsPanel(
      this.trace,
      this.trackName,
      this.unit,
      this.rateUnit,
      this.sqlSource,
    );
  }
}
