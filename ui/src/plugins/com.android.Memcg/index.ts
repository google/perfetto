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

import {getOrCreate} from '../../base/utils';
import type {PerfettoPlugin} from '../../public/plugin';
import type {Trace} from '../../public/trace';
import {COUNTER_TRACK_KIND} from '../../public/track_kinds';
import {TrackNode} from '../../public/workspace';
import {NUM, NUM_NULL, STR, STR_NULL} from '../../trace_processor/query_result';
import ProcessThreadGroupsPlugin from '../dev.perfetto.ProcessThreadGroups';
import StandardGroupsPlugin from '../dev.perfetto.StandardGroups';
import TraceProcessorTrackPlugin from '../dev.perfetto.TraceProcessorTrack';
import {TraceProcessorCounterTrack} from '../dev.perfetto.TraceProcessorTrack/trace_processor_counter_track';

// Same sort order as the generic process-scoped counter tracks (e.g. mem.rss).
const PROCESS_TRACK_SORT_ORDER = 30;

// Within a group of the cgroup hierarchy, the groups of the cgroups below it
// (which have the default sort order) come before its own tracks.
const OWN_TRACK_SORT_ORDER = 1;

export default class implements PerfettoPlugin {
  static readonly id = 'com.android.Memcg';
  static readonly description =
    'Shows the memory cgroup (memcg) counters recorded by the linux.cgroup ' +
    'data source: by cgroup under Memory > Memory cgroup, and for the ' +
    'cgroups of processes also in the track groups of the processes.';
  static readonly dependencies = [
    ProcessThreadGroupsPlugin,
    StandardGroupsPlugin,
    TraceProcessorTrackPlugin,
  ];

  // Adds a counter track per recorded value of each cgroup, in two places:
  // - Memory > Memory cgroup, which follows Android's cgroup hierarchy:
  //   {apps,system} > uid > process. The group of a cgroup holds the groups of
  //   the cgroups below it, followed by its own tracks. The row of a uid's
  //   group also shows the uid's memory.current.
  // - for the cgroup of a process, also "Memory cgroup" in the track group of
  //   the process.
  async onTraceLoad(ctx: Trace): Promise<void> {
    // The stdlib module (android.memory.memcg) isn't used here on purpose: it
    // materialises the intervals of every memcg counter, and only the tracks
    // are needed. The order of the rows is the order of the groups and of the
    // tracks within them.
    const result = await ctx.engine.query(`
      include perfetto module android.package_lookup;

      with memcg_track as (
        select
          id,
          type,
          name,
          unit,
          extract_arg(dimension_arg_set_id, 'memcg_subtree') as subtree,
          extract_arg(dimension_arg_set_id, 'uid') as uid,
          extract_arg(dimension_arg_set_id, 'upid') as upid
        from counter_track
        where type in ('memcg_process', 'memcg_uid', 'memcg_top')
      ),
      -- The name of the package (or similar) of each uid. NULL if the lookup
      -- only has its "uid=<uid>" placeholder to offer.
      uid_name as materialized (
        select
          uid,
          nullif(android_package_lookup(uid), 'uid=' || uid) as uidName
        from (select distinct uid from memcg_track where uid is not null)
      )
      select t.*, u.uidName, p.pid
      from memcg_track as t
      left join uid_name as u using (uid)
      left join process as p using (upid)
      order by
        t.subtree,
        u.uidName is null,
        u.uidName collate nocase,
        t.uid,
        p.pid,
        t.name
    `);
    const it = result.iter({
      id: NUM,
      type: STR,
      name: STR,
      unit: STR_NULL,
      subtree: STR,
      uid: NUM_NULL,
      upid: NUM_NULL,
      uidName: STR_NULL,
      pid: NUM_NULL,
    });
    if (!it.valid()) return;

    const memcgGroup = new TrackNode({name: 'Memory cgroup', isSummary: true});
    ctx.plugins
      .getPlugin(StandardGroupsPlugin)
      .getOrCreateStandardGroup(ctx.defaultWorkspace, 'MEMORY')
      .addChildInOrder(memcgGroup);

    // The groups of the cgroup hierarchy, by cgroup path.
    const groups = new Map<string, TrackNode>();
    const getGroup = (
      parent: TrackNode,
      path: string,
      name: string,
    ): TrackNode => {
      return getOrCreate(groups, path, () => {
        const group = new TrackNode({name, isSummary: true});
        parent.addChildInOrder(group);
        return group;
      });
    };

    // The "Memory cgroup" groups within the track groups of processes.
    const processGroups = ctx.plugins.getPlugin(ProcessThreadGroupsPlugin);
    const groupsInProcess = new Map<string, TrackNode>();

    for (; it.valid(); it.next()) {
      const {id, type, name, subtree} = it;
      const uid = it.uid ?? undefined;
      const upid = it.upid ?? undefined;
      const uri = `/memcg_${id}`;
      ctx.tracks.registerTrack({
        uri,
        tags: {kinds: [COUNTER_TRACK_KIND], trackIds: [id], type, upid},
        renderer: new TraceProcessorCounterTrack({
          trace: ctx,
          uri,
          trackId: id,
          trackName: name,
          unit: it.unit ?? undefined,
        }),
      });

      // The group of the track's cgroup. As in trace processor, the level of
      // the cgroup follows from which of the dimensions are set.
      let path = subtree;
      let group = getGroup(memcgGroup, path, subtree);
      let processGroup: TrackNode | undefined;
      if (uid !== undefined) {
        // Named after the package (or similar), which is more recognisable
        // than the uid. The uid is part of the name rather than a subtitle,
        // as the row of a group without a track only fits one line.
        path += `/uid_${uid}`;
        const uidName =
          it.uidName === null ? `uid ${uid}` : `${it.uidName} (uid ${uid})`;
        group = getGroup(group, path, uidName);
        if (upid !== undefined) {
          // Named like the track group of the process.
          processGroup = processGroups.getGroupForProcess(upid);
          path += `/upid_${upid}`;
          const processName = processGroup?.name ?? `Process ${it.pid}`;
          group = getGroup(group, path, processName);
        } else if (name === 'memcg.current') {
          // The row of a uid's group shows the memory.current of the uid's
          // cgroup, as an overview of the uids while their groups are
          // collapsed.
          group.uri = uri;
        }
      }
      group.addChildInOrder(
        new TrackNode({uri, name, sortOrder: OWN_TRACK_SORT_ORDER}),
      );

      // The cgroup of a process is also shown in the process's track group.
      if (processGroup !== undefined) {
        const parent = processGroup;
        const groupInProcess = getOrCreate(groupsInProcess, path, () => {
          const node = new TrackNode({
            name: 'Memory cgroup',
            isSummary: true,
            sortOrder: PROCESS_TRACK_SORT_ORDER,
          });
          parent.addChildInOrder(node);
          return node;
        });
        groupInProcess.addChildLast(new TrackNode({uri, name}));
      }
    }
  }
}
