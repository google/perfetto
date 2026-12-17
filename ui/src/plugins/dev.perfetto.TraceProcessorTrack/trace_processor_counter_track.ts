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
  COUNTER_DISPLAY_PARAMS_SCHEMA,
  counterDisplayParamSettings,
  CounterTrack,
  type CounterTrackAttrs,
} from '../../components/tracks/counter_track';
import type {TrackEventDetails} from '../../public/selection';
import type {Trace} from '../../public/trace';
import {
  defineTrackComponent,
  defineTrackRendererId,
  type TrackComponentInstance,
  type TrackMouseEvent,
} from '../../public/track';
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
      settings: counterDisplayParamSettings<TraceProcessorCounterTrackParams>(),
      createInstance: (
        {trackKey},
        initialParams,
      ): TrackComponentInstance<TraceProcessorCounterTrackParams> => {
        const track = new TraceProcessorCounterTrack({
          trace,
          uri: trackKey,
          trackId: initialParams.trackId,
          trackName: initialParams.trackName,
          rootTable: initialParams.rootTable,
          sqlSource: initialParams.sqlSource,
          unit: initialParams.unit,
          rateUnit: initialParams.rateUnit,
          yMode: initialParams.yMode,
          yRange: initialParams.yRange,
          yDisplay: initialParams.yDisplay,
          yRangeRounding: initialParams.yRangeRounding,
          chartHeightSize: initialParams.chartHeightSize,
          yOverrideMinimum: initialParams.yOverrideMinimum,
          yOverrideMaximum: initialParams.yOverrideMaximum,
          yRangeSharingKey: initialParams.yRangeSharingKey,
        });

        const syncDisplayOptions = (
          params: TraceProcessorCounterTrackParams,
        ) => {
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
        };

        return {
          render(ctx, params) {
            syncDisplayOptions(params);
            return track.render(ctx);
          },
          getHeight(params) {
            syncDisplayOptions(params);
            return track.getHeight();
          },
          onMouseMove(event, _params) {
            track.onMouseMove(event);
          },
          onMouseClick(event, _params) {
            return track.onMouseClick(event);
          },
          onMouseOut(_params) {
            track.onMouseOut();
          },
          renderTooltip(_params) {
            return track.renderTooltip();
          },
          [Symbol.dispose]() {
            track[Symbol.dispose]();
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
