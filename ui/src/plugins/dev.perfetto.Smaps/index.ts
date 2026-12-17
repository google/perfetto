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
import {Duration, Time} from '../../base/time';
import {materialColorScheme} from '../../components/colorizer';
import {SliceTrack} from '../../components/tracks/slice_track';
import type {PerfettoPlugin} from '../../public/plugin';
import {
  defineTrackComponent,
  defineTrackRendererId,
  PROCESS_FACET,
  TRACK_KIND_FACET,
  type TrackComponentInstance,
} from '../../public/track';
import {SMAPS_TRACK_KIND} from '../../public/track_kinds';
import type {Trace} from '../../public/trace';
import {TrackNode} from '../../public/workspace';
import {SourceDataset} from '../../trace_processor/dataset';
import {LONG, NUM, NUM_NULL} from '../../trace_processor/query_result';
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
    defineTrackComponent<SmapsTrackParams>({
      id: SMAPS_TRACK_RENDERER.id,
      schema: SMAPS_TRACK_PARAMS_SCHEMA,
      createInstance: ({
        trackKey,
      }): TrackComponentInstance<SmapsTrackParams> => {
        let currentParams: SmapsTrackParams | undefined;
        let sliceTrack: SliceTrack<typeof SMAPS_SCHEMA> | undefined;

        const getOrCreateTrack = (
          params: SmapsTrackParams,
        ): SliceTrack<typeof SMAPS_SCHEMA> => {
          currentParams = params;
          if (sliceTrack === undefined) {
            sliceTrack = SliceTrack.create({
              trace,
              uri: trackKey,
              dataset: () =>
                new SourceDataset({
                  src: SNAPSHOTS_TABLE,
                  schema: SMAPS_SCHEMA,
                  filter: {col: 'upid', eq: (currentParams ?? params).upid},
                }),
              colorizer: () => materialColorScheme('smaps'), // single colour
              tooltip: () => 'Memory mapping snapshot',
              detailsPanel: (row) =>
                new SmapsDetailsPanel(
                  trace,
                  (currentParams ?? params).upid,
                  Time.fromRaw(row.ts),
                ),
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
          SELECT ts
          FROM ${SNAPSHOTS_TABLE}
          WHERE id = ${eventId} AND upid = ${params.upid}
        `);
        const row = res.maybeFirstRow({ts: LONG});
        if (row === undefined) return undefined;
        return {ts: Time.fromRaw(row.ts), dur: Duration.ZERO};
      },
      async findAdjacentEvent(eventId, direction, params) {
        const windowFunc = direction === 'next' ? 'LEAD' : 'LAG';
        const res = await trace.engine.query(`
          WITH cte AS (
            SELECT
              id,
              ${windowFunc}(id) OVER (ORDER BY ts, id) AS adjacentId
            FROM ${SNAPSHOTS_TABLE}
            WHERE upid = ${params.upid}
          )
          SELECT adjacentId FROM cte WHERE id = ${eventId}
        `);
        return (
          res.maybeFirstRow({adjacentId: NUM_NULL})?.adjacentId ?? undefined
        );
      },
      detailsPanel(sel, params) {
        return new SmapsDetailsPanel(trace, params.upid, sel.ts);
      },
    }),
  );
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
          facets: [
            PROCESS_FACET.bind({upid}),
            TRACK_KIND_FACET.bind({kinds: [SMAPS_TRACK_KIND]}),
          ],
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
