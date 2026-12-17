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
import {Duration, Time} from '../../base/time';
import {SliceTrack} from '../../components/tracks/slice_track';
import {Timestamp} from '../../components/widgets/timestamp';
import type {TrackEventDetailsPanel} from '../../public/details_panel';
import type {PerfettoPlugin} from '../../public/plugin';
import type {Trace} from '../../public/trace';
import {
  defineTrackComponent,
  defineTrackRendererId,
  type TrackComponentInstance,
} from '../../public/track';
import {TrackNode} from '../../public/workspace';
import {SourceDataset} from '../../trace_processor/dataset';
import {
  LONG,
  NUM,
  NUM_NULL,
  STR,
  STR_NULL,
} from '../../trace_processor/query_result';
import {DetailsShell} from '../../widgets/details_shell';
import {GridLayout, GridLayoutColumn} from '../../widgets/grid_layout';
import {Section} from '../../widgets/section';
import {Tree, TreeNode} from '../../widgets/tree';
import StandardGroupsPlugin from '../dev.perfetto.StandardGroups';

export const CLOCK_SNAPSHOT_TRACK_PARAMS_SCHEMA = z.object({});

export type ClockSnapshotTrackParams = z.infer<
  typeof CLOCK_SNAPSHOT_TRACK_PARAMS_SCHEMA
>;

export const CLOCK_SNAPSHOT_TRACK_RENDERER = defineTrackRendererId(
  'dev.perfetto.ClockSnapshotTrack',
  CLOCK_SNAPSHOT_TRACK_PARAMS_SCHEMA,
);

const CLOCK_SNAPSHOT_SQL = `
  SELECT
    id,
    ts,
    'Snapshot' as name,
    clock_id,
    clock_name,
    clock_value,
    snapshot_id,
    machine_id,
    0 as dur
  FROM clock_snapshot
`;

const CLOCK_SNAPSHOT_SCHEMA = {
  id: NUM,
  ts: LONG,
  dur: LONG,
  name: STR,
  clock_id: NUM,
  clock_name: STR_NULL,
  clock_value: LONG,
  snapshot_id: NUM,
  machine_id: NUM,
};

interface ClockSnapshotRow {
  readonly id: number;
  readonly ts: bigint;
  readonly clock_id: number;
  readonly clock_name: string | null;
  readonly clock_value: bigint;
  readonly snapshot_id: number;
  readonly machine_id: number;
}

function renderClockSnapshotDetails(
  trace: Trace,
  row: ClockSnapshotRow,
): m.Children {
  return m(
    DetailsShell,
    {title: 'Clock Snapshot'},
    m(
      GridLayout,
      m(
        GridLayoutColumn,
        m(
          Section,
          {title: 'Details'},
          m(
            Tree,
            m(TreeNode, {left: 'ID', right: row.id}),
            m(TreeNode, {
              left: 'Timestamp',
              right: m(Timestamp, {trace, ts: Time.fromRaw(row.ts)}),
            }),
            m(TreeNode, {left: 'clock_id', right: row.clock_id}),
            m(TreeNode, {
              left: 'clock_name',
              right: row.clock_name ?? 'NULL',
            }),
            m(TreeNode, {
              left: 'clock_value',
              right: row.clock_value.toLocaleString(),
            }),
            m(TreeNode, {left: 'snapshot_id', right: row.snapshot_id}),
            m(TreeNode, {left: 'machine_id ', right: row.machine_id}),
          ),
        ),
      ),
    ),
  );
}

class ClockSnapshotDetailsPanel implements TrackEventDetailsPanel {
  private row?: ClockSnapshotRow;

  constructor(
    private readonly trace: Trace,
    private readonly eventId: number,
  ) {}

  async load() {
    const res = await this.trace.engine.query(`
      SELECT
        id,
        ts,
        clock_id,
        clock_name,
        clock_value,
        snapshot_id,
        machine_id
      FROM clock_snapshot
      WHERE id = ${this.eventId}
    `);
    this.row = res.maybeFirstRow({
      id: NUM,
      ts: LONG,
      clock_id: NUM,
      clock_name: STR_NULL,
      clock_value: LONG,
      snapshot_id: NUM,
      machine_id: NUM,
    });
  }

  render() {
    if (this.row === undefined) {
      return m(DetailsShell, {title: 'Clock Snapshot'});
    }
    return renderClockSnapshotDetails(this.trace, this.row);
  }
}

function registerClockSnapshotTrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(CLOCK_SNAPSHOT_TRACK_RENDERER.id) !==
    undefined
  ) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<ClockSnapshotTrackParams>({
      id: CLOCK_SNAPSHOT_TRACK_RENDERER.id,
      schema: CLOCK_SNAPSHOT_TRACK_PARAMS_SCHEMA,
      rootTableName: 'clock_snapshot',
      createInstance: ({
        trackKey,
      }): TrackComponentInstance<ClockSnapshotTrackParams> => {
        const sliceTrack = SliceTrack.create({
          trace,
          uri: trackKey,
          rootTableName: 'clock_snapshot',
          dataset: new SourceDataset({
            src: CLOCK_SNAPSHOT_SQL,
            schema: CLOCK_SNAPSHOT_SCHEMA,
          }),
          detailsPanel: (row) => ({
            render: () => renderClockSnapshotDetails(trace, row),
          }),
        });

        return {
          render(ctx) {
            return sliceTrack.render(ctx);
          },
          getHeight() {
            return sliceTrack.getHeight();
          },
          getSliceVerticalBounds(depth) {
            return sliceTrack.getSliceVerticalBounds(depth);
          },
          getTrackShellButtons() {
            return sliceTrack.getTrackShellButtons();
          },
          onMouseMove(event) {
            sliceTrack.onMouseMove(event);
          },
          onMouseClick(event) {
            return sliceTrack.onMouseClick(event);
          },
          onMouseDoubleClick(event) {
            return sliceTrack.onMouseDoubleClick(event);
          },
          onMouseOut() {
            sliceTrack.onMouseOut();
          },
          renderTooltip() {
            return sliceTrack.renderTooltip();
          },
          getSnapPoint(targetTime, thresholdPx, timescale) {
            return sliceTrack.getSnapPoint(targetTime, thresholdPx, timescale);
          },
          [Symbol.dispose]() {
            sliceTrack[Symbol.dispose]();
          },
        };
      },
      async resolveEventBounds(eventId) {
        const res = await trace.engine.query(`
          SELECT ts FROM clock_snapshot WHERE id = ${eventId}
        `);
        const row = res.maybeFirstRow({ts: LONG});
        if (row === undefined) return undefined;
        return {ts: Time.fromRaw(row.ts), dur: Duration.ZERO};
      },
      async findAdjacentEvent(eventId, direction) {
        const windowFunc = direction === 'next' ? 'LEAD' : 'LAG';
        const res = await trace.engine.query(`
          WITH cte AS (
            SELECT
              id,
              ${windowFunc}(id) OVER (ORDER BY ts, id) AS adjacentId
            FROM clock_snapshot
          )
          SELECT adjacentId FROM cte WHERE id = ${eventId}
        `);
        return (
          res.maybeFirstRow({adjacentId: NUM_NULL})?.adjacentId ?? undefined
        );
      },
      detailsPanel(sel) {
        return new ClockSnapshotDetailsPanel(trace, sel.eventId);
      },
    }),
  );
}

export default class implements PerfettoPlugin {
  static readonly id = 'dev.perfetto.TraceMetadata';
  static readonly dependencies = [StandardGroupsPlugin];

  async onTraceLoad(trace: Trace): Promise<void> {
    registerClockSnapshotTrackRenderer(trace);

    const res = await trace.engine.query(`
      select count() as cnt from (select 1 from clock_snapshot limit 1)
    `);
    const row = res.firstRow({cnt: NUM});
    if (row.cnt === 0) {
      return;
    }
    const trackNode = new TrackNode({
      name: 'Clock Snapshots',
      renderer: CLOCK_SNAPSHOT_TRACK_RENDERER.bind({}),
    });
    const group = trace.plugins
      .getPlugin(StandardGroupsPlugin)
      .getOrCreateStandardGroup(trace.defaultWorkspace, 'SYSTEM');
    group.addChildInOrder(trackNode);
  }
}
