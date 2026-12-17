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
import {Time} from '../../base/time';
import {QUERY_SLICE_TRACK_RENDERER} from '../../components/tracks/query_slice_track';
import {Timestamp} from '../../components/widgets/timestamp';
import type {TrackEventDetailsPanel} from '../../public/details_panel';
import type {PerfettoPlugin} from '../../public/plugin';
import type {Trace} from '../../public/trace';
import {defineTrackFacet} from '../../public/track';
import {TrackNode} from '../../public/workspace';
import {LONG, NUM, STR_NULL} from '../../trace_processor/query_result';
import {DetailsShell} from '../../widgets/details_shell';
import {GridLayout, GridLayoutColumn} from '../../widgets/grid_layout';
import {Section} from '../../widgets/section';
import {Tree, TreeNode} from '../../widgets/tree';
import StandardGroupsPlugin from '../dev.perfetto.StandardGroups';

const CLOCK_SNAPSHOT_FACET = defineTrackFacet(
  'dev.perfetto.ClockSnapshot',
  z.object({}),
);

const CLOCK_SNAPSHOT_SQL = `
  SELECT
    id,
    ts,
    'Snapshot' as name,
    0 as dur
  FROM clock_snapshot
`;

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

export default class implements PerfettoPlugin {
  static readonly id = 'dev.perfetto.TraceMetadata';
  static readonly dependencies = [StandardGroupsPlugin];

  async onTraceLoad(trace: Trace): Promise<void> {
    trace.selection.registerTrackEventDetailsPanel({
      id: 'dev.perfetto.ClockSnapshotDetails',
      name: 'Clock Snapshot',
      priority: 10,
      create(sel, node) {
        if (!node.hasFacet(CLOCK_SNAPSHOT_FACET)) return undefined;
        return new ClockSnapshotDetailsPanel(trace, sel.eventId);
      },
    });

    const res = await trace.engine.query(`
      select count() as cnt from (select 1 from clock_snapshot limit 1)
    `);
    const row = res.firstRow({cnt: NUM});
    if (row.cnt === 0) {
      return;
    }
    const trackNode = new TrackNode({
      name: 'Clock Snapshots',
      renderer: QUERY_SLICE_TRACK_RENDERER.bind({
        sqlSource: CLOCK_SNAPSHOT_SQL,
        hasId: true,
        hasDur: true,
        hasName: true,
        rootTableName: 'clock_snapshot',
      }),
      facets: [CLOCK_SNAPSHOT_FACET.bind({})],
    });
    const group = trace.plugins
      .getPlugin(StandardGroupsPlugin)
      .getOrCreateStandardGroup(trace.defaultWorkspace, 'SYSTEM');
    group.addChildInOrder(trackNode);
  }
}
