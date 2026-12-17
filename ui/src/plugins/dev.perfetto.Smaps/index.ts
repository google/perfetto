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

import {z} from 'zod';
import {materialColorScheme} from '../../components/colorizer';
import {SliceTrack} from '../../components/tracks/slice_track';
import type {PerfettoPlugin} from '../../public/plugin';
import {defineTrackRendererId, PROCESS_FACET} from '../../public/track';
import type {Trace} from '../../public/trace';
import {TrackNode} from '../../public/workspace';
import {SourceDataset} from '../../trace_processor/dataset';
import {LONG, NUM} from '../../trace_processor/query_result';
import {createPerfettoTable} from '../../trace_processor/sql_utils';
import ProcessThreadGroupsPlugin from '../dev.perfetto.ProcessThreadGroups';
import {SmapsDetailsPanel} from './smaps_details_panel';

// One row per smaps snapshot (a group of rows from process_memory_mappings),
// keyed by {upid, ts}.
const SNAPSHOTS_TABLE = '_smaps_snapshots';

export const SMAPS_TRACK_PARAMS_SCHEMA = z.object({
  upid: z.number(),
});

export type SmapsTrackParams = z.infer<typeof SMAPS_TRACK_PARAMS_SCHEMA>;

export const SMAPS_TRACK_RENDERER = defineTrackRendererId(
  'dev.perfetto.SmapsTrack',
  SMAPS_TRACK_PARAMS_SCHEMA,
);

const SMAPS_SCHEMA = {id: NUM, ts: LONG};

function registerSmapsTrackRenderer(trace: Trace): void {
  if (trace.tracks.getTrackRenderer(SMAPS_TRACK_RENDERER.id) !== undefined) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    SliceTrack.defineComponent({
      id: SMAPS_TRACK_RENDERER.id,
      schema: SMAPS_TRACK_PARAMS_SCHEMA,
      trace,
      dataset: (params) =>
        new SourceDataset({
          src: SNAPSHOTS_TABLE,
          schema: SMAPS_SCHEMA,
          filter: {col: 'upid', eq: params.upid},
        }),
      colorizer: () => materialColorScheme('smaps'), // single colour
      tooltip: () => 'Memory mapping snapshot',
    }),
  );

  trace.selection.registerTrackEventDetailsPanel({
    id: 'dev.perfetto.SmapsDetails',
    name: 'Smaps',
    priority: 10,
    create(sel, node) {
      const params = node.getRendererParams(SMAPS_TRACK_RENDERER);
      if (params === undefined) return undefined;
      return new SmapsDetailsPanel(trace, params.upid, sel.ts);
    },
  });
}

export default class implements PerfettoPlugin {
  static readonly id = 'dev.perfetto.Smaps';
  static readonly dependencies = [ProcessThreadGroupsPlugin];

  async onTraceLoad(trace: Trace): Promise<void> {
    registerSmapsTrackRenderer(trace);

    await createPerfettoTable({
      engine: trace.engine,
      name: SNAPSHOTS_TABLE,
      as: `
        SELECT MIN(id) AS id, upid, ts
        FROM process_memory_mappings
        GROUP BY upid, ts
      `,
    });

    const upids = await this.getUpids(trace);
    const groupsPlugin = trace.plugins.getPlugin(ProcessThreadGroupsPlugin);

    for (const upid of upids) {
      const group = groupsPlugin.getGroupForProcess(upid);
      if (!group) continue;

      group.addChildInOrder(
        new TrackNode({
          name: 'Memory mapping snapshots',
          sortOrder: -25,
          renderer: SMAPS_TRACK_RENDERER.bind({upid}),
          facets: [PROCESS_FACET.bind({upid})],
        }),
      );
    }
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
