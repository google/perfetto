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

import {ensureExists} from '../base/assert';
import {
  AsyncMemo,
  AtomicTaskQueue,
  type AsyncMemoResult,
} from '../base/async_memo';
import type {Engine} from '../trace_processor/engine';
import {
  createVirtualTable,
  type DisposableSqlEntity,
} from '../trace_processor/sql_utils';
import {
  NUM,
  NUM_NULL,
  STR,
  STR_NULL,
  UNKNOWN,
} from '../trace_processor/query_result';
import type {
  TreeExplorerData,
  TreeExplorerOptionalAction,
  TreeExplorerOptionalMarker,
  TreeExplorerPropertyDefinition,
  TreeExplorerState,
} from '../widgets/tree_explorer';
import {metricId} from '../widgets/tree_explorer';
import type {Trace} from '../public/trace';
import {sqliteString} from '../base/string_utils';
import {parseUserFilterRegex} from '../widgets/flamegraph_regex';

export interface TreeExplorerQueryColumn {
  // The name of the column in SQL.
  readonly name: string;

  // The human readable name describing the contents of the column.
  readonly displayName: string;

  // Function that determines whether the property should be displayed for a
  // given node.
  readonly isVisible?: (value: string) => boolean;
}

export interface AggTreeExplorerQueryColumn extends TreeExplorerQueryColumn {
  // The aggregation to be run when nodes are merged together in the tree.
  readonly mergeAggregation: 'ONE_OR_SUMMARY' | 'SUM' | 'CONCAT_WITH_COMMA';

  // Optional numeric column of `statement` holding the property's value in
  // the baseline (see TreeExplorerQueryMetric.baselineColumn), merged the same
  // way.
  readonly baselineName?: string;
}

export interface TreeExplorerQueryMetric {
  // Stable identity used in persisted state. Defaults to `name`.
  readonly id?: string;

  // The human readable name of the metric: will be shown to the user to change
  // between metrics.
  readonly name: string;

  // The human readable SI-style unit of `selfValue`. Values will be shown to
  // the user suffixed with this.
  readonly unit: string;

  // Where the measure came from. Undefined is treated as ADDED.
  readonly provenance?: 'DEFAULT' | 'ADDED';

  // Label for the name column in copy stack table and tooltip.
  // Examples: "Symbol", "Slice", "Class". Defaults to "Name".
  readonly nameColumnLabel?: string;

  // SQL statement which need to be run in preparation for being able to execute
  // `statement`.
  readonly dependencySql?: string;

  // A single SQL statement which returns the columns `id`, `parentId`, `name`
  // `selfValue`, all columns specified by `unaggregatableProperties` and
  // `aggregatableProperties`.
  readonly statement: string;

  // Optional numeric column of `statement` holding each row's value in a
  // baseline to compare the tree with. Nodes are merged the same way for both
  // values, so each node also gets its values in the baseline, and nodes are
  // laid out by their value in both trees.
  readonly baselineColumn?: string;

  // Additional contextual columns containing data which should not be merged
  // between sibling nodes, even if they have the same name.
  //
  // Examples include the mapping that a name comes from, the heap graph root
  // type etc.
  //
  // Note: the name is always unaggregatable and should not be specified here.
  readonly unaggregatableProperties?: ReadonlyArray<TreeExplorerQueryColumn>;

  // Additional contextual columns containing data which will be displayed to
  // the user if there is no merging. If there is merging, currently the value
  // will not be shown.
  //
  // Examples include the source file and line number.
  readonly aggregatableProperties?: ReadonlyArray<AggTreeExplorerQueryColumn>;

  // Optional actions to be taken on the tree nodes. Accessible from the
  // flamegraph tooltip.
  //
  // Examples include showing a table of objects from a class reference
  // hierarchy.
  readonly optionalNodeActions?: ReadonlyArray<TreeExplorerOptionalAction>;

  // Optional actions to be taken on the tree root. Accessible from the
  // flamegraph tooltip.
  //
  // Examples include showing a table of objects from a class reference
  // hierarchy.
  readonly optionalRootActions?: ReadonlyArray<TreeExplorerOptionalAction>;

  // Optional marker to be displayed on nodes. Marker appears as a visual
  // indicator (small dot) on the left side of flamegraph nodes and is shown
  // in the tooltip. For an icon before the node's name, see the
  // TreeExplorerPanel `nodeIcon` attr.
  //
  // Examples include marking inlined functions, optimized code, etc.
  readonly optionalMarker?: TreeExplorerOptionalMarker;
}

export interface MetricsFromTableOrSubqueryOptions {
  readonly tableOrSubquery: string;
  readonly tableMetrics: ReadonlyArray<{
    id?: string;
    name: string;
    unit: string;
    columnName: string;
    provenance?: 'DEFAULT' | 'ADDED';
  }>;
  readonly dependencySql?: string;
  readonly unaggregatableProperties?: ReadonlyArray<TreeExplorerQueryColumn>;
  readonly aggregatableProperties?: ReadonlyArray<AggTreeExplorerQueryColumn>;
  readonly optionalActions?: ReadonlyArray<TreeExplorerOptionalAction>;
  readonly nameColumnLabel?: string;
}

// Given a table and columns on those table (corresponding to metrics),
// returns an array of `TreeExplorerQueryMetric` structs which can be handed to
// a `TreeExplorerFetcher` (and rendered by TreeExplorerPanel).
//
// `tableOrSubquery` should have the columns `id`, `parentId`, `name` and all
// columns specified by `tableMetrics[].name`, `unaggregatableProperties` and
// `aggregatableProperties`.
export function metricsFromTableOrSubquery(
  opts: MetricsFromTableOrSubqueryOptions,
): TreeExplorerQueryMetric[] {
  const metrics = [];
  for (const {id, name, unit, columnName, provenance} of opts.tableMetrics) {
    metrics.push({
      id,
      name,
      unit,
      provenance,
      nameColumnLabel: opts.nameColumnLabel,
      dependencySql: opts.dependencySql,
      statement: `
        select *, ${columnName} as value
        from ${opts.tableOrSubquery}
      `,
      unaggregatableProperties: opts.unaggregatableProperties,
      aggregatableProperties: opts.aggregatableProperties,
      optionalNodeActions: opts.optionalActions,
    });
  }
  return metrics;
}

interface MetricTable extends AsyncDisposable {
  readonly metric: TreeExplorerQueryMetric;
  readonly table: DisposableSqlEntity;
  readonly unfilteredCumulativeValue: number;
  readonly unfilteredBaselineCumulativeValue: number;
  // The value columns of a diff (see computeTree) the operator has outputs
  // for: it has none for a column without values, e.g. when the source has no
  // rows.
  readonly diffColumns: ReadonlySet<string>;
}

// With a baseline, `value` holds each row's value in both trees, which lays
// the nodes out, and this column holds its current value.
const CURRENT_COLUMN = '_current';

interface MetricTableSlot {
  readonly metric: TreeExplorerQueryMetric;
  readonly memo: AsyncMemo<MetricTable>;
}

// Fetches tree explorer data by querying an `Engine`: turns a
// (metric, state) pair into the filtered tree the views display. Purely a
// data-layer object with no rendering; TreeExplorerPanel drives it.
export class TreeExplorerFetcher implements Disposable {
  private readonly slots: ReadonlyArray<MetricTableSlot>;
  private readonly dataMemo: AsyncMemo<TreeExplorerData>;

  constructor(
    private readonly trace: Trace,
    readonly metrics: ReadonlyArray<TreeExplorerQueryMetric>,
    queue = new AtomicTaskQueue(),
  ) {
    this.slots = metrics.map((metric) => ({
      metric,
      memo: new AsyncMemo<MetricTable>(queue),
    }));
    this.dataMemo = new AsyncMemo<TreeExplorerData>(queue);
  }

  // Disposal only *schedules* the drops on the queue, so that they land after
  // any in-flight query, hence there is nothing to await. It must stay
  // synchronous: callers may invoke this from inside a queued task (e.g. an
  // AsyncMemo evicting a cache entry), and awaiting a queued task from there
  // would deadlock.
  [Symbol.dispose](): void {
    this.dataMemo.dispose();
    for (const {memo} of this.slots) {
      memo.dispose();
    }
  }

  // Call once per render: returns the tree currently available for the
  // metric selected in `state` and schedules any needed work. `state.view`
  // must already be the effective view (see TreeExplorerPanel).
  use(state: TreeExplorerState): AsyncMemoResult<TreeExplorerData> {
    const index = this.metrics.findIndex(
      (x) => state.selectedMetricId === metricId(x),
    );
    const {metric, memo} = ensureExists(this.slots[index]);
    // The memo is dedicated to this metric, so its key is constant: the
    // table is created once and kept for the fetcher's lifetime.
    const table = memo.use({
      key: {},
      compute: () => this.createMetricTable(metric),
    }).data;

    if (table === undefined) {
      return {isPending: true};
    }

    return this.dataMemo.use({
      key: {
        metricIndex: index,
        filters: state.filters,
        addedMetricIds: state.addedMetricIds,
        view: state.view,
      },
      compute: () => computeTree(this.trace.engine, table, state),
    });
  }

  private async createMetricTable(
    metric: TreeExplorerQueryMetric,
  ): Promise<MetricTable> {
    if (metric.dependencySql !== undefined) {
      await this.trace.engine.query(metric.dependencySql);
    }
    const properties = [
      ...(metric.unaggregatableProperties ?? []),
      ...(metric.aggregatableProperties ?? []),
    ];
    const baseline = metric.baselineColumn;
    const sourceColumns = [
      's.id',
      's.parentId as parent_id',
      's.name',
      baseline === undefined ? 's.value' : `s.value + s.${baseline} as value`,
      ...properties.map((property) => `s.${property.name}`),
      ...(metric.aggregatableProperties ?? []).flatMap((property) =>
        property.baselineName === undefined
          ? []
          : [`s.${property.baselineName}`],
      ),
      ...(baseline === undefined
        ? []
        : [`s.value as ${CURRENT_COLUMN}`, `s.${baseline}`]),
    ];
    const table = await createVirtualTable({
      engine: this.trace.engine,
      using: `__intrinsic_flamegraph((
        select ${sourceColumns.join(', ')}
        from (${metric.statement}) s
      ))`,
    });
    try {
      const diffColumns = new Set<string>();
      let unfilteredCumulativeValue = 0;
      let unfilteredBaselineCumulativeValue = 0;
      if (baseline === undefined) {
        const result = await this.trace.engine.query(`
          select cumulative_value
          from ${table.name}(__intrinsic_flamegraph_config(
            'value', 'value',
            'view', 'TOP_DOWN'
          ))
          where __intrinsic_flamegraph_find(_tree_id, 'SUPER_ROOT')
        `);
        unfilteredCumulativeValue = result.firstRow({
          cumulative_value: NUM,
        }).cumulative_value;
      } else {
        const names = [CURRENT_COLUMN, baseline].map((column) =>
          sqliteString(`cumulative_${column}`),
        );
        const outputs = await this.trace.engine.query(`
          select name from pragma_table_info(${sqliteString(table.name)})
          where name in (${names.join(', ')})
        `);
        for (const it = outputs.iter({name: STR}); it.valid(); it.next()) {
          diffColumns.add(it.name.substring('cumulative_'.length));
        }
        if (diffColumns.size > 0) {
          const hasCurrent = diffColumns.has(CURRENT_COLUMN);
          const hasBaseline = diffColumns.has(baseline);
          const configArgs = [
            `'value', 'value'`,
            ...(hasCurrent ? [`'value', ${sqliteString(CURRENT_COLUMN)}`] : []),
            ...(hasBaseline ? [`'value', ${sqliteString(baseline)}`] : []),
            `'view', 'TOP_DOWN'`,
          ];
          const totals = await this.trace.engine.query(`
            select
              ${hasCurrent ? `coalesce(sum(self_${CURRENT_COLUMN}), 0)` : '0'} as currentTotal,
              ${hasBaseline ? `coalesce(sum(self_${baseline}), 0)` : '0'} as baselineTotal
            from ${table.name}(__intrinsic_flamegraph_config(${configArgs.join(', ')}))
          `);
          const row = totals.firstRow({currentTotal: NUM, baselineTotal: NUM});
          unfilteredCumulativeValue = row.currentTotal;
          unfilteredBaselineCumulativeValue = row.baselineTotal;
        }
      }
      return {
        metric,
        table,
        unfilteredCumulativeValue,
        unfilteredBaselineCumulativeValue,
        diffColumns,
        [Symbol.asyncDispose]: () => table[Symbol.asyncDispose](),
      };
    } catch (error) {
      await table[Symbol.asyncDispose]();
      throw error;
    }
  }
}

async function computeTree(
  engine: Engine,
  metricTable: MetricTable,
  {filters, view}: TreeExplorerState,
): Promise<TreeExplorerData> {
  const {
    unaggregatableProperties,
    aggregatableProperties,
    optionalNodeActions,
    optionalRootActions,
    optionalMarker,
    baselineColumn,
  } = metricTable.metric;
  const agg = aggregatableProperties ?? [];
  const aggCols = agg.map((x) => x.name);
  const unagg = unaggregatableProperties ?? [];
  const unaggCols = unagg.map((x) => x.name);
  const nodeActions = optionalNodeActions ?? [];
  const rootActions = optionalRootActions ?? [];

  // Convert the UI syntax into finished patterns and explicit flags before
  // passing them to the operator.
  const configArgs = [`'view', ${sqliteString(view.kind)}`, `'value', 'value'`];
  if (view.kind === 'PIVOT' || view.kind === 'FROM_FRAME') {
    const filter = view.kind === 'PIVOT' ? view.pivot : view.pattern;
    const regex = parseUserFilterRegex(filter);
    configArgs.push(
      `'view_pattern', ${sqliteString(regex.pattern)}, ` +
        sqliteString(regex.flags),
    );
  }
  for (const filter of filters) {
    if (filter.kind !== 'OPTIONS') {
      const regex = parseUserFilterRegex(filter.filter);
      configArgs.push(
        `'filter', ${sqliteString(filter.kind)}, ` +
          `${sqliteString(regex.pattern)}, ${sqliteString(regex.flags)}`,
      );
    }
  }
  for (const column of unaggCols) {
    configArgs.push(`'grouping', ${sqliteString(column)}`);
  }
  for (const column of agg) {
    configArgs.push(
      `'aggregate', ${sqliteString(column.mergeAggregation)}, ` +
        `${sqliteString(column.name)}, ${sqliteString(column.name)}`,
    );
    if (column.baselineName !== undefined) {
      configArgs.push(
        `'aggregate', ${sqliteString(column.mergeAggregation)}, ` +
          `${sqliteString(column.baselineName)}, ` +
          sqliteString(column.baselineName),
      );
    }
  }
  const aggBaselineCols = agg.flatMap((x) =>
    x.baselineName === undefined ? [] : [x.baselineName],
  );
  // With a baseline, the current and baseline values come from extra value
  // columns, each with self_<name> and cumulative_<name> outputs. A column
  // without values is 0 everywhere.
  const diffValue = (column: string) => {
    if (!metricTable.diffColumns.has(column)) {
      return {self: '0', cumulative: '0'};
    }
    configArgs.push(`'value', ${sqliteString(column)}`);
    return {self: `self_${column}`, cumulative: `cumulative_${column}`};
  };
  const current =
    baselineColumn === undefined
      ? {self: 'self_value', cumulative: 'cumulative_value'}
      : diffValue(CURRENT_COLUMN);
  const baseline =
    baselineColumn === undefined ? undefined : diffValue(baselineColumn);

  const outputColumns = [
    '_tree_id as id',
    'IFNULL(_tree_parent_id, -1) as parentId',
    'depth',
    `IIF(IFNULL(name, '') = '', 'unknown', name) as name`,
    `${current.self} as selfValue`,
    `${current.cumulative} as cumulativeValue`,
    'parent_cumulative_value as parentCumulativeValue',
    'x_start as xStart',
    'x_end as xEnd',
    ...unaggCols,
    ...aggCols,
    ...aggBaselineCols,
    `${baseline?.cumulative ?? 'NULL'} as baselineCumulativeValue`,
    `${baseline?.self ?? 'NULL'} as baselineSelfValue`,
  ];

  // The operator emits rows pre-ordered for rendering with layout geometry
  // attached; nodes with no cumulative value are invisible and skipped.
  const res = await engine.query(`
    select ${outputColumns.join(', ')}
    from ${metricTable.table.name}(
      __intrinsic_flamegraph_config(${configArgs.join(', ')})
    )
    where cumulative_value > 0
  `);

  const it = res.iter({
    id: NUM,
    parentId: NUM,
    depth: NUM,
    name: STR,
    selfValue: NUM,
    cumulativeValue: NUM,
    parentCumulativeValue: NUM_NULL,
    xStart: NUM,
    xEnd: NUM,
    ...Object.fromEntries(unaggCols.map((m) => [m, STR_NULL])),
    ...Object.fromEntries(
      [...aggCols, ...aggBaselineCols].map((m) => [m, UNKNOWN]),
    ),
    baselineCumulativeValue: NUM_NULL,
    baselineSelfValue: NUM_NULL,
  });
  let postiveRootsValue = 0;
  let negativeRootsValue = 0;
  let postiveRootsBaselineValue = 0;
  let negativeRootsBaselineValue = 0;
  let maxGrowth = 0;
  let maxShrink = 0;
  let minDepth = 0;
  let maxDepth = 0;
  const nodes = [];
  for (; it.valid(); it.next()) {
    const properties = new Map<string, TreeExplorerPropertyDefinition>();
    for (const a of unagg) {
      const r = it.get(a.name);
      if (r !== null) {
        const value = r as string;
        properties.set(a.name, {
          displayName: a.displayName,
          value,
          isVisible: a.isVisible ? a.isVisible(value) : true,
          isAggregatable: false,
        });
      }
    }
    for (const a of agg) {
      const r = it.get(a.name);
      const baselineValue =
        a.baselineName === undefined ? null : it.get(a.baselineName);
      if (r !== null || baselineValue !== null) {
        // UNKNOWN-typed aggregations (e.g. SUM) can yield number/bigint. A
        // property with a baseline is numeric, so a missing value is 0.
        const value = r === null ? '0' : String(r);
        properties.set(a.name, {
          displayName: a.displayName,
          value,
          baselineValue:
            baselineValue === null ? undefined : String(baselineValue),
          isVisible: a.isVisible ? a.isVisible(value) : true,
          isAggregatable: true,
        });
      }
    }

    // Evaluate marker
    const propertyValues = new Map(
      [...properties].map(([k, v]) => [k, v.value]),
    );
    let marker: string | undefined;
    if (optionalMarker && optionalMarker.isVisible(propertyValues)) {
      marker = optionalMarker.name;
    }

    nodes.push({
      id: it.id,
      parentId: it.parentId,
      depth: it.depth,
      name: it.name,
      selfValue: it.selfValue,
      cumulativeValue: it.cumulativeValue,
      parentCumulativeValue: it.parentCumulativeValue ?? undefined,
      xStart: it.xStart,
      xEnd: it.xEnd,
      properties,
      marker,
      propertyValues,
      baselineCumulativeValue: it.baselineCumulativeValue ?? undefined,
      baselineSelfValue: it.baselineSelfValue ?? undefined,
    });
    if (it.depth === 1) {
      postiveRootsValue += it.cumulativeValue;
      postiveRootsBaselineValue += it.baselineCumulativeValue ?? 0;
    } else if (it.depth === -1) {
      negativeRootsValue += it.cumulativeValue;
      negativeRootsBaselineValue += it.baselineCumulativeValue ?? 0;
    }
    if (it.baselineCumulativeValue !== null) {
      const change = it.cumulativeValue - it.baselineCumulativeValue;
      maxGrowth = Math.max(maxGrowth, change);
      maxShrink = Math.max(maxShrink, -change);
    }
    minDepth = Math.min(minDepth, it.depth);
    maxDepth = Math.max(maxDepth, it.depth);
  }
  return {
    nodes,
    allRootsCumulativeValue:
      view.kind === 'BOTTOM_UP' ? negativeRootsValue : postiveRootsValue,
    diff:
      baselineColumn === undefined
        ? undefined
        : {
            allRootsBaselineCumulativeValue:
              view.kind === 'BOTTOM_UP'
                ? negativeRootsBaselineValue
                : postiveRootsBaselineValue,
            unfilteredBaselineCumulativeValue:
              metricTable.unfilteredBaselineCumulativeValue,
            maxGrowth,
            maxShrink,
          },
    unfilteredCumulativeValue: metricTable.unfilteredCumulativeValue,
    minDepth,
    maxDepth,
    nodeActions,
    rootActions,
  };
}
