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
import {AsyncMemo, AtomicTaskQueue} from '../../base/async_memo';
import {Duration, Time} from '../../base/time';
import type {Trace} from '../../public/trace';
import {
  defineTrackComponent,
  defineTrackParamSetting,
  defineTrackRendererId,
  type TrackComponentInstance,
} from '../../public/track';
import {TrackNode} from '../../public/workspace';
import {SourceDataset} from '../../trace_processor/dataset';
import {
  LONG,
  NUM,
  NUM_NULL,
  type SqlValue,
  STR,
  UNKNOWN,
} from '../../trace_processor/query_result';
import {escapeSearchQuery} from '../../trace_processor/query_utils';
import {
  createPerfettoTable,
  type DisposableSqlEntity,
  sqlValueToReadableString,
  sqlValueToSqliteString,
  stripTrailingSemicolons,
} from '../../trace_processor/sql_utils';
import {getColorForSlice} from '../colorizer';
import {
  type ChartHeightSize,
  chartSizeDescriptor,
  CounterTrack,
  yDisplayDescriptor,
  type YMode,
  yModeDescriptor,
  type YRange,
  yRangeRoundingDescriptor,
  yRangeSettingDescriptor,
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

const CHART_HEIGHT_SIZE_SCHEMA = z.union([
  z.literal(1),
  z.literal(2),
  z.literal(4),
  z.literal(8),
  z.literal(16),
  z.literal(32),
]);

export const DEBUG_COUNTER_TRACK_PARAMS_SCHEMA = z.object({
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
  yMode: z.enum(['value', 'delta', 'rate']).optional(),
  yRange: z.enum(['all', 'viewport']).optional(),
  yDisplay: z.enum(['zero', 'minmax', 'log']).optional(),
  yRangeRounding: z.enum(['strict', 'human_readable']).optional(),
  chartHeightSize: CHART_HEIGHT_SIZE_SCHEMA.optional(),
});

export type DebugCounterTrackParams = z.infer<
  typeof DEBUG_COUNTER_TRACK_PARAMS_SCHEMA
>;

export const DEBUG_COUNTER_TRACK_RENDERER = defineTrackRendererId(
  'dev.perfetto.DebugCounterTrack',
  DEBUG_COUNTER_TRACK_PARAMS_SCHEMA,
);

let debugTrackTitleCounter = 0;
let debugSqlTableCounter = 0;

function getNextTitleId(): number {
  return debugTrackTitleCounter++;
}

function getNextSqlTableId(): number {
  return debugSqlTableCounter++;
}

function getSliceBaseKeyObject(params: DebugSliceTrackParams) {
  return {
    sqlSource: stripTrailingSemicolons(params.sqlSource),
    dataColumns: params.dataColumns ?? [],
    ts: params.columns?.ts ?? 'ts',
    dur: params.columns?.dur ?? 'dur',
    name: params.columns?.name ?? 'name',
    rawColumns: params.rawColumns,
    pivotColumn: params.pivotColumn,
    argSetIdColumn: params.argSetIdColumn,
    colorColumn: params.colorColumn,
  };
}

function getSliceBaseKeyString(params: DebugSliceTrackParams): string {
  return JSON.stringify(getSliceBaseKeyObject(params));
}

function getCounterBaseKeyObject(params: DebugCounterTrackParams) {
  return {
    sqlSource: stripTrailingSemicolons(params.sqlSource),
    dataColumns: params.dataColumns ?? [],
    ts: params.columns?.ts ?? 'ts',
    value: params.columns?.value ?? 'value',
    pivotColumn: params.pivotColumn,
  };
}

function getCounterBaseKeyString(params: DebugCounterTrackParams): string {
  return JSON.stringify(getCounterBaseKeyObject(params));
}

interface CachedTableEntry {
  readonly baseKey: string;
  readonly kind: 'slice' | 'counter';
  readonly promise: Promise<DisposableSqlEntity>;
  resolved?: DisposableSqlEntity;
  activeLeases: number;
  disposed: boolean;
}

interface TableLease extends AsyncDisposable {
  readonly tableName: string;
}

/**
 * Trace-scoped cache of materialized SQL tables backing Debug Slice and Counter
 * tracks. Deduplicates tables across pivoted tracks sharing the same base SQL
 * query (including when restored from a workspace/permalink!) and drops tables
 * once all referencing TrackNodes and mounted instances are removed.
 */
class DebugTrackTableCache {
  private readonly entries = new Map<string, CachedTableEntry>();

  constructor(private readonly trace: Trace) {}

  async getSliceTableName(params: DebugSliceTrackParams): Promise<string> {
    const entry = this.getOrCreateSliceEntry(params);
    const table = await entry.promise;
    return table.name;
  }

  async acquireSliceLease(params: DebugSliceTrackParams): Promise<TableLease> {
    const entry = this.getOrCreateSliceEntry(params);
    entry.activeLeases++;
    try {
      const table = await entry.promise;
      let released = false;
      return {
        tableName: table.name,
        [Symbol.asyncDispose]: async () => {
          if (released) return;
          released = true;
          entry.activeLeases = Math.max(0, entry.activeLeases - 1);
          await this.maybeReleaseEntry(entry);
        },
      };
    } catch (e) {
      entry.activeLeases = Math.max(0, entry.activeLeases - 1);
      throw e;
    }
  }

  async getCounterTableName(params: DebugCounterTrackParams): Promise<string> {
    const entry = this.getOrCreateCounterEntry(params);
    const table = await entry.promise;
    return table.name;
  }

  async acquireCounterLease(
    params: DebugCounterTrackParams,
  ): Promise<TableLease> {
    const entry = this.getOrCreateCounterEntry(params);
    entry.activeLeases++;
    try {
      const table = await entry.promise;
      let released = false;
      return {
        tableName: table.name,
        [Symbol.asyncDispose]: async () => {
          if (released) return;
          released = true;
          entry.activeLeases = Math.max(0, entry.activeLeases - 1);
          await this.maybeReleaseEntry(entry);
        },
      };
    } catch (e) {
      entry.activeLeases = Math.max(0, entry.activeLeases - 1);
      throw e;
    }
  }

  pruneUnused(): void {
    for (const entry of this.entries.values()) {
      void this.maybeReleaseEntry(entry);
    }
  }

  private getOrCreateSliceEntry(
    params: DebugSliceTrackParams,
  ): CachedTableEntry {
    const baseKey = getSliceBaseKeyString(params);
    const existing = this.entries.get(baseKey);
    if (existing !== undefined && !existing.disposed) {
      return existing;
    }

    const tableName = `__debug_slice_${getNextSqlTableId()}`;
    const promise = this.buildSliceTable(tableName, params).then(
      (entity) => {
        entry.resolved = entity;
        return entity;
      },
      (err) => {
        this.entries.delete(baseKey);
        throw err;
      },
    );

    const entry: CachedTableEntry = {
      baseKey,
      kind: 'slice',
      promise,
      activeLeases: 0,
      disposed: false,
    };
    this.entries.set(baseKey, entry);
    return entry;
  }

  private getOrCreateCounterEntry(
    params: DebugCounterTrackParams,
  ): CachedTableEntry {
    const baseKey = getCounterBaseKeyString(params);
    const existing = this.entries.get(baseKey);
    if (existing !== undefined && !existing.disposed) {
      return existing;
    }

    const tableName = `__debug_counter_${getNextSqlTableId()}`;
    const promise = this.buildCounterTable(tableName, params).then(
      (entity) => {
        entry.resolved = entity;
        return entity;
      },
      (err) => {
        this.entries.delete(baseKey);
        throw err;
      },
    );

    const entry: CachedTableEntry = {
      baseKey,
      kind: 'counter',
      promise,
      activeLeases: 0,
      disposed: false,
    };
    this.entries.set(baseKey, entry);
    return entry;
  }

  private isReferencedInWorkspaces(
    baseKey: string,
    kind: 'slice' | 'counter',
  ): boolean {
    const workspaces = this.trace.workspaces?.all;
    if (workspaces === undefined) return false;

    for (const ws of workspaces) {
      for (const node of ws.allNodes) {
        if (kind === 'slice') {
          const p = node.getRendererParams(DEBUG_SLICE_TRACK_RENDERER);
          if (p !== undefined && getSliceBaseKeyString(p) === baseKey) {
            return true;
          }
        } else {
          const p = node.getRendererParams(DEBUG_COUNTER_TRACK_RENDERER);
          if (p !== undefined && getCounterBaseKeyString(p) === baseKey) {
            return true;
          }
        }
      }
    }
    return false;
  }

  private async maybeReleaseEntry(entry: CachedTableEntry): Promise<void> {
    if (entry.disposed || entry.activeLeases > 0) return;
    if (this.isReferencedInWorkspaces(entry.baseKey, entry.kind)) return;

    entry.disposed = true;
    this.entries.delete(entry.baseKey);
    if (entry.resolved !== undefined) {
      await entry.resolved[Symbol.asyncDispose]();
    } else {
      try {
        const entity = await entry.promise;
        await entity[Symbol.asyncDispose]();
      } catch {
        // Table creation failed; nothing to drop.
      }
    }
  }

  private async buildSliceTable(
    tableName: string,
    params: DebugSliceTrackParams,
  ): Promise<DisposableSqlEntity> {
    const engine = this.trace.engine;
    const sqlSource = stripTrailingSemicolons(params.sqlSource);
    const dataColumnsClause =
      params.dataColumns !== undefined && params.dataColumns.length > 0
        ? `(${params.dataColumns.join(', ')})`
        : '';

    let rawColumns = params.rawColumns;
    if (rawColumns === undefined) {
      const limitRes = await engine.query(`
        WITH data${dataColumnsClause} AS (
          ${sqlSource}
        )
        SELECT *
        FROM data
        LIMIT 0
      `);
      rawColumns = limitRes.columns();
    }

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

    const query = `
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
      order by ts
    `;

    return await createPerfettoTable({engine, name: tableName, as: query});
  }

  private async buildCounterTable(
    tableName: string,
    params: DebugCounterTrackParams,
  ): Promise<DisposableSqlEntity> {
    const engine = this.trace.engine;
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

    const query = `
      with data${dataColumnsClause} as (
        ${sqlSource}
      )
      select ${cols}
      from data
      order by ts
    `;

    return await createPerfettoTable({engine, name: tableName, as: query});
  }
}

const tableCachesByTrackManager = new WeakMap<object, DebugTrackTableCache>();

function getOrCreateTableCache(trace: Trace): DebugTrackTableCache {
  let cache = tableCachesByTrackManager.get(trace.tracks);
  if (cache === undefined) {
    cache = new DebugTrackTableCache(trace);
    tableCachesByTrackManager.set(trace.tracks, cache);
  }
  return cache;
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

/**
 * Registers the reusable `DEBUG_SLICE_TRACK_RENDERER` and
 * `DEBUG_COUNTER_TRACK_RENDERER` TrackComponents (plus search support) on
 * `trace`. Safe to call multiple times on the same trace.
 */
export function registerDebugTrackRenderers(trace: Trace): void {
  const tableCache = getOrCreateTableCache(trace);

  if (
    trace.tracks.getTrackRenderer(DEBUG_SLICE_TRACK_RENDERER.id) === undefined
  ) {
    trace.tracks.registerTrackRenderer(
      defineTrackComponent<DebugSliceTrackParams>({
        id: DEBUG_SLICE_TRACK_RENDERER.id,
        schema: DEBUG_SLICE_TRACK_PARAMS_SCHEMA,
        createInstance: ({
          trackKey,
        }): TrackComponentInstance<DebugSliceTrackParams> => {
          const queue = new AtomicTaskQueue();
          const tableMemo = new AsyncMemo<TableLease>(queue);
          let currentParams: DebugSliceTrackParams | undefined;
          let currentTableName: string | undefined;

          const sliceTrack = SliceTrack.create({
            trace,
            uri: trackKey,
            dataset: () => {
              const p = currentParams;
              const src = currentTableName ?? '__uninitialized_debug_slice';
              const schema = {
                id: NUM,
                ts: LONG,
                dur: LONG,
                name: STR,
                ...(p?.colorColumn !== undefined ? {color: UNKNOWN} : {}),
              };
              if (p?.pivotColumn !== undefined && p.pivotValue !== undefined) {
                return new SourceDataset({
                  schema,
                  src,
                  filter: {
                    col: 'pivot',
                    eq: deserializeSqlValue(p.pivotValue),
                  },
                });
              }
              return new SourceDataset({schema, src});
            },
            getKey: () =>
              JSON.stringify({
                pivotColumn: currentParams?.pivotColumn,
                pivotValue: currentParams?.pivotValue,
                colorColumn: currentParams?.colorColumn,
              }),
            colorizer: (row) => {
              const colorVal =
                currentParams?.colorColumn !== undefined
                  ? sqlValueToReadableString(
                      (row as {readonly color?: SqlValue}).color,
                    )
                  : undefined;
              return getColorForSlice(colorVal ?? row.name);
            },
            detailsPanel: (row) => {
              const p = currentParams;
              return new DebugSliceTrackDetailsPanel(
                trace,
                p !== undefined
                  ? () => tableCache.getSliceTableName(p)
                  : (currentTableName ?? ''),
                row.id,
                p?.argSetIdColumn,
              );
            },
          });

          return {
            render(ctx, params) {
              currentParams = params;
              const leaseRes = tableMemo.use({
                key: getSliceBaseKeyObject(params),
                compute: () => tableCache.acquireSliceLease(params),
                retainOn: [
                  'sqlSource',
                  'dataColumns',
                  'ts',
                  'dur',
                  'name',
                  'rawColumns',
                  'pivotColumn',
                  'argSetIdColumn',
                  'colorColumn',
                ],
              });
              if (leaseRes.data === undefined) {
                return;
              }
              currentTableName = leaseRes.data.tableName;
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
              return sliceTrack.getSnapPoint(
                targetTime,
                thresholdPx,
                timescale,
              );
            },
            [Symbol.dispose]() {
              sliceTrack[Symbol.dispose]();
              tableMemo.dispose();
            },
          };
        },
        async resolveEventBounds(eventId, params) {
          const tableName = await tableCache.getSliceTableName(params);
          const pivotClause = buildPivotWhereClause(
            params.pivotColumn,
            params.pivotValue,
          );
          const where = pivotClause
            ? `id = ${eventId} AND (${pivotClause})`
            : `id = ${eventId}`;
          const res = await trace.engine.query(`
            SELECT ts, dur
            FROM ${tableName}
            WHERE ${where}
          `);
          const row = res.maybeFirstRow({ts: LONG, dur: LONG});
          if (row === undefined) return undefined;
          return {
            ts: Time.fromRaw(row.ts),
            dur: Duration.fromRaw(row.dur),
          };
        },
        async findAdjacentEvent(eventId, direction, params) {
          const tableName = await tableCache.getSliceTableName(params);
          const pivotClause = buildPivotWhereClause(
            params.pivotColumn,
            params.pivotValue,
          );
          const filteredSrc = pivotClause
            ? `(SELECT id, ts FROM ${tableName} WHERE ${pivotClause})`
            : tableName;
          const windowFunc = direction === 'next' ? 'LEAD' : 'LAG';
          const res = await trace.engine.query(`
            WITH cte AS (
              SELECT
                id,
                ${windowFunc}(id) OVER (ORDER BY ts) AS adjacentId
              FROM ${filteredSrc}
            )
            SELECT adjacentId FROM cte WHERE id = ${eventId}
          `);
          const adjacentId = res.maybeFirstRow({
            adjacentId: NUM_NULL,
          })?.adjacentId;
          return adjacentId ?? undefined;
        },
        detailsPanel(sel, params) {
          return new DebugSliceTrackDetailsPanel(
            trace,
            () => tableCache.getSliceTableName(params),
            sel.eventId,
            params.argSetIdColumn,
          );
        },
        onNodesChanged() {
          tableCache.pruneUnused();
        },
      }),
    );

    trace.search?.registerNodeSearchProvider({
      name: 'Debug slice tracks',
      async search(nodes, searchTerm, engine) {
        const grouped = new Map<
          string,
          {
            params: DebugSliceTrackParams;
            nodes: Array<{trackKey: string; params: DebugSliceTrackParams}>;
          }
        >();

        for (const node of nodes) {
          const params = node.getRendererParams(DEBUG_SLICE_TRACK_RENDERER);
          if (params === undefined) continue;
          const baseKey = getSliceBaseKeyString(params);
          let group = grouped.get(baseKey);
          if (group === undefined) {
            group = {params, nodes: []};
            grouped.set(baseKey, group);
          }
          group.nodes.push({trackKey: node.key, params});
        }

        if (grouped.size === 0) return [];

        const searchLiteral = escapeSearchQuery(searchTerm);
        const parsedId = Number(searchTerm);
        const idClause = Number.isInteger(parsedId)
          ? `OR id = ${parsedId}`
          : '';
        const matches = [];

        for (const group of grouped.values()) {
          const tableName = await tableCache.getSliceTableName(group.params);
          const hasPivot = group.params.pivotColumn !== undefined;
          const res = await engine.query(`
            SELECT
              id,
              ts
              ${hasPivot ? ', pivot' : ''}
            FROM ${tableName}
            WHERE name GLOB ${searchLiteral} ${idClause}
            ORDER BY ts
          `);

          for (
            const it = res.iter({
              id: NUM,
              ts: LONG,
              ...(hasPivot ? {pivot: UNKNOWN} : {}),
            });
            it.valid();
            it.next()
          ) {
            for (const target of group.nodes) {
              if (
                target.params.pivotColumn !== undefined &&
                target.params.pivotValue !== undefined
              ) {
                const expected = deserializeSqlValue(target.params.pivotValue);
                const actual = it.get('pivot');
                if (actual !== expected) {
                  if (
                    !(
                      typeof actual === 'bigint' &&
                      typeof expected === 'number' &&
                      actual === BigInt(expected)
                    ) &&
                    !(
                      typeof actual === 'number' &&
                      typeof expected === 'bigint' &&
                      BigInt(actual) === expected
                    )
                  ) {
                    continue;
                  }
                }
              }
              matches.push({
                eventId: it.id,
                ts: Time.fromRaw(it.ts),
                trackKey: target.trackKey,
              });
            }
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
      defineTrackComponent<DebugCounterTrackParams>({
        id: DEBUG_COUNTER_TRACK_RENDERER.id,
        schema: DEBUG_COUNTER_TRACK_PARAMS_SCHEMA,
        settings: [
          defineTrackParamSetting({
            descriptor: yModeDescriptor,
            getValue: (p: DebugCounterTrackParams): YMode => p.yMode ?? 'value',
            setValue: (p, yMode) => ({...p, yMode}),
          }),
          defineTrackParamSetting({
            descriptor: yRangeSettingDescriptor,
            getValue: (p: DebugCounterTrackParams): YRange => p.yRange ?? 'all',
            setValue: (p, yRange) => ({...p, yRange}),
          }),
          defineTrackParamSetting({
            descriptor: yDisplayDescriptor,
            getValue: (p: DebugCounterTrackParams): 'zero' | 'minmax' | 'log' =>
              p.yDisplay ?? 'zero',
            setValue: (p, yDisplay) => ({...p, yDisplay}),
          }),
          defineTrackParamSetting({
            descriptor: yRangeRoundingDescriptor,
            getValue: (
              p: DebugCounterTrackParams,
            ): 'strict' | 'human_readable' =>
              p.yRangeRounding ?? 'human_readable',
            setValue: (p, yRangeRounding) => ({...p, yRangeRounding}),
          }),
          defineTrackParamSetting({
            descriptor: chartSizeDescriptor,
            getValue: (p: DebugCounterTrackParams): ChartHeightSize =>
              p.chartHeightSize ?? 1,
            setValue: (p, chartHeightSize) => ({...p, chartHeightSize}),
          }),
        ],
        createInstance: ({
          trackKey,
        }): TrackComponentInstance<DebugCounterTrackParams> => {
          const queue = new AtomicTaskQueue();
          const tableMemo = new AsyncMemo<TableLease>(queue);
          let currentParams: DebugCounterTrackParams | undefined;
          let currentTableName: string | undefined;

          const counterTrack = CounterTrack.create({
            trace,
            uri: trackKey,
            sqlSource: () => {
              const p = currentParams;
              const src = currentTableName ?? '__uninitialized_debug_counter';
              const pivotClause = buildPivotWhereClause(
                p?.pivotColumn,
                p?.pivotValue,
              );
              if (pivotClause) {
                return `SELECT * FROM ${src} WHERE ${pivotClause}`;
              }
              return `SELECT * FROM ${src}`;
            },
          });

          const syncDisplayOptions = (params: DebugCounterTrackParams) => {
            counterTrack.setDisplayOptions({
              yMode: params.yMode ?? 'value',
              yRange: params.yRange ?? 'all',
              yDisplay: params.yDisplay ?? 'zero',
              yRangeRounding: params.yRangeRounding ?? 'human_readable',
              chartHeightSize: params.chartHeightSize ?? 1,
            });
          };

          return {
            render(ctx, params) {
              currentParams = params;
              syncDisplayOptions(params);
              const leaseRes = tableMemo.use({
                key: getCounterBaseKeyObject(params),
                compute: () => tableCache.acquireCounterLease(params),
                retainOn: [
                  'sqlSource',
                  'dataColumns',
                  'ts',
                  'value',
                  'pivotColumn',
                ],
              });
              if (leaseRes.data === undefined) {
                return;
              }
              currentTableName = leaseRes.data.tableName;
              return counterTrack.render(ctx);
            },
            getHeight(params) {
              syncDisplayOptions(params);
              return counterTrack.getHeight();
            },
            onMouseMove(event, params) {
              currentParams = params;
              counterTrack.onMouseMove(event);
            },
            onMouseOut(params) {
              currentParams = params;
              counterTrack.onMouseOut();
            },
            renderTooltip(params) {
              currentParams = params;
              return counterTrack.renderTooltip();
            },
            [Symbol.dispose]() {
              counterTrack[Symbol.dispose]();
              tableMemo.dispose();
            },
          };
        },
        onNodesChanged() {
          tableCache.pruneUnused();
        },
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
  const tableCache = getOrCreateTableCache(args.trace);

  const titleId = getNextTitleId();
  const titleBase = args.title?.trim() || `Debug Slice Track ${titleId}`;
  const sqlSource = stripTrailingSemicolons(args.data.sqlSource);

  let rawColumns = args.rawColumns;
  if (rawColumns === undefined) {
    const dataColumnsClause =
      args.data.columns !== undefined && args.data.columns.length > 0
        ? `(${args.data.columns.join(', ')})`
        : '';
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

  // Materialize the base table up front so query errors surface immediately and
  // pivot values can be enumerated once.
  const tableName = await tableCache.getSliceTableName(baseParams);

  if (args.pivotOn !== undefined) {
    const result = await args.trace.engine.query(`
      SELECT DISTINCT pivot
      FROM ${tableName}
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
      args.trace.currentWorkspace.pinnedTracksNode.addChildLast(trackNode);
    }
    tableCache.pruneUnused();
  } else {
    const trackNode = new TrackNode({
      name: titleBase,
      removable: true,
      renderer: DEBUG_SLICE_TRACK_RENDERER.bind(baseParams),
    });
    args.trace.currentWorkspace.pinnedTracksNode.addChildLast(trackNode);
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
  const tableCache = getOrCreateTableCache(args.trace);

  const titleId = getNextTitleId();
  const titleBase = args.title?.trim() || `Debug Counter Track ${titleId}`;
  const sqlSource = stripTrailingSemicolons(args.data.sqlSource);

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

  const tableName = await tableCache.getCounterTableName(baseParams);

  if (args.pivotOn !== undefined) {
    const result = await args.trace.engine.query(`
      SELECT DISTINCT pivot
      FROM ${tableName}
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
      args.trace.currentWorkspace.pinnedTracksNode.addChildLast(trackNode);
    }
    tableCache.pruneUnused();
  } else {
    const trackNode = new TrackNode({
      name: titleBase,
      removable: true,
      renderer: DEBUG_COUNTER_TRACK_RENDERER.bind(baseParams),
    });
    args.trace.currentWorkspace.pinnedTracksNode.addChildLast(trackNode);
  }
}
