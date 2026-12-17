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
import {type duration, Time, type time} from '../../base/time';
import {
  type DirectlyConnectedFlows,
  type FlowRow,
  getConnectedFlows,
} from '../../components/details/connected_flows';
import {asSliceSqlId} from '../../components/sql_utils/core_types';
import {DurationWidget} from '../../components/widgets/duration';
import {TrackEventRef} from '../../components/widgets/track_event_ref';
import type {TrackEventDetailsPanel} from '../../public/details_panel';
import type {TrackEventSelection} from '../../public/selection';
import type {Trace} from '../../public/trace';
import {STR_NULL} from '../../trace_processor/query_result';
import {DetailsShell} from '../../widgets/details_shell';
import {EmptyState} from '../../widgets/empty_state';
import {Grid, GridCell, GridHeaderCell} from '../../widgets/grid';
import {GridLayout, GridLayoutColumn} from '../../widgets/grid_layout';
import {Section} from '../../widgets/section';

export class ConnectedFlowsDetailsPanel implements TrackEventDetailsPanel {
  private loaded = false;
  private sliceName?: string;
  private sliceTs: time = Time.ZERO;
  private sliceDur: duration = 0n;
  private connectedFlows: DirectlyConnectedFlows = {
    preceding: [],
    following: [],
  };

  constructor(private readonly trace: Trace) {}

  async load(selection: TrackEventSelection): Promise<void> {
    this.sliceTs = selection.ts;
    this.sliceDur = selection.dur ?? 0n;

    const [flows, nameResult] = await Promise.all([
      getConnectedFlows(this.trace.engine, asSliceSqlId(selection.eventId)),
      this.trace.engine.query(
        `SELECT name FROM slice WHERE id = ${selection.eventId}`,
      ),
    ]);

    this.connectedFlows = flows;
    const row = nameResult.maybeFirstRow({name: STR_NULL});
    this.sliceName = row?.name ?? undefined;
    this.loaded = true;
  }

  render(): m.Children {
    if (!this.loaded) {
      return m(DetailsShell, {title: 'Flows', description: 'Loading...'});
    }

    const preceding = this.renderPrecedingFlows();
    const following = this.renderFollowingFlows();

    if (preceding === undefined && following === undefined) {
      return m(
        DetailsShell,
        {title: 'Flows'},
        m(EmptyState, {title: 'No connected flows for this slice'}),
      );
    }

    return m(
      DetailsShell,
      {title: 'Flows', description: this.sliceName},
      m(
        GridLayout,
        preceding !== undefined && m(GridLayoutColumn, preceding),
        following !== undefined && m(GridLayoutColumn, following),
      ),
    );
  }

  private renderPrecedingFlows(): m.Children {
    const inFlows = this.connectedFlows.preceding;
    if (inFlows.length === 0) return undefined;

    const isRunTask =
      this.sliceName === 'ThreadControllerImpl::RunTask' ||
      this.sliceName === 'ThreadPool_RunTask';

    return m(
      Section,
      {title: 'Preceding Flows'},
      m(Grid, {
        columns: [
          {key: 'sliceName', header: m(GridHeaderCell, 'Slice')},
          {key: 'delay', header: m(GridHeaderCell, 'Delay')},
          {key: 'thread', header: m(GridHeaderCell, 'Thread')},
        ],
        rowData: inFlows.map((flow) => [
          m(
            GridCell,
            m(TrackEventRef, {
              trace: this.trace,
              table: 'slice',
              id: flow.sliceId,
              name: flow.sliceChromeCustomName ?? flow.sliceName,
            }),
          ),
          m(
            GridCell,
            m(DurationWidget, {
              trace: this.trace,
              dur: this.sliceTs - flow.sliceEndTs,
            }),
          ),
          m(GridCell, this.getThreadNameForFlow(flow, !isRunTask)),
        ]),
      }),
    );
  }

  private renderFollowingFlows(): m.Children {
    const outFlows = this.connectedFlows.following;
    if (outFlows.length === 0) return undefined;

    const isPostTask =
      this.sliceName === 'ThreadPool_PostTask' ||
      this.sliceName === 'SequenceManager PostTask';

    return m(
      Section,
      {title: 'Following Flows'},
      m(Grid, {
        columns: [
          {key: 'slice', header: m(GridHeaderCell, 'Slice')},
          {key: 'delay', header: m(GridHeaderCell, 'Delay')},
          {key: 'thread', header: m(GridHeaderCell, 'Thread')},
        ],
        rowData: outFlows.map((flow) => [
          m(
            GridCell,
            m(TrackEventRef, {
              trace: this.trace,
              table: 'slice',
              id: flow.sliceId,
              name: flow.sliceChromeCustomName ?? flow.sliceName,
            }),
          ),
          m(
            GridCell,
            m(DurationWidget, {
              trace: this.trace,
              dur: flow.sliceStartTs - (this.sliceTs + this.sliceDur),
            }),
          ),
          m(GridCell, this.getThreadNameForFlow(flow, !isPostTask)),
        ]),
      }),
    );
  }

  private getThreadNameForFlow(
    flow: FlowRow,
    includeProcessName: boolean,
  ): string {
    return includeProcessName
      ? `${flow.threadName} (${flow.processName})`
      : flow.threadName;
  }
}
