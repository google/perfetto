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

import {
  QUERY_SLICE_TRACK_RENDERER,
  registerQuerySliceTrackRenderer,
} from '../../components/tracks/query_slice_track';
import type {PerfettoPlugin} from '../../public/plugin';
import type {Trace} from '../../public/trace';
import {PROCESS_FACET, THREAD_FACET} from '../../public/track';
import {TrackNode} from '../../public/workspace';
import {LONG_NULL, NUM, STR_NULL} from '../../trace_processor/query_result';
import {ChromeTasksDetailsPanel} from './details';

export default class implements PerfettoPlugin {
  static readonly id = 'org.chromium.ChromeTasks';

  async onTraceLoad(ctx: Trace) {
    await this.createTracks(ctx);
  }

  async createTracks(ctx: Trace) {
    const it = (
      await ctx.engine.query(`
      INCLUDE PERFETTO MODULE chrome.tasks;

      with relevant_threads as (
        select distinct utid from chrome_tasks
      )
      select
        (CASE process.name
          WHEN 'Browser' THEN 1
          WHEN 'Gpu' THEN 2
          WHEN 'Renderer' THEN 4
          ELSE 3
        END) as processRank,
        process.name as processName,
        process.pid,
        process.upid,
        (CASE thread.name
          WHEN 'CrBrowserMain' THEN 1
          WHEN 'CrRendererMain' THEN 1
          WHEN 'CrGpuMain' THEN 1
          WHEN 'Chrome_IOThread' THEN 2
          WHEN 'Chrome_ChildIOThread' THEN 2
          WHEN 'VizCompositorThread' THEN 3
          WHEN 'NetworkService' THEN 3
          WHEN 'Compositor' THEN 3
          WHEN 'CompositorGpuThread' THEN 4
          WHEN 'CompositorTileWorker&' THEN 5
          WHEN 'ThreadPoolService' THEN 6
          WHEN 'ThreadPoolSingleThreadForegroundBlocking&' THEN 6
          WHEN 'ThreadPoolForegroundWorker' THEN 6
          ELSE 7
         END) as threadRank,
         thread.name as threadName,
         thread.tid,
         thread.utid
      from relevant_threads
      join thread using (utid)
      join process using (upid)
      order by processRank, upid, threadRank, utid
    `)
    ).iter({
      processRank: NUM,
      processName: STR_NULL,
      pid: LONG_NULL,
      upid: NUM,
      threadRank: NUM,
      threadName: STR_NULL,
      tid: LONG_NULL,
      utid: NUM,
    });

    registerQuerySliceTrackRenderer(ctx);

    const trackKeys = new Set<string>();
    ctx.selection.registerTrackEventDetailsPanel({
      id: 'org.chromium.ChromeTasks.Details',
      name: 'Chrome Task',
      priority: 10,
      create(sel, node) {
        if (!trackKeys.has(node.key)) return undefined;
        return new ChromeTasksDetailsPanel(ctx, sel.eventId);
      },
    });

    const group = new TrackNode({name: 'Chrome Tasks', isSummary: true});
    for (; it.valid(); it.next()) {
      const utid = it.utid;
      const upid = it.upid;
      const uri = `org.chromium.ChromeTasks#thread.${utid}`;
      const name = `${it.threadName} ${it.tid}`;
      const track = new TrackNode({
        uri,
        name,
        renderer: QUERY_SLICE_TRACK_RENDERER.bind({
          sqlSource: `SELECT id, ts, dur, name FROM chrome_tasks WHERE utid = ${utid}`,
          hasId: true,
          modules: ['chrome.tasks'],
        }),
        facets: [THREAD_FACET.bind({utid, upid}), PROCESS_FACET.bind({upid})],
      });
      trackKeys.add(track.key);
      group.addChildInOrder(track);
      ctx.defaultWorkspace.addChildInOrder(group);
    }
  }
}
