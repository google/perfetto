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
import type {Trace} from '../../public/trace';
import {defineTrackRendererId} from '../../public/track';
import {TrackNode} from '../../public/workspace';
import {SourceDataset} from '../../trace_processor/dataset';
import {
  LONG,
  NUM,
  type SqlValue,
  STR,
  UNKNOWN,
} from '../../trace_processor/query_result';
import {escapeSearchQuery} from '../../trace_processor/query_utils';
import {
  sqlValueToReadableString,
  sqlValueToSqliteString,
  stripTrailingSemicolons,
} from '../../trace_processor/sql_utils';
import {getColorForSlice} from '../colorizer';
import {
  COUNTER_DISPLAY_PARAMS_SCHEMA,
  counterDisplayParamSettings,
  CounterTrack,
} from './counter_track';
import {
  DebugSliceTrackDetailsPanel,
  RAW_PREFIX,
} from './debug_slice_track_details_panel';
import {SliceTrack} from './slice_track';

export interface CounterColumnMapping {
  readonly ts: string;
  readonly value: string;
}

export interface SqlDataSource {
  // SQL source selecting the necessary data.
  readonly sqlSource: string;

  // Optional: Rename columns from the query result.
  // If omitted, original column names from the query are used instead.
  // The caller is responsible for ensuring that the number of items in this
  // list matches the number of columns returned by sqlSource.
  readonly columns?: ReadonlyArray<string>;
}

export interface SliceColumnMapping {
  readonly ts: string;
  readonly dur: string;
  readonly name: string;
}

/**
 * JSON-serializable representation of a TraceProcessor `SqlValue` so pivot
 * values (including 64-bit `bigint` IDs, `null`, and byte blobs) survive
 * workspace/permalink serialization without precision loss.
 */
export const SERIALIZED_SQL_VALUE_SCHEMA = z.discriminatedUnion('kind', [
  z.object({kind: z.literal('null')}),
  z.object({kind: z.literal('number'), value: z.number()}),
  z.object({kind: z.literal('bigint'), value: z.string()}),
  z.object({kind: z.literal('string'), value: z.string()}),
  z.object({kind: z.literal('bytes'), hex: z.string()}),
]);

export type SerializedSqlValue = z.infer<typeof SERIALIZED_SQL_VALUE_SCHEMA>;

export function serializeSqlValue(val: SqlValue): SerializedSqlValue {
  if (val === null) {
    return {kind: 'null'};
  }
  if (typeof val === 'number') {
    return {kind: 'number', value: val};
  }
  if (typeof val === 'bigint') {
    return {kind: 'bigint', value: val.toString()};
  }
  if (typeof val === 'string') {
    return {kind: 'string', value: val};
  }
  const hex = Array.from(val)
    .map((b) => b.toString(16).padStart(2, '0'))
    .join('');
  return {kind: 'bytes', hex};
}

export function deserializeSqlValue(serialized: SerializedSqlValue): SqlValue {
  switch (serialized.kind) {
    case 'null':
      return null;
    case 'number':
      return serialized.value;
    case 'bigint':
      return BigInt(serialized.value);
    case 'string':
      return serialized.value;
    case 'bytes': {
      const len = serialized.hex.length / 2;
      const bytes = new Uint8Array(len);
      for (let i = 0; i < len; i++) {
        bytes[i] = parseInt(serialized.hex.slice(i * 2, i * 2 + 2), 16);
      }
      return bytes;
    }
  }
}

export const DEBUG_SLICE_TRACK_PARAMS_SCHEMA = z.object({
  sqlSource: z.string(),
  dataColumns: z.array(z.string()).readonly().optional(),
  columns: z
    .object({
      ts: z.string().optional(),
      dur: z.string().optional(),
      name: z.string().optional(),
    })
    .optional(),
  rawColumns: z.array(z.string()).readonly().optional(),
  pivotColumn: z.string().optional(),
  pivotValue: SERIALIZED_SQL_VALUE_SCHEMA.optional(),
  argSetIdColumn: z.string().optional(),
  colorColumn: z.string().optional(),
});

export type DebugSliceTrackParams = z.infer<
  typeof DEBUG_SLICE_TRACK_PARAMS_SCHEMA
>;

export const DEBUG_SLICE_TRACK_RENDERER = defineTrackRendererId(
  'dev.perfetto.DebugSliceTrack',
  DEBUG_SLICE_TRACK_PARAMS_SCHEMA,
);

export const DEBUG_COUNTER_TRACK_PARAMS_SCHEMA =
  COUNTER_DISPLAY_PARAMS_SCHEMA.extend({
    sqlSource: z.string(),
    dataColumns: z.array(z.string()).readonly().optional(),
    columns: z
      .object({
        ts: z.string().optional(),
        value: z.string().optional(),
      })
      .optional(),
    pivotColumn: z.string().optional(),
    pivotValue: SERIALIZED_SQL_VALUE_SCHEMA.optional(),
  });

export type DebugCounterTrackParams = z.infer<
  typeof DEBUG_COUNTER_TRACK_PARAMS_SCHEMA
>;

export const DEBUG_COUNTER_TRACK_RENDERER = defineTrackRendererId(
  'dev.perfetto.DebugCounterTrack',
  DEBUG_COUNTER_TRACK_PARAMS_SCHEMA,
);

let debugTrackTitleCounter = 0;

function getNextTitleId(): number {
  return debugTrackTitleCounter++;
}

function buildPivotWhereClause(
  pivotColumn: string | undefined,
  pivotValue: SerializedSqlValue | undefined,
): string {
  if (pivotColumn === undefined || pivotValue === undefined) {
    return '';
  }
  const raw = deserializeSqlValue(pivotValue);
  if (raw === null) {
    return 'pivot IS NULL';
  }
  return `pivot = ${sqlValueToSqliteString(raw)}`;
}

function buildDebugSliceQuery(
  params: DebugSliceTrackParams,
  rawColumns: ReadonlyArray<string> = params.rawColumns ?? [],
): string {
  const sqlSource = stripTrailingSemicolons(params.sqlSource);
  const dataColumnsClause =
    params.dataColumns !== undefined && params.dataColumns.length > 0
      ? `(${params.dataColumns.join(', ')})`
      : '';
  const ts = params.columns?.ts ?? 'ts';
  const dur = params.columns?.dur ?? 'dur';
  const name = params.columns?.name ?? 'name';

  const cols = [
    `${ts} as ts`,
    `ifnull(cast(${dur} as int), -1) as dur`,
    `printf('%s', ${name}) as name`,
    rawColumns.map((c) => `${c} as ${RAW_PREFIX}${c}`),
    params.pivotColumn && `${params.pivotColumn} as pivot`,
    params.argSetIdColumn && `${params.argSetIdColumn} as arg_set_id`,
    params.colorColumn && `${params.colorColumn} as color`,
  ]
    .flat()
    .filter(Boolean)
    .join(',');

  const pivotClause = buildPivotWhereClause(
    params.pivotColumn,
    params.pivotValue,
  );
  const whereClause = pivotClause ? `where ${pivotClause}` : '';

  return `
    with data${dataColumnsClause} as (
      ${sqlSource}
    ),
    prepared_data as (
      select ${cols}
      from data
    )
    select
      row_number() over (order by ts) as id,
      *
    from prepared_data
    ${whereClause}
    order by ts
  `;
}

function buildDebugCounterQuery(params: DebugCounterTrackParams): string {
  const sqlSource = stripTrailingSemicolons(params.sqlSource);
  const dataColumnsClause =
    params.dataColumns !== undefined && params.dataColumns.length > 0
      ? `(${params.dataColumns.join(', ')})`
      : '';
  const ts = params.columns?.ts ?? 'ts';
  const value = params.columns?.value ?? 'value';
  const cols = [
    `${ts} as ts`,
    `${value} as value`,
    params.pivotColumn && `${params.pivotColumn} as pivot`,
  ]
    .flat()
    .filter(Boolean)
    .join(',');

  const pivotClause = buildPivotWhereClause(
    params.pivotColumn,
    params.pivotValue,
  );
  const whereClause = pivotClause ? `where ${pivotClause}` : '';

  return `
    with data${dataColumnsClause} as (
      ${sqlSource}
    ),
    prepared_data as (
      select ${cols}
      from data
    )
    select ts, value
    from prepared_data
    ${whereClause}
    order by ts
  `;
}

/**
 * Registers the reusable `DEBUG_SLICE_TRACK_RENDERER` and
 * `DEBUG_COUNTER_TRACK_RENDERER` TrackComponents (plus search support) on
 * `trace`. Safe to call multiple times on the same trace.
 */
export function registerDebugTrackRenderers(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(DEBUG_SLICE_TRACK_RENDERER.id) === undefined
  ) {
    trace.tracks.registerTrackRenderer(
      SliceTrack.defineComponent({
        id: DEBUG_SLICE_TRACK_RENDERER.id,
        schema: DEBUG_SLICE_TRACK_PARAMS_SCHEMA,
        trace,
        dataset: (params) =>
          new SourceDataset({
            schema: {
              id: NUM,
              ts: LONG,
              dur: LONG,
              name: STR,
              ...(params.colorColumn !== undefined ? {color: UNKNOWN} : {}),
            },
            src: buildDebugSliceQuery(params),
          }),
        getKey: (params) =>
          JSON.stringify({
            pivotColumn: params.pivotColumn,
            pivotValue: params.pivotValue,
            colorColumn: params.colorColumn,
          }),
        colorizer: (row, params) => {
          const colorVal =
            params.colorColumn !== undefined
              ? sqlValueToReadableString(
                  (row as {readonly color?: SqlValue}).color,
                )
              : undefined;
          return getColorForSlice(colorVal ?? row.name);
        },
      }),
    );

    trace.selection.registerTrackEventDetailsPanel({
      id: 'dev.perfetto.DebugSliceDetails',
      name: 'Debug Slice Details',
      priority: 10,
      create(sel, node) {
        const params = node.getRendererParams(DEBUG_SLICE_TRACK_RENDERER);
        if (params === undefined) return undefined;
        return new DebugSliceTrackDetailsPanel(
          trace,
          async () => {
            let rawColumns = params.rawColumns;
            if (rawColumns === undefined) {
              const sqlSource = stripTrailingSemicolons(params.sqlSource);
              const dataColumnsClause =
                params.dataColumns !== undefined &&
                params.dataColumns.length > 0
                  ? `(${params.dataColumns.join(', ')})`
                  : '';
              const limitRes = await trace.engine.query(`
                WITH data${dataColumnsClause} AS (
                  ${sqlSource}
                )
                SELECT *
                FROM data
                LIMIT 0
              `);
              rawColumns = limitRes.columns();
            }
            return `(${buildDebugSliceQuery(params, rawColumns)})`;
          },
          sel.eventId,
          params.argSetIdColumn,
        );
      },
    });

    trace.search?.registerNodeSearchProvider({
      name: 'Debug slice tracks',
      async search(nodes, searchTerm, engine) {
        const searchLiteral = escapeSearchQuery(searchTerm);
        const parsedId = Number(searchTerm);
        const idClause =
          searchTerm.trim() !== '' && Number.isInteger(parsedId)
            ? `OR id = ${parsedId}`
            : '';
        const matches = [];

        for (const node of nodes) {
          const params = node.getRendererParams(DEBUG_SLICE_TRACK_RENDERER);
          if (params === undefined) continue;
          const res = await engine.query(`
            SELECT id, ts
            FROM (${buildDebugSliceQuery(params)})
            WHERE name GLOB ${searchLiteral} ${idClause}
            ORDER BY ts
          `);
          for (
            const it = res.iter({id: NUM, ts: LONG});
            it.valid();
            it.next()
          ) {
            matches.push({
              eventId: it.id,
              ts: Time.fromRaw(it.ts),
              trackKey: node.id,
            });
          }
        }

        return matches;
      },
    });
  }

  if (
    trace.tracks.getTrackRenderer(DEBUG_COUNTER_TRACK_RENDERER.id) === undefined
  ) {
    trace.tracks.registerTrackRenderer(
      CounterTrack.defineComponent<DebugCounterTrackParams>({
        id: DEBUG_COUNTER_TRACK_RENDERER.id,
        schema: DEBUG_COUNTER_TRACK_PARAMS_SCHEMA,
        trace,
        settings: counterDisplayParamSettings<DebugCounterTrackParams>(),
        sqlSource: (params) => buildDebugCounterQuery(params),
        options: (params) => ({
          yMode: params.yMode ?? 'value',
          yRange: params.yRange ?? 'all',
          yDisplay: params.yDisplay ?? 'zero',
          yRangeRounding: params.yRangeRounding ?? 'human_readable',
          chartHeightSize: params.chartHeightSize ?? 1,
        }),
      }),
    );
  }
}

export interface DebugSliceTrackArgs {
  readonly trace: Trace;
  readonly data: SqlDataSource;
  readonly title?: string;
  readonly columns?: Partial<SliceColumnMapping>;
  readonly rawColumns?: ReadonlyArray<string>;
  readonly pivotOn?: string;
  readonly argSetIdColumn?: string;
  readonly colorColumn?: string;
}

/**
 * Adds a new debug slice track (as a serializable, data-only TrackNode backed
 * by `DEBUG_SLICE_TRACK_RENDERER`) to the pinned area of the current workspace.
 */
export async function addDebugSliceTrack(args: DebugSliceTrackArgs) {
  registerDebugTrackRenderers(args.trace);

  const titleId = getNextTitleId();
  const titleBase = args.title?.trim() || `Debug Slice Track ${titleId}`;
  const sqlSource = stripTrailingSemicolons(args.data.sqlSource);
  const dataColumnsClause =
    args.data.columns !== undefined && args.data.columns.length > 0
      ? `(${args.data.columns.join(', ')})`
      : '';

  let rawColumns = args.rawColumns;
  if (rawColumns === undefined) {
    const limitRes = await args.trace.engine.query(`
      WITH data${dataColumnsClause} AS (
        ${sqlSource}
      )
      SELECT *
      FROM data
      LIMIT 0
    `);
    rawColumns = limitRes.columns();
  }

  const baseParams: DebugSliceTrackParams = {
    sqlSource,
    dataColumns: args.data.columns ? [...args.data.columns] : undefined,
    columns: args.columns
      ? {
          ts: args.columns.ts,
          dur: args.columns.dur,
          name: args.columns.name,
        }
      : undefined,
    rawColumns: [...rawColumns],
    pivotColumn: args.pivotOn,
    argSetIdColumn: args.argSetIdColumn,
    colorColumn: args.colorColumn,
  };

  if (args.pivotOn !== undefined) {
    const result = await args.trace.engine.query(`
      WITH data${dataColumnsClause} AS (
        ${sqlSource}
      )
      SELECT DISTINCT ${args.pivotOn} AS pivot
      FROM data
      ORDER BY pivot
    `);

    for (const iter = result.iter({}); iter.valid(); iter.next()) {
      const pivotValue = iter.get('pivot');
      const name = `${titleBase}: ${args.pivotOn} = ${sqlValueToReadableString(pivotValue)}`;
      const trackNode = new TrackNode({
        name,
        removable: true,
        renderer: DEBUG_SLICE_TRACK_RENDERER.bind({
          ...baseParams,
          pivotValue: serializeSqlValue(pivotValue),
        }),
      });
      args.trace.currentWorkspace.addChildFirst(trackNode);
      trackNode.pin();
    }
  } else {
    // Validate the query up front so syntax/column errors surface immediately.
    await args.trace.engine.query(`
      SELECT * FROM (${buildDebugSliceQuery(baseParams)}) LIMIT 0
    `);
    const trackNode = new TrackNode({
      name: titleBase,
      removable: true,
      renderer: DEBUG_SLICE_TRACK_RENDERER.bind(baseParams),
    });
    args.trace.currentWorkspace.addChildFirst(trackNode);
    trackNode.pin();
  }
}

export interface DebugCounterTrackArgs {
  readonly trace: Trace;
  readonly data: SqlDataSource;
  readonly title?: string;
  readonly columns?: Partial<CounterColumnMapping>;
  readonly pivotOn?: string;
}

/**
 * Adds a new debug counter track (as a serializable, data-only TrackNode backed
 * by `DEBUG_COUNTER_TRACK_RENDERER`) to the pinned area of the current
 * workspace.
 */
export async function addDebugCounterTrack(args: DebugCounterTrackArgs) {
  registerDebugTrackRenderers(args.trace);

  const titleId = getNextTitleId();
  const titleBase = args.title?.trim() || `Debug Counter Track ${titleId}`;
  const sqlSource = stripTrailingSemicolons(args.data.sqlSource);
  const dataColumnsClause =
    args.data.columns !== undefined && args.data.columns.length > 0
      ? `(${args.data.columns.join(', ')})`
      : '';

  const baseParams: DebugCounterTrackParams = {
    sqlSource,
    dataColumns: args.data.columns ? [...args.data.columns] : undefined,
    columns: args.columns
      ? {
          ts: args.columns.ts,
          value: args.columns.value,
        }
      : undefined,
    pivotColumn: args.pivotOn,
  };

  if (args.pivotOn !== undefined) {
    const result = await args.trace.engine.query(`
      WITH data${dataColumnsClause} AS (
        ${sqlSource}
      )
      SELECT DISTINCT ${args.pivotOn} AS pivot
      FROM data
      ORDER BY pivot
    `);

    for (const iter = result.iter({}); iter.valid(); iter.next()) {
      const pivotValue = iter.get('pivot');
      const name = `${titleBase}: ${args.pivotOn} = ${sqlValueToReadableString(pivotValue)}`;
      const trackNode = new TrackNode({
        name,
        removable: true,
        renderer: DEBUG_COUNTER_TRACK_RENDERER.bind({
          ...baseParams,
          pivotValue: serializeSqlValue(pivotValue),
        }),
      });
      args.trace.currentWorkspace.addChildFirst(trackNode);
      trackNode.pin();
    }
  } else {
    // Validate the query up front so syntax/column errors surface immediately.
    await args.trace.engine.query(`
      SELECT * FROM (${buildDebugCounterQuery(baseParams)}) LIMIT 0
    `);
    const trackNode = new TrackNode({
      name: titleBase,
      removable: true,
      renderer: DEBUG_COUNTER_TRACK_RENDERER.bind(baseParams),
    });
    args.trace.currentWorkspace.addChildFirst(trackNode);
    trackNode.pin();
  }
}
