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

import type {PerfettoPlugin} from '../../public/plugin';
import type {Trace} from '../../public/trace';
import {THREAD_FACET, TP_SLICE_FACET} from '../../public/track';
import {TrackNode} from '../../public/workspace';
import {NUM, STR} from '../../trace_processor/query_result';
import ProcessThreadGroupsPlugin from '../dev.perfetto.ProcessThreadGroups';
import TraceProcessorTrackPlugin from '../dev.perfetto.TraceProcessorTrack';
import {TP_SLICE_TRACK_RENDERER} from '../dev.perfetto.TraceProcessorTrack/trace_processor_slice_track';

interface MarkerRow {
  trackId: number;
  utid: number;
  category: string;
  name: string;
}

// Renders Firefox Profiler markers (imported from gecko-format profiles) in
// the timeline. The gecko importer creates exactly one track per
// (utid, category, marker name) — this plugin lays those tracks out under
// their thread, sub-grouped by category when the thread has markers in
// multiple categories, mirroring the Firefox Profiler's marker chart.
export default class FirefoxProfilerMarkersPlugin implements PerfettoPlugin {
  static readonly id = 'dev.perfetto.FirefoxProfilerMarkers';
  static readonly description =
    'Lays out Firefox profiler markers as per-thread, per-category timelines.';
  static readonly dependencies = [
    ProcessThreadGroupsPlugin,
    TraceProcessorTrackPlugin,
  ];

  async onTraceLoad(ctx: Trace): Promise<void> {
    const rows = await this.collectMarkerRows(ctx);
    if (rows.length === 0) return;

    // Count distinct categories per thread so we can skip the category-level
    // sub-group for threads that only have one category (the wrapper would
    // just be visual noise in that case).
    const categoriesPerThread = new Map<number, Set<string>>();
    for (const r of rows) {
      let s = categoriesPerThread.get(r.utid);
      if (s === undefined) {
        s = new Set();
        categoriesPerThread.set(r.utid, s);
      }
      s.add(r.category);
    }

    const threadGroups = ctx.plugins.getPlugin(ProcessThreadGroupsPlugin);
    const categoryGroups = new Map<string, TrackNode>();

    for (const r of rows) {
      const threadGroup = threadGroups.getGroupForThread(r.utid);
      if (threadGroup === undefined) continue;

      const useCategoryWrapper =
        (categoriesPerThread.get(r.utid)?.size ?? 1) > 1;
      const parent = useCategoryWrapper
        ? this.getOrCreateCategoryGroup(
            categoryGroups,
            threadGroup,
            r.utid,
            r.category,
          )
        : threadGroup;

      parent.addChildInOrder(
        new TrackNode({
          name: r.name,
          sortOrder: 30,
          renderer: TP_SLICE_TRACK_RENDERER.bind({trackIds: [r.trackId]}),
          facets: [
            TP_SLICE_FACET.bind({trackIds: [r.trackId], rootTable: 'slice'}),
            THREAD_FACET.bind({utid: r.utid}),
          ],
        }),
      );
    }
  }

  // Each (utid, category, name) is its own track; reading the dimensions
  // straight off the track table is all we need.
  private async collectMarkerRows(ctx: Trace): Promise<MarkerRow[]> {
    const result = await ctx.engine.query(`
      select
        t.id as trackId,
        extract_arg(t.dimension_arg_set_id, 'utid') as utid,
        extract_arg(t.dimension_arg_set_id, 'firefox_marker_category')
          as category,
        extract_arg(t.dimension_arg_set_id, 'firefox_marker_name') as name
      from track t
      where t.type = 'firefox_marker'
      order by utid, category, name
    `);

    const rows: MarkerRow[] = [];
    const it = result.iter({
      trackId: NUM,
      utid: NUM,
      category: STR,
      name: STR,
    });
    for (; it.valid(); it.next()) {
      rows.push({
        trackId: it.trackId,
        utid: it.utid,
        category: it.category,
        name: it.name,
      });
    }
    return rows;
  }

  private getOrCreateCategoryGroup(
    cache: Map<string, TrackNode>,
    threadGroup: TrackNode,
    utid: number,
    category: string,
  ): TrackNode {
    const key = `${utid}:${category}`;
    let sub = cache.get(key);
    if (sub === undefined) {
      sub = new TrackNode({name: category, sortOrder: 30});
      threadGroup.addChildInOrder(sub);
      cache.set(key, sub);
    }
    return sub;
  }
}
