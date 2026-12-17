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

import type {PerfettoPlugin} from '../../public/plugin';
import type {Trace} from '../../public/trace';
import {TP_SLICE_FACET} from '../../public/track';
import {getMachineCount, getTrackName} from '../../public/utils';
import {TrackNode} from '../../public/workspace';
import {
  NUM,
  NUM_NULL,
  STR,
  STR_NULL,
} from '../../trace_processor/query_result';
import ThreadPlugin from '../dev.perfetto.Thread';
import TraceProcessorTrackPlugin from '../dev.perfetto.TraceProcessorTrack';
import {TP_SLICE_TRACK_RENDERER} from '../dev.perfetto.TraceProcessorTrack/trace_processor_slice_track';
import {SuspendResumeDetailsPanel} from './suspend_resume_details';

export default class implements PerfettoPlugin {
  static readonly id = 'org.kernel.SuspendResumeLatency';
  static readonly dependencies = [ThreadPlugin, TraceProcessorTrackPlugin];

  async onTraceLoad(ctx: Trace): Promise<void> {
    const threads = ctx.plugins.getPlugin(ThreadPlugin).getThreadMap();
    const trackKeys = new Set<string>();
    ctx.selection.registerTrackEventDetailsPanel({
      id: 'org.kernel.SuspendResumeLatency.Details',
      name: 'Suspend/Resume Details',
      priority: 10,
      create(_sel, node) {
        if (!trackKeys.has(node.key)) return undefined;
        return new SuspendResumeDetailsPanel(ctx, threads);
      },
    });
    const {engine} = ctx;
    const numMachines = await getMachineCount(engine);
    const rawGlobalAsyncTracks = await engine.query(`
      with global_tracks_grouped as (
        select
          t.machine_id as machineId,
          group_concat(distinct t.id) as trackIds,
          count() as trackCount
        from track t
        join _slice_track_summary using (id)
        where t.type = 'suspend_resume'
        group by t.machine_id
      )
      select
        t.trackIds as trackIds,
        t.machineId as machineId,
        machine.name as machineName,
        machine.label_index as machineLabelIndex,
        ifnull(__max_layout_depth(t.trackCount, t.trackIds), 0) as maxDepth
      from global_tracks_grouped t
      left join machine on machine.id = t.machineId
      order by t.machineId
    `);
    const it = rawGlobalAsyncTracks.iter({
      trackIds: STR,
      machineId: NUM,
      machineName: STR_NULL,
      machineLabelIndex: NUM_NULL,
      maxDepth: NUM,
    });
    for (; it.valid(); it.next()) {
      const trackIds = it.trackIds.split(',').map((v) => Number(v));
      const maxDepth = it.maxDepth;

      // Display the track in the UI.
      const name = getTrackName({
        name: 'Suspend/Resume Latency',
        machineName: it.machineName,
        machineLabelIndex: it.machineLabelIndex,
        numMachines,
      });
      const track = new TrackNode({
        name,
        renderer: TP_SLICE_TRACK_RENDERER.bind({trackIds, maxDepth}),
        facets: [TP_SLICE_FACET.bind({trackIds})],
      });
      trackKeys.add(track.key);
      ctx.defaultWorkspace.addChildInOrder(track);
    }
  }
}
