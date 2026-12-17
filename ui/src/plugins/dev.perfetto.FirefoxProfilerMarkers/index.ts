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
import {Time} from '../../base/time';
import {ThreadSliceDetailsPanel} from '../../components/details/thread_slice_details_tab';
import {SliceTrack} from '../../components/tracks/slice_track';
import type {PerfettoPlugin} from '../../public/plugin';
import type {Trace} from '../../public/trace';
import {
  defineTrackComponent,
  defineTrackRendererId,
  THREAD_FACET,
  TP_SLICE_FACET,
  TRACK_KIND_FACET,
  type TrackComponentInstance,
} from '../../public/track';
import {SLICE_TRACK_KIND} from '../../public/track_kinds';
import {TrackNode} from '../../public/workspace';
import {SourceDataset} from '../../trace_processor/dataset';
import {LONG, NUM, NUM_NULL, STR} from '../../trace_processor/query_result';
import ProcessThreadGroupsPlugin from '../dev.perfetto.ProcessThreadGroups';

export const FIREFOX_MARKER_TRACK_PARAMS_SCHEMA = z.object({
  trackId: z.number(),
});

export type FirefoxMarkerTrackParams = z.infer<
  typeof FIREFOX_MARKER_TRACK_PARAMS_SCHEMA
>;

export const FIREFOX_MARKER_TRACK_RENDERER = defineTrackRendererId(
  'dev.perfetto.FirefoxMarkerTrack',
  FIREFOX_MARKER_TRACK_PARAMS_SCHEMA,
);

const MARKER_SCHEMA = {
  ts: LONG,
  dur: LONG,
  name: STR,
  id: NUM,
  track_id: NUM,
  arg_set_id: NUM_NULL,
};

function registerFirefoxMarkerTrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(FIREFOX_MARKER_TRACK_RENDERER.id) !==
    undefined
  ) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<FirefoxMarkerTrackParams>({
      id: FIREFOX_MARKER_TRACK_RENDERER.id,
      schema: FIREFOX_MARKER_TRACK_PARAMS_SCHEMA,
      rootTableName: 'slice',
      createInstance: ({
        trackKey,
      }): TrackComponentInstance<FirefoxMarkerTrackParams> => {
        let currentParams: FirefoxMarkerTrackParams | undefined;
        let sliceTrack: SliceTrack<typeof MARKER_SCHEMA> | undefined;

        const getOrCreateTrack = (
          params: FirefoxMarkerTrackParams,
        ): SliceTrack<typeof MARKER_SCHEMA> => {
          currentParams = params;
          if (sliceTrack === undefined) {
            sliceTrack = SliceTrack.create({
              trace,
              uri: trackKey,
              rootTableName: 'slice',
              dataset: () =>
                new SourceDataset({
                  src: 'slice',
                  schema: MARKER_SCHEMA,
                  filter: {
                    col: 'track_id',
                    eq: (currentParams ?? params).trackId,
                  },
                }),
              detailsPanel: () => new ThreadSliceDetailsPanel(trace),
            });
          }
          return sliceTrack;
        };

        return {
          render(ctx, params) {
            return getOrCreateTrack(params).render(ctx);
          },
          getHeight(params) {
            return getOrCreateTrack(params).getHeight();
          },
          getSliceVerticalBounds(depth, params) {
            return getOrCreateTrack(params).getSliceVerticalBounds(depth);
          },
          getTrackShellButtons(params) {
            return getOrCreateTrack(params).getTrackShellButtons();
          },
          onMouseMove(event, params) {
            getOrCreateTrack(params).onMouseMove(event);
          },
          onMouseClick(event, params) {
            return getOrCreateTrack(params).onMouseClick(event);
          },
          onMouseDoubleClick(event, params) {
            return getOrCreateTrack(params).onMouseDoubleClick(event);
          },
          onMouseOut(params) {
            getOrCreateTrack(params).onMouseOut();
          },
          renderTooltip(params) {
            return getOrCreateTrack(params).renderTooltip();
          },
          getSnapPoint(targetTime, thresholdPx, timescale, params) {
            return getOrCreateTrack(params).getSnapPoint(
              targetTime,
              thresholdPx,
              timescale,
            );
          },
          [Symbol.dispose]() {
            sliceTrack?.[Symbol.dispose]();
          },
        };
      },
      async resolveEventBounds(eventId, params) {
        const res = await trace.engine.query(`
          SELECT ts, dur
          FROM slice
          WHERE id = ${eventId} AND track_id = ${params.trackId}
        `);
        const row = res.maybeFirstRow({ts: LONG, dur: LONG});
        if (row === undefined) return undefined;
        return {ts: Time.fromRaw(row.ts), dur: row.dur};
      },
      async findAdjacentEvent(eventId, direction, params) {
        const windowFunc = direction === 'next' ? 'LEAD' : 'LAG';
        const res = await trace.engine.query(`
          WITH cte AS (
            SELECT
              id,
              ${windowFunc}(id) OVER (ORDER BY ts, id) AS adjacentId
            FROM slice
            WHERE track_id = ${params.trackId}
          )
          SELECT adjacentId FROM cte WHERE id = ${eventId}
        `);
        return (
          res.maybeFirstRow({adjacentId: NUM_NULL})?.adjacentId ?? undefined
        );
      },
      detailsPanel() {
        return new ThreadSliceDetailsPanel(trace);
      },
    }),
  );
}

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
  static readonly dependencies = [ProcessThreadGroupsPlugin];

  async onTraceLoad(ctx: Trace): Promise<void> {
    registerFirefoxMarkerTrackRenderer(ctx);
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
          renderer: FIREFOX_MARKER_TRACK_RENDERER.bind({trackId: r.trackId}),
          facets: [
            TP_SLICE_FACET.bind({trackIds: [r.trackId], rootTable: 'slice'}),
            THREAD_FACET.bind({utid: r.utid}),
            TRACK_KIND_FACET.bind({kinds: [SLICE_TRACK_KIND]}),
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
