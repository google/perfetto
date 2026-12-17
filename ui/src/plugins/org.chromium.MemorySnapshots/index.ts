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
import {Duration, Time, type time} from '../../base/time';
import {materialColorScheme} from '../../components/colorizer';
import {asUpid} from '../../components/sql_utils/core_types';
import {
  getProcessInfo,
  getProcessName,
} from '../../components/sql_utils/process';
import {SliceTrack} from '../../components/tracks/slice_track';
import {DataGrid} from '../../components/widgets/datagrid/datagrid';
import type {ColumnSchema} from '../../components/widgets/datagrid/datagrid_schema';
import {SQLDataSource} from '../../components/widgets/datagrid/sql_data_source';
import type {SQLTableSchema} from '../../components/widgets/datagrid/sql_schema';
import {Timestamp} from '../../components/widgets/timestamp';
import type {TrackEventDetailsPanel} from '../../public/details_panel';
import type {PerfettoPlugin} from '../../public/plugin';
import type {Trace} from '../../public/trace';
import {
  defineTrackComponent,
  defineTrackRendererId,
  PROCESS_FACET,
  type TrackComponentInstance,
} from '../../public/track';
import {TrackNode} from '../../public/workspace';
import {SourceDataset} from '../../trace_processor/dataset';
import {LONG, NUM, NUM_NULL, STR_NULL} from '../../trace_processor/query_result';
import {createPerfettoTable} from '../../trace_processor/sql_utils';
import {DetailsShell} from '../../widgets/details_shell';
import {Select} from '../../widgets/select';
import ProcessThreadGroupsPlugin from '../dev.perfetto.ProcessThreadGroups';

interface SnapshotInfo {
  id: number;
  name: string;
}

function renderSize(value: unknown): string {
  if (value === null || value === undefined) return '';
  return Number(value).toLocaleString();
}

const UI_SCHEMA: ColumnSchema = {
  path: {
    title: 'Path',
    columnType: 'text',
  },
  size: {
    title: 'Size',
    columnType: 'quantitative',
    cellRenderer: (value) => renderSize(value),
  },
  effective_size: {
    title: 'Effective Size',
    columnType: 'quantitative',
    cellRenderer: (value) => renderSize(value),
  },
  all_args: {
    title: 'All Args',
    columnType: 'text',
  },
  args: {
    title: 'Args',
    parameterized: true,
  },
};

// SQL schema for memory_snapshot_node with args support
function createMemorySnapshotSchema(snapshotId: number): SQLTableSchema {
  const query = `(
    SELECT
      SUBSTR(path, LENGTH(RTRIM(path, REPLACE(path, '/', ''))) + 1) AS path,
      id,
      parent_node_id,
      size,
      effective_size
    FROM memory_snapshot_node
    WHERE process_snapshot_id = ${snapshotId}
  )`;
  return {
    tableOrSubquery: query,
    columns: {
      id: {},
      parent_node_id: {},
      path: {},
      size: {},
      effective_size: {},
      all_args: {
        expression: (alias) =>
          `__intrinsic_arg_set_to_json(${alias}.arg_set_id)`,
      },
      args: {
        expression: (alias, key) =>
          `extract_arg(${alias}.arg_set_id, '${key}')`,
        parameterized: true,
        parameterKeysQuery: (tableOrSubquery, alias) => `
            SELECT DISTINCT args.key
            FROM ${tableOrSubquery} AS ${alias}
            JOIN args ON args.arg_set_id = ${alias}.arg_set_id
            WHERE args.key IS NOT NULL
            ORDER BY args.key
            LIMIT 1000
          `,
      },
    },
  };
}

interface SnapshotTabAttrs {
  trace: Trace;
  snapshotId: number;
}

class SnapshotTab implements m.ClassComponent<SnapshotTabAttrs> {
  private dataSource?: SQLDataSource;

  view({attrs}: m.CVnode<SnapshotTabAttrs>) {
    const {trace, snapshotId} = attrs;

    // Create data source lazily
    if (!this.dataSource) {
      this.dataSource = new SQLDataSource({
        engine: trace.engine,
        ...createMemorySnapshotSchema(snapshotId),
      });
    }

    return m(DataGrid, {
      schema: UI_SCHEMA,
      data: this.dataSource,
      fillHeight: true,
      initialTree: {
        idField: 'id',
        parentIdField: 'parent_node_id',
        treeColumn: 'path',
      },
      initialColumns: [
        {id: 'path', field: 'path'},
        {id: 'size', field: 'size'},
        {id: 'effective_size', field: 'effective_size'},
      ],
    });
  }
}

class MemorySnapshotDetailsPanel implements TrackEventDetailsPanel {
  private processName?: string;

  constructor(
    private readonly trace: Trace,
    private readonly upid: number,
    private readonly snapshotId: number,
    private readonly ts: time,
  ) {}

  async load(): Promise<void> {
    const info = await getProcessInfo(this.trace.engine, asUpid(this.upid));
    this.processName = getProcessName(info) ?? `upid: ${this.upid}`;
  }

  render(): m.Children {
    return m(
      DetailsShell,
      {
        title: this.processName ?? 'Process',
        description: m('span', [
          'Chrome memory snapshot at ',
          m(Timestamp, {trace: this.trace, ts: this.ts}),
        ]),
        fillHeight: true,
      },
      m(SnapshotTab, {
        key: this.snapshotId,
        trace: this.trace,
        snapshotId: this.snapshotId,
      }),
    );
  }
}

class MemorySnapshotsTab implements m.ClassComponent<{trace: Trace}> {
  private snapshots?: SnapshotInfo[];
  private selectedSnapshotId?: number;

  async loadSnapshots(trace: Trace) {
    // Query snapshot IDs with process names
    const result = await trace.engine.query(`
      SELECT
        pms.id AS process_snapshot_id,
        p.name AS process_name
      FROM process_memory_snapshot pms
      LEFT JOIN process p ON pms.upid = p.id
      WHERE pms.id IN (SELECT DISTINCT process_snapshot_id FROM memory_snapshot_node)
      ORDER BY pms.id
    `);
    this.snapshots = [];
    for (
      const it = result.iter({
        process_snapshot_id: NUM,
        process_name: STR_NULL,
      });
      it.valid();
      it.next()
    ) {
      const id = it.process_snapshot_id;
      const processName = it.process_name ?? 'Unknown';
      this.snapshots.push({
        id,
        name: `${processName} (${id})`,
      });
    }
    // Select first snapshot by default
    if (this.snapshots.length > 0) {
      this.selectedSnapshotId = this.snapshots[0]!.id;
    }
  }

  view({attrs}: m.CVnode<{trace: Trace}>) {
    const {trace} = attrs;

    // Load snapshots if not yet loaded
    if (this.snapshots === undefined) {
      this.loadSnapshots(trace);
      return m(DetailsShell, {
        title: 'Memory Snapshots',
        description: 'Loading...',
        fillHeight: true,
      });
    }

    if (this.snapshots.length === 0) {
      return m(DetailsShell, {
        title: 'Memory Snapshots',
        description: 'No memory snapshots found',
        fillHeight: true,
      });
    }

    return m(
      DetailsShell,
      {
        title: 'Memory Snapshots',
        description: m(
          Select,
          {
            value: String(this.selectedSnapshotId),
            onchange: (e: Event) => {
              const target = e.target as HTMLSelectElement;
              this.selectedSnapshotId = Number(target.value);
            },
          },
          this.snapshots.map((snapshot) =>
            m('option', {value: String(snapshot.id)}, snapshot.name),
          ),
        ),
        fillHeight: true,
      },
      this.selectedSnapshotId !== undefined &&
        m(SnapshotTab, {
          key: this.selectedSnapshotId,
          trace,
          snapshotId: this.selectedSnapshotId,
        }),
    );
  }
}

const SNAPSHOTS_TABLE = '_chrome_memory_snapshots';

export const MEMORY_SNAPSHOT_TRACK_PARAMS_SCHEMA = z.object({
  upid: z.number(),
});

export type MemorySnapshotTrackParams = z.infer<
  typeof MEMORY_SNAPSHOT_TRACK_PARAMS_SCHEMA
>;

export const MEMORY_SNAPSHOT_TRACK_RENDERER = defineTrackRendererId(
  'org.chromium.MemorySnapshots.Track',
  MEMORY_SNAPSHOT_TRACK_PARAMS_SCHEMA,
);

function registerMemorySnapshotTrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(MEMORY_SNAPSHOT_TRACK_RENDERER.id) !==
    undefined
  ) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<MemorySnapshotTrackParams>({
      id: MEMORY_SNAPSHOT_TRACK_RENDERER.id,
      schema: MEMORY_SNAPSHOT_TRACK_PARAMS_SCHEMA,
      createInstance: ({
        trackKey,
      }): TrackComponentInstance<MemorySnapshotTrackParams> => {
        let currentParams: MemorySnapshotTrackParams | undefined;

        const sliceTrack = SliceTrack.create({
          trace,
          uri: trackKey,
          dataset: () =>
            new SourceDataset({
              src: SNAPSHOTS_TABLE,
              schema: {id: NUM, ts: LONG},
              filter: {col: 'upid', eq: currentParams?.upid ?? -1},
            }),
          colorizer: () => materialColorScheme('chart'),
          tooltip: () => 'Chrome memory snapshot',
          detailsPanel: (row) =>
            new MemorySnapshotDetailsPanel(
              trace,
              currentParams?.upid ?? -1,
              row.id,
              Time.fromRaw(row.ts),
            ),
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
          SELECT ts
          FROM ${SNAPSHOTS_TABLE}
          WHERE id = ${eventId} AND upid = ${params.upid}
        `);
        const row = res.maybeFirstRow({ts: LONG});
        if (row === undefined) return undefined;
        return {
          ts: Time.fromRaw(row.ts),
          dur: Duration.ZERO,
        };
      },
      async findAdjacentEvent(eventId, direction, params) {
        const windowFunc = direction === 'next' ? 'LEAD' : 'LAG';
        const res = await trace.engine.query(`
          WITH cte AS (
            SELECT
              id,
              ${windowFunc}(id) OVER (ORDER BY ts, id) AS adjacentId
            FROM ${SNAPSHOTS_TABLE}
            WHERE upid = ${params.upid}
          )
          SELECT adjacentId FROM cte WHERE id = ${eventId}
        `);
        const adjacentId = res.maybeFirstRow({
          adjacentId: NUM_NULL,
        })?.adjacentId;
        return adjacentId ?? undefined;
      },
      detailsPanel(sel, params) {
        return new MemorySnapshotDetailsPanel(
          trace,
          params.upid,
          sel.eventId,
          sel.ts,
        );
      },
    }),
  );
}

function trackUri(upid: number): string {
  return `/process_${upid}/chrome_memory_snapshots`;
}

export default class implements PerfettoPlugin {
  static readonly id = 'org.chromium.MemorySnapshots';
  static readonly description =
    'Displays Chrome memory snapshot nodes in a hierarchical tree view and timeline tracks.';
  static readonly dependencies = [ProcessThreadGroupsPlugin];

  async onTraceLoad(trace: Trace) {
    await createPerfettoTable({
      engine: trace.engine,
      name: SNAPSHOTS_TABLE,
      as: `
        SELECT
          pms.id AS id,
          pms.upid AS upid,
          ms.timestamp AS ts
        FROM process_memory_snapshot pms
        JOIN memory_snapshot ms ON pms.snapshot_id = ms.id
        WHERE pms.id IN (SELECT DISTINCT process_snapshot_id FROM memory_snapshot_node)
      `,
    });

    registerMemorySnapshotTrackRenderer(trace);

    const upids = await this.getUpids(trace);
    const groupsPlugin = trace.plugins.getPlugin(ProcessThreadGroupsPlugin);

    for (const upid of upids) {
      const group = groupsPlugin.getGroupForProcess(upid);
      if (!group) continue;

      const uri = trackUri(upid);
      group.addChildInOrder(
        new TrackNode({
          uri,
          name: 'Chrome memory snapshots',
          sortOrder: -24,
          renderer: MEMORY_SNAPSHOT_TRACK_RENDERER.bind({upid}),
          facets: [PROCESS_FACET.bind({upid})],
        }),
      );
    }

    trace.tabs.registerTab({
      uri: 'org.chromium.MemorySnapshotsTab',
      isEphemeral: false,
      content: {
        getTitle: () => 'Memory Snapshots',
        render: () => m(MemorySnapshotsTab, {trace}),
      },
    });
  }

  private async getUpids(trace: Trace): Promise<ReadonlyArray<number>> {
    const result = await trace.engine.query(
      `SELECT DISTINCT upid FROM ${SNAPSHOTS_TABLE} ORDER BY upid`,
    );
    const upids: number[] = [];
    for (const it = result.iter({upid: NUM}); it.valid(); it.next()) {
      upids.push(it.upid);
    }
    return upids;
  }
}
