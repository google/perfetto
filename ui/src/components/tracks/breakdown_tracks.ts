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

import {z} from 'zod';
import {assertUnreachable} from '../../base/assert';
import {sqliteString} from '../../base/string_utils';
import {Duration, Time} from '../../base/time';
import {uuidv4} from '../../base/uuid';
import type {TrackEventDetailsPanel} from '../../public/details_panel';
import type {Trace} from '../../public/trace';
import {
  defineTrackComponent,
  defineTrackRendererId,
  type TrackComponentInstance,
  type TrackRendererBinding,
} from '../../public/track';
import {TrackNode} from '../../public/workspace';
import {SourceDataset} from '../../trace_processor/dataset';
import {
  type InferRowType,
  LONG,
  NUM,
  NUM_NULL,
  type QueryResult,
  type SqlValue,
  STR,
} from '../../trace_processor/query_result';
import {
  QUERY_COUNTER_TRACK_RENDERER,
  registerQueryCounterTrackRenderer,
} from './query_counter_track';
import {
  QUERY_SLICE_TRACK_RENDERER,
  registerQuerySliceTrackRenderer,
} from './query_slice_track';
import {SliceTrack} from './slice_track';
import {SliceTrackDetailsPanel} from './slice_track_details_panel';

export const BREAKDOWN_SLICE_TRACK_PARAMS_SCHEMA = z.object({
  sqlSource: z.string(),
  detailsPanelId: z.string().optional(),
});

export type BreakdownSliceTrackParams = z.infer<
  typeof BREAKDOWN_SLICE_TRACK_PARAMS_SCHEMA
>;

export const BREAKDOWN_SLICE_TRACK_RENDERER = defineTrackRendererId(
  'dev.perfetto.BreakdownSliceTrack',
  BREAKDOWN_SLICE_TRACK_PARAMS_SCHEMA,
);

type DetailsPanelFactory = (trace: Trace) => TrackEventDetailsPanel;

const detailsPanelsByTrackManager = new WeakMap<
  object,
  Map<string, DetailsPanelFactory>
>();

function getDetailsPanelRegistry(
  trace: Trace,
): Map<string, DetailsPanelFactory> {
  let reg = detailsPanelsByTrackManager.get(trace.tracks);
  if (reg === undefined) {
    reg = new Map<string, DetailsPanelFactory>();
    detailsPanelsByTrackManager.set(trace.tracks, reg);
  }
  return reg;
}

function buildBreakdownSliceDataset(sqlSource: string) {
  return new SourceDataset({
    schema: {
      id: NUM,
      ts: LONG,
      dur: LONG,
      name: STR,
    },
    src: sqlSource,
  });
}

function registerBreakdownSliceTrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(BREAKDOWN_SLICE_TRACK_RENDERER.id) !==
    undefined
  ) {
    return;
  }

  const panelRegistry = getDetailsPanelRegistry(trace);

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<BreakdownSliceTrackParams>({
      id: BREAKDOWN_SLICE_TRACK_RENDERER.id,
      schema: BREAKDOWN_SLICE_TRACK_PARAMS_SCHEMA,
      createInstance: ({
        trackKey,
      }): TrackComponentInstance<BreakdownSliceTrackParams> => {
        let currentParams: BreakdownSliceTrackParams | undefined;

        const sliceTrack = SliceTrack.create({
          trace,
          uri: trackKey,
          dataset: () =>
            buildBreakdownSliceDataset(currentParams?.sqlSource ?? ''),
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
          SELECT id, ts, dur, name
          FROM (${params.sqlSource})
          WHERE id = ${eventId}
        `);
        const row = res.maybeFirstRow({id: NUM, ts: LONG, dur: LONG, name: STR});
        if (row === undefined) return undefined;
        return {
          ...row,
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
            FROM (${params.sqlSource})
          )
          SELECT adjacentId FROM cte WHERE id = ${eventId}
        `);
        const adjacentId = res.maybeFirstRow({
          adjacentId: NUM_NULL,
        })?.adjacentId;
        return adjacentId ?? undefined;
      },
      detailsPanel(sel, params) {
        const factory =
          params.detailsPanelId !== undefined
            ? panelRegistry.get(params.detailsPanelId)
            : undefined;
        if (factory !== undefined) {
          return factory(trace);
        }
        const dataset = buildBreakdownSliceDataset(params.sqlSource);
        return new SliceTrackDetailsPanel(
          trace,
          dataset,
          sel as unknown as InferRowType<typeof dataset.schema>,
        );
      },
    }),
  );
}

/**
 * Aggregation types for the BreakdownTracks.
 * These aggregations will be displayed in a set of counter tracks.
 */
export enum BreakdownTrackAggType {
  COUNT = 'COUNT',
  MAX = 'MAX',
  SUM = 'SUM',
}

interface BreakdownTrackSqlInfo {
  /**
   * Table columns of interest.Tracks are always filtered/evaluated
   * based on the ordering within this array.
   */
  columns: string[];
  /**
   * Table name for the data to be queried from.
   */
  tableName: string;
  /**
   * This is the value that should be displayed in the
   * aggregation counter track. Required for MAX / SUM aggregation; ignored for
   * COUNT. Must be an integer column.
   */
  valueCol?: string;
  /**
   * Timestamp column name. Usually this is `ts` in a table but
   * it could also be something else such as `client_ts`, etc.
   */
  tsCol?: string;
  /**
   * Duration column name. Usually this is `dur` in a table
   * but it could also be something like `client_dur`, etc.
   */
  durCol?: string;
  /**
   * Optional join values for values tables that should
   * be joined to the one specified in `tableName`.
   *
   * Usage:
   *  pivots: {
        columns: [`(aidl_name || ' blocked on ' || reason)`],
        tableName: 'android_binder_txns',
        tsCol: 'ts',
        durCol: 'dur',
        joins: [
          {
            joinTableName: 'android_binder_client_server_breakdown',
            joinColumns: ['binder_txn_id'],
          },
        ],
      },
   */
  joins?: BreakdownTrackJoins[]; // To be used for joining with other tables
}

interface BreakdownTrackJoins {
  joinTableName: string;
  joinColumns: string[];
}

export interface BreakdownTrackProps {
  trace: Trace;
  /**
   * This title will display only at the top most (root) track.
   * Best practice is to include the aggregation type.
   *
   * Ex: Max RSS Usage or Binder Txn Counts
   */
  trackTitle: string;
  /**
   * This is the aggregation type used for the counter tracks
   * (described below). For example: COUNT, SUM, MAX, etc.
   */
  aggregationType: BreakdownTrackAggType;
  /**
   * Specified aggregation values are then used to populate
   * a set of counter tracks where values for each counter track
   * will be filtered to the values specified in the columns array.
   */
  aggregation: BreakdownTrackSqlInfo;
  /**
   * The Perfetto modules that should be included in order
   * to query the specified tables in the aggregation, slice, or
   * pivot tracks.
   */
  modules?: string[];
  /**
   * Data that should be displayed as slices after the aggregation
   * tracks are shown. The aggregation tracks will always display first
   * and data specified in this property will be displayed as a child
   * slice track.
   */
  slice?: BreakdownTrackSqlInfo;
  /**
   * The column name that uniquely identifies a slice in the slice table.
   */
  sliceIdColumn?: string;
  /**
   * Data to be pivoted. This is simlar to the debug pivot tracks where
   * the values of each column will be displayed in a separate track with
   * the corresponding slices.
   */
  pivots?: BreakdownTrackSqlInfo;
  /**
   * Whether to sort the tracks based on their maximum value.
   */
  sortTracks?: boolean;
  /**
   * Optional custom details panel for the slice tracks.
   */
  detailsPanel?: (trace: Trace) => TrackEventDetailsPanel;
  /**
   * Optional description for the root track.
   */
  description?: string;
}

interface Filter {
  columnName: string;
  value?: string;
}

/**
 * BreakdownTracks builds a hierarchy of tracks from a single interval table:
 *
 *   aggregation columns  -> counter tracks   (overlap COUNT / MAX / SUM)
 *   slice columns        -> slice tracks
 *   pivot columns        -> slice tracks (sourced via an optional join)
 *
 * All counters are driven by ONE shared `INTERVAL FLATTEN` segments table built
 * once per instance, holding the atomic overlap segments of every hierarchy
 * level, so the expensive overlap computation is paid a single time instead of
 * once per node. The per-node counter query is then a cheap filter over those
 * segments, and the counter renderers are lazy
 * (CounterTrack.create), so the work scales with what the user views rather
 * than with the size of the hierarchy.
 */
export class BreakdownTracks {
  private readonly props: BreakdownTrackProps;
  private readonly detailsPanelId?: string;

  // Precomputed SQL fragments, assembled once in the constructor: the
  // `INCLUDE PERFETTO MODULE` preamble, and the LEFT JOIN clauses attaching the
  // slice / pivot tables to the projection (each empty when not configured).
  private readonly modulesClause: string;
  private readonly sliceJoinClause: string;
  private readonly pivotJoinClause: string;

  // The tables built once per BreakdownTracks instance (see buildTables);
  // each name gets a UUID suffix so independent grids — e.g. the binder server
  // and client trees — never collide on a table name:
  //   intervals  one row per source interval (no joins).
  //   segments   INTERVAL FLATTEN output: the atomic overlap segments of every
  //              level, tagged with their level.
  //   projected  source rows + slice/pivot joins (may fan out 1:N) + ts/dur.
  private readonly intervalsTableName: string;
  private readonly segmentsTableName: string;
  private readonly projectedTableName: string;
  // Counter node peaks for sortTracks, see loadPeaks.
  private readonly peaks = new Map<string, number>();

  // The breakdown / slice / pivot columns the caller supplies are arbitrary SQL
  // *expressions* (e.g. `IFNULL(interface, 'unknown')`). We evaluate each once
  // when building the tables and alias it to a stable plain column name, so
  // every later GROUP BY / filter is a cheap raw-column reference (k0 = 'x')
  // rather than re-evaluating the whole expression each time. k* are the
  // breakdown (aggregation) columns, s* the slice columns, p* the pivot columns.
  private readonly aggColNames: readonly string[]; // k0..kN
  private readonly sliceColNames: readonly string[]; // s0..sM
  private readonly pivotColNames: readonly string[]; // p0..pP

  constructor(props: BreakdownTrackProps) {
    if (
      props.aggregationType !== BreakdownTrackAggType.COUNT &&
      props.aggregation.valueCol === undefined
    ) {
      throw new Error(
        `BreakdownTracks: aggregation.valueCol is required for ` +
          `${props.aggregationType} aggregation`,
      );
    }

    this.props = props;

    const unique = uuidv4().replace(/-/g, '_');
    if (props.detailsPanel !== undefined) {
      this.detailsPanelId = `breakdown_panel_${unique}`;
      getDetailsPanelRegistry(props.trace).set(
        this.detailsPanelId,
        props.detailsPanel,
      );
    }
    this.intervalsTableName = `_breakdown_intervals_${unique}`;
    this.segmentsTableName = `_breakdown_segments_${unique}`;
    this.projectedTableName = `_breakdown_projected_${unique}`;

    this.aggColNames = props.aggregation.columns.map((_, i) => `k${i}`);
    this.sliceColNames = (props.slice?.columns ?? []).map((_, i) => `s${i}`);
    this.pivotColNames = (props.pivots?.columns ?? []).map((_, i) => `p${i}`);

    this.modulesClause = (props.modules ?? [])
      .map((m) => `INCLUDE PERFETTO MODULE ${m};`)
      .join('\n');

    this.sliceJoinClause = props.slice?.joins
      ? this.getJoinClause(props.slice.joins)
      : '';
    this.pivotJoinClause = props.pivots?.joins
      ? this.getJoinClause(props.pivots.joins)
      : '';
  }

  // The INTERVAL FLATTEN aggregate evaluated over each atomic segment's active
  // intervals.
  private aggExpr(): string {
    switch (this.props.aggregationType) {
      case BreakdownTrackAggType.MAX:
        return 'MAX(agg_value)';
      case BreakdownTrackAggType.SUM:
        return 'SUM(agg_value)';
      case BreakdownTrackAggType.COUNT:
        return 'COUNT(*)';
    }
    assertUnreachable(this.props.aggregationType);
  }

  private getAggregationQuery(filtersClause: string): string {
    // One row per atomic segment of this node; filters are raw equality on the
    // level and the pre-projected k* columns. FLATTEN emits nothing where no
    // interval is active, so a 0 is added at the end of every run of segments
    // to make the counter drop there.
    return `
      WITH s AS (
        SELECT ts, dur, value, LEAD(ts) OVER (ORDER BY ts) AS next_ts
        FROM ${this.segmentsTableName}
        ${filtersClause}
      )
      SELECT ts, value FROM s
      UNION ALL
      SELECT ts + dur AS ts, 0 AS value FROM s
      WHERE next_ts IS NULL OR next_ts > ts + dur
      ORDER BY ts
    `;
  }

  private getJoinClause(joins: BreakdownTrackJoins[]): string {
    // LEFT join so source rows with no join match (e.g. a binder txn with no
    // breakdown row) are kept: the counter (sourced from the un-joined
    // intervals table) and the slice tracks must still see them. A pivot track
    // filters on its own column value, so the NULL-valued unmatched rows are
    // naturally excluded from pivots.
    return joins
      .map(
        ({joinTableName, joinColumns}) =>
          `LEFT JOIN ${joinTableName} USING(${joinColumns.join(', ')})`,
      )
      .join('\n');
  }

  // Projects a column group's (slice or pivot) ts/dur plus its column
  // expressions into stable names (e.g. slice_ts, slice_dur, s0..). Empty when
  // the column group is absent.
  private projectColumnGroup(
    info: BreakdownTrackSqlInfo | undefined,
    tsAlias: string,
    colPrefix: string,
  ): string[] {
    if (info === undefined) return [];
    return [
      `${info.tsCol ?? 'ts'} AS ${tsAlias}_ts`,
      `${info.durCol ?? 'dur'} AS ${tsAlias}_dur`,
      ...info.columns.map((col, i) => `${col} AS ${colPrefix}${i}`),
    ];
  }

  // Builds the tables that drive every track:
  //   _breakdown_intervals: one row per source interval (ts, dur, the
  //     breakdown columns, [agg_value]) from the aggregation table ONLY — no
  //     slice/pivot joins, so the overlap count is never inflated by a 1:N join.
  //   _breakdown_segments: INTERVAL FLATTEN over the intervals, once per
  //     hierarchy level (level i partitioned by the first i breakdown columns,
  //     level 0 the unpartitioned root): one row per atomic segment with its
  //     level and aggregate, so per-node counter queries are a plain filter.
  //   _breakdown_projected: one row per source row WITH the slice/pivot joins
  //     applied (so it may fan out 1:N) plus the slice/pivot ts/dur. Drives the
  //     hierarchy enumeration and the slice/pivot tracks.
  private async buildTables(): Promise<void> {
    const agg = this.props.aggregation;
    const aggTs = agg.tsCol ?? 'ts';
    const aggDur = agg.durCol ?? 'dur';
    const hasValue = agg.valueCol !== undefined;

    const intervalCols = [
      `${aggTs} AS ts`,
      `${aggDur} AS dur`,
      ...agg.columns.map((col, i) => `${col} AS k${i}`),
      ...(hasValue ? [`${agg.valueCol} AS agg_value`] : []),
    ].join(', ');

    // Drop intervals that can't carry a count: a NULL id (e.g. binder_reply_id
    // on oneway transactions), a NULL or negative ts (FLATTEN rejects ts < 0),
    // a negative dur (dur = -1 marks an incomplete slice) or a zero dur (an
    // instant, which FLATTEN would otherwise count over a zero-width segment).
    // ROW_NUMBER ids are never NULL, so the id check is only emitted when a
    // real id column was supplied.
    const idCheck = this.props.sliceIdColumn
      ? `${this.props.sliceIdColumn} IS NOT NULL AND `
      : '';

    // One FLATTEN input row per interval and level, keyed by the level and the
    // breakdown columns above it (the deeper ones NULL). `level` must be a PER
    // column: a real key can itself be NULL, so without it level 0 and level 1
    // with a NULL k0 would share a group. With it, one FLATTEN computes every
    // level's segments in a single pass.
    const levelRows = Array.from(
      {length: this.aggColNames.length + 1},
      (_, level) => {
        const cols = [
          `${level} AS level`,
          'ts',
          'dur',
          ...this.aggColNames.map((k, i) => (i < level ? k : `NULL AS ${k}`)),
          ...(hasValue ? ['agg_value'] : []),
        ];
        return `SELECT ${cols.join(', ')} FROM ${this.intervalsTableName}`;
      },
    ).join('\n        UNION ALL ');
    const perCols = ['level', ...this.aggColNames].join(', ');

    // The projection applies the slice/pivot joins, so a plain id column would
    // be ambiguous if a join table shares the name — e.g. the binder breakdown
    // tables also carry binder_reply_id, which the client perspective uses as
    // its id. Qualify it with the base table. The ROW_NUMBER fallback needs no
    // qualification and can't be ambiguous.
    const projectedIdExpr = this.props.sliceIdColumn
      ? `${agg.tableName}.${this.props.sliceIdColumn}`
      : 'ROW_NUMBER() OVER ()';

    const projectedCols = [
      `${projectedIdExpr} AS id`,
      ...agg.columns.map((col, i) => `${col} AS k${i}`),
      ...this.projectColumnGroup(this.props.slice, 'slice', 's'),
      ...this.projectColumnGroup(this.props.pivots, 'pivot', 'p'),
    ].join(', ');

    await this.props.trace.engine.query(`
      ${this.modulesClause}

      CREATE PERFETTO TABLE ${this.intervalsTableName} AS
      SELECT ${intervalCols}
      FROM ${agg.tableName}
      WHERE ${idCheck}${aggTs} >= 0 AND ${aggDur} > 0;

      CREATE PERFETTO TABLE ${this.segmentsTableName} AS
      FROM (
        ${levelRows}
      )
      |> INTERVAL FLATTEN PER ${perCols} AGGREGATE ${this.aggExpr()} AS value;

      -- Per-node queries filter on exactly these columns; without the index
      -- each one scans every level's segments.
      CREATE PERFETTO INDEX ${this.segmentsTableName}_idx
      ON ${this.segmentsTableName}(${perCols});

      CREATE PERFETTO TABLE ${this.projectedTableName} AS
      SELECT ${projectedCols}
      FROM ${agg.tableName}
      ${this.sliceJoinClause}
      ${this.pivotJoinClause};
    `);
  }

  async createTracks(): Promise<TrackNode> {
    registerQueryCounterTrackRenderer(this.props.trace);
    registerQuerySliceTrackRenderer(this.props.trace);
    if (this.detailsPanelId !== undefined) {
      registerBreakdownSliceTrackRenderer(this.props.trace);
    }

    await this.buildTables();
    if (this.props.sortTracks) {
      await this.loadPeaks();
    }

    const rootTrackNode = await this.createCounterTrackNode(
      this.props.trackTitle,
      [],
    );

    // Enumerate the distinct (k*, s*, p*) tuples in one query and build the tree
    // in memory. Reads from the (possibly fanned) projection so distinct pivot
    // values are enumerated; the GROUP BY collapses the fan-out.
    const allColNames = [
      ...this.aggColNames,
      ...this.sliceColNames,
      ...this.pivotColNames,
    ];
    const res = await this.props.trace.engine.query(`
      SELECT ${allColNames.join(', ')}
      FROM ${this.projectedTableName}
      GROUP BY ${allColNames.join(', ')}
    `);

    await this.createBreakdownHierarchy(
      rootTrackNode,
      res,
      this.aggColNames,
      this.sliceColNames,
      this.pivotColNames,
    );

    return rootTrackNode;
  }

  private async createBreakdownHierarchy(
    rootNode: TrackNode,
    queryResult: QueryResult,
    aggColumns: ReadonlyArray<string>,
    sliceColumns: ReadonlyArray<string>,
    pivotColumns: ReadonlyArray<string>,
  ): Promise<void> {
    const cache: Map<string, Map<string, TrackNode>> = new Map();
    cache.set(rootNode.key, new Map<string, TrackNode>());

    const iter = queryResult.iter({});
    for (; iter.valid(); iter.next()) {
      let state: {currentNode: TrackNode; currentFilters: Filter[]} = {
        currentNode: rootNode,
        currentFilters: [],
      };

      state = await this.processRowForColumns(
        iter,
        state,
        aggColumns,
        cache,
        (name, filters) => this.createCounterTrackNode(name, filters),
      );

      state = await this.processRowForColumns(
        iter,
        state,
        sliceColumns,
        cache,
        (name, filters, colIndex) =>
          this.createSliceTrackNode(name, filters, colIndex, false),
      );

      state = await this.processRowForColumns(
        iter,
        state,
        pivotColumns,
        cache,
        (name, filters, colIndex) =>
          this.createSliceTrackNode(name, filters, colIndex, true),
      );
    }
  }

  private async processRowForColumns(
    iter: {get: (col: string) => SqlValue},
    {
      currentNode,
      currentFilters,
    }: {currentNode: TrackNode; currentFilters: Filter[]},
    columns: ReadonlyArray<string>,
    cache: Map<string, Map<string, TrackNode>>,
    createNode: (
      name: string,
      filters: Filter[],
      colIndex: number,
    ) => Promise<TrackNode>,
  ): Promise<{currentNode: TrackNode; currentFilters: Filter[]}> {
    for (let colIndex = 0; colIndex < columns.length; colIndex++) {
      let children = cache.get(currentNode.key);
      if (!children) {
        children = new Map<string, TrackNode>();
        cache.set(currentNode.key, children);
      }
      const colName = columns[colIndex]!;
      const colResRaw = iter.get(colName);
      const childName = colResRaw === null ? 'NULL' : colResRaw.toString();

      currentFilters.push({
        columnName: colName,
        value: childName,
      });

      let childNode = children.get(childName);
      if (!childNode) {
        childNode = await createNode(childName, currentFilters, colIndex);
        currentNode.addChildInOrder(childNode);
        children.set(childName, childNode);
      }
      currentNode = childNode;
    }
    return {currentNode, currentFilters};
  }

  private async createSliceTrackNode(
    title: string,
    newFilters: Filter[],
    columnIndex: number,
    isPivot: boolean,
  ): Promise<TrackNode> {
    return this.createTrackNode(title, newFilters, (filtersClause) => {
      // Pivot tracks render the joined sub-intervals (one slice per joined row)
      // on the pivot's own timeline; each fanned row is a distinct slice, so a
      // synthetic row id is used. Slice tracks render the source intervals once,
      // collapsing the pivot join's fan-out in the shared projection. When a real
      // sliceIdColumn is supplied the fan-out collapses via DISTINCT keyed on
      // that id (kept so the details panel can resolve the slice); otherwise the
      // id is a per-row ROW_NUMBER that would defeat DISTINCT, so dedupe on the
      // displayed columns and assign the synthetic id afterwards.
      const sliceCol = this.sliceColNames[columnIndex];
      const src = isPivot
        ? `
            SELECT ROW_NUMBER() OVER () AS id, pivot_ts AS ts, pivot_dur AS dur,
                   ${this.pivotColNames[columnIndex]} AS name
            FROM ${this.projectedTableName}
            ${filtersClause}
          `
        : this.props.sliceIdColumn !== undefined
          ? `
              SELECT DISTINCT id, slice_ts AS ts, slice_dur AS dur,
                     ${sliceCol} AS name
              FROM ${this.projectedTableName}
              ${filtersClause}
            `
          : `
              SELECT ROW_NUMBER() OVER () AS id, ts, dur, name
              FROM (
                SELECT DISTINCT slice_ts AS ts, slice_dur AS dur,
                       ${sliceCol} AS name
                FROM ${this.projectedTableName}
                ${filtersClause}
              )
            `;
      if (this.detailsPanelId !== undefined) {
        return BREAKDOWN_SLICE_TRACK_RENDERER.bind({
          sqlSource: src,
          detailsPanelId: this.detailsPanelId,
        });
      }
      return QUERY_SLICE_TRACK_RENDERER.bind({
        sqlSource: src,
        hasId: true,
        hasDur: true,
        hasName: true,
      });
    });
  }

  // Peak value of every counter node in one query, keyed like the node's
  // filters (level, then its breakdown keys). One per-node MAX query instead
  // was round-trip bound with tens of thousands of nodes.
  private async loadPeaks(): Promise<void> {
    const cols = ['level', ...this.aggColNames].join(', ');
    const res = await this.props.trace.engine.query(`
      FROM ${this.segmentsTableName}
      |> AGGREGATE MAX(value) AS peak GROUP BY ${cols}
    `);
    for (const it = res.iter({level: NUM, peak: NUM}); it.valid(); it.next()) {
      const keys = this.aggColNames.slice(0, it.level).map((k) => {
        const v = it.get(k);
        return v === null ? 'NULL' : v.toString();
      });
      this.peaks.set([`${it.level}`, ...keys].join('\0'), it.peak);
    }
  }

  private async createCounterTrackNode(
    name: string,
    newFilters: Filter[],
  ): Promise<TrackNode> {
    // A counter node's filters are exactly the breakdown columns above it, so
    // its level in the hierarchy is the number of filters; the level selects
    // its segments in the shared segments table.
    const filters: Filter[] = [
      {columnName: 'level', value: `${newFilters.length}`},
      ...newFilters,
    ];
    const sortOrder = this.props.sortTracks
      ? (this.peaks.get(filters.map((f) => f.value).join('\0')) ?? 0)
      : undefined;
    const description =
      newFilters.length === 0 ? this.props.description : undefined;
    return this.createTrackNode(
      name,
      filters,
      (filtersClause) =>
        // Lazy: getAggregationQuery is a cheap filter over the shared segments
        // table, and CounterTrack's useData fires it only on render — nothing is
        // materialized per node at trace load.
        QUERY_COUNTER_TRACK_RENDERER.bind({
          sqlSource: `
            SELECT ts, value
            FROM (${this.getAggregationQuery(filtersClause)})
          `,
          ...(description !== undefined ? {description} : {}),
        }),
      sortOrder,
    );
  }

  private async createTrackNode(
    name: string,
    filters: Filter[],
    createBinding: (filtersClause: string) => TrackRendererBinding<unknown>,
    sortOrder?: number,
  ): Promise<TrackNode> {
    const filtersClause =
      filters.length > 0 ? `\nWHERE ${buildFilterSqlClause(filters)}` : '';

    return new TrackNode({
      name,
      renderer: createBinding(filtersClause),
      sortOrder: sortOrder !== undefined ? -sortOrder : undefined,
    });
  }
}

function buildFilterSqlClause(filters: Filter[]) {
  return filters.map((filter) => `${filterToSql(filter)}`).join(' AND ');
}

function filterToSql(filter: Filter) {
  const {columnName, value} = filter;

  const filterValue: SqlValue | undefined = toSqlValue(value);
  return `${columnName} = ${filterValue === undefined ? '' : filterValue}`;
}

function toSqlValue(input: string | undefined): string | number | bigint {
  if (input === undefined) {
    return '';
  }

  const num = Number(input);
  if (!isNaN(num) && String(num) == input.trim()) {
    return num;
  }

  try {
    return BigInt(input);
  } catch {
    return sqliteString(input);
  }
}
