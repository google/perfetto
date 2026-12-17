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

import {QUERY_COUNTER_TRACK_RENDERER} from '../../components/tracks/query_counter_track';
import {QUERY_SLICE_TRACK_RENDERER} from '../../components/tracks/query_slice_track';
import type {PerfettoPlugin} from '../../public/plugin';
import type {Trace} from '../../public/trace';
import {
  PROCESS_FACET,
  THREAD_FACET,
  TP_COUNTER_FACET,
  TP_SLICE_FACET,
  TRACK_KIND_FACET,
} from '../../public/track';
import {COUNTER_TRACK_KIND, SLICE_TRACK_KIND} from '../../public/track_kinds';
import {TrackNode} from '../../public/workspace';
import {NUM, NUM_NULL, STR} from '../../trace_processor/query_result';
import ProcessThreadGroupsPlugin from '../dev.perfetto.ProcessThreadGroups';
import StandardGroupsPlugin from '../dev.perfetto.StandardGroups';
import TraceProcessorTrackPlugin from '../dev.perfetto.TraceProcessorTrack';

export default class implements PerfettoPlugin {
  static readonly id = 'com.android.AndroidDmabuf';
  static readonly dependencies = [
    ProcessThreadGroupsPlugin,
    StandardGroupsPlugin,
    TraceProcessorTrackPlugin,
  ];

  async onTraceLoad(ctx: Trace): Promise<void> {
    const e = ctx.engine;
    await e.query(`INCLUDE PERFETTO MODULE android.memory.dmabuf`);

    const pids = await e.query(
      `SELECT DISTINCT upid, IIF(upid IS NULL, utid, NULL) AS utid FROM android_memory_cumulative_dmabuf`,
    );
    const it = pids.iter({upid: NUM_NULL, utid: NUM_NULL});
    for (; it.valid(); it.next()) {
      if (it.upid != null) {
        ctx.plugins
          .getPlugin(ProcessThreadGroupsPlugin)
          .getGroupForProcess(it.upid)
          ?.addChildInOrder(
            new TrackNode({
              name: 'dmabuf allocs',
              renderer: QUERY_COUNTER_TRACK_RENDERER.bind({
                sqlSource: `
                  SELECT ts, value
                  FROM android_memory_cumulative_dmabuf
                  WHERE upid = ${it.upid}
                `,
                modules: ['android.memory.dmabuf'],
              }),
              facets: [PROCESS_FACET.bind({upid: it.upid})],
            }),
          );
      } else if (it.utid != null) {
        ctx.plugins
          .getPlugin(ProcessThreadGroupsPlugin)
          .getGroupForThread(it.utid)
          ?.addChildInOrder(
            new TrackNode({
              name: 'dmabuf allocs',
              renderer: QUERY_COUNTER_TRACK_RENDERER.bind({
                sqlSource: `
                  SELECT ts, value
                  FROM android_memory_cumulative_dmabuf
                  WHERE utid = ${it.utid}
                `,
                modules: ['android.memory.dmabuf'],
              }),
              facets: [THREAD_FACET.bind({utid: it.utid})],
            }),
          );
      }
    }
    const memoryGroupFn = () => {
      return ctx.plugins
        .getPlugin(StandardGroupsPlugin)
        .getOrCreateStandardGroup(ctx.defaultWorkspace, 'MEMORY');
    };
    const node = await addGlobalCounter(ctx, memoryGroupFn);
    await addGlobalAllocs(ctx, () => {
      return node ?? memoryGroupFn();
    });
  }
}

async function addGlobalCounter(ctx: Trace, parent: () => TrackNode) {
  const track = await ctx.engine.query(`
    select id, name
    from track
    where type = 'android_dma_heap'
  `);
  const it = track.maybeFirstRow({id: NUM, name: STR});
  if (!it) {
    return undefined;
  }
  const {id, name: title} = it;
  const node = new TrackNode({
    name: title,
    renderer: QUERY_COUNTER_TRACK_RENDERER.bind({
      sqlSource: `
        select ts, value
        from counter
        where track_id = ${id}
      `,
    }),
    facets: [
      TP_COUNTER_FACET.bind({trackId: id}),
      TRACK_KIND_FACET.bind({kinds: [COUNTER_TRACK_KIND]}),
    ],
  });
  parent().addChildInOrder(node);
  return node;
}

async function addGlobalAllocs(ctx: Trace, parent: () => TrackNode) {
  const track = await ctx.engine.query(`
    select min(name) as name, group_concat(id) as trackIds
    from track
    where type = 'android_dma_allocations'
    group by track_group_id
  `);
  const it = track.maybeFirstRow({trackIds: STR, name: STR});
  if (!it) {
    return undefined;
  }
  const {trackIds, name: title} = it;
  const ids = trackIds.split(',').map((x) => Number(x));
  const node = new TrackNode({
    name: title,
    renderer: QUERY_SLICE_TRACK_RENDERER.bind({
      sqlSource: `
        select id, ts, dur, name
        from slice
        where track_id in (${ids.join(',')})
      `,
      hasId: true,
      rootTableName: 'slice',
    }),
    facets: [
      TP_SLICE_FACET.bind({trackIds: ids, rootTable: 'slice'}),
      TRACK_KIND_FACET.bind({kinds: [SLICE_TRACK_KIND]}),
    ],
  });
  parent().addChildInOrder(node);
}
