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

import {z} from 'zod';
import {AsyncMemo, AtomicTaskQueue} from '../../base/async_memo';
import {Duration, Time} from '../../base/time';
import type {PerfettoPlugin} from '../../public/plugin';
import type {Trace} from '../../public/trace';
import {
  defineTrackComponent,
  defineTrackRendererId,
  TP_SLICE_FACET,
  TRACK_KIND_FACET,
  type TrackComponentInstance,
} from '../../public/track';
import {SLICE_TRACK_KIND} from '../../public/track_kinds';
import {getMachineCount, getTrackName} from '../../public/utils';
import {TrackNode} from '../../public/workspace';
import {
  LONG,
  NUM,
  NUM_NULL,
  STR,
  STR_NULL,
} from '../../trace_processor/query_result';
import ThreadPlugin from '../dev.perfetto.Thread';
import TraceProcessorTrackPlugin from '../dev.perfetto.TraceProcessorTrack';
import {createTraceProcessorSliceTrack} from '../dev.perfetto.TraceProcessorTrack/trace_processor_slice_track';
import {SuspendResumeDetailsPanel} from './suspend_resume_details';

export const SUSPEND_RESUME_TRACK_PARAMS_SCHEMA = z.object({
  trackIds: z.array(z.number()).readonly(),
  maxDepth: z.number().optional(),
});

export type SuspendResumeTrackParams = z.infer<
  typeof SUSPEND_RESUME_TRACK_PARAMS_SCHEMA
>;

export const SUSPEND_RESUME_TRACK_RENDERER = defineTrackRendererId(
  'org.kernel.SuspendResumeLatency.Track',
  SUSPEND_RESUME_TRACK_PARAMS_SCHEMA,
);

function registerSuspendResumeTrackRenderer(
  trace: Trace,
  threads: ReturnType<ThreadPlugin['getThreadMap']>,
): void {
  if (
    trace.tracks.getTrackRenderer(SUSPEND_RESUME_TRACK_RENDERER.id) !==
    undefined
  ) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<SuspendResumeTrackParams>({
      id: SUSPEND_RESUME_TRACK_RENDERER.id,
      schema: SUSPEND_RESUME_TRACK_PARAMS_SCHEMA,
      pluginId: 'org.kernel.SuspendResumeLatency',
      rootTableName: 'slice',
      createInstance: ({
        trackKey,
      }): TrackComponentInstance<SuspendResumeTrackParams> => {
        type TpSliceTrack = Awaited<
          ReturnType<typeof createTraceProcessorSliceTrack>
        >;
        const queue = new AtomicTaskQueue();
        const trackMemo = new AsyncMemo<TpSliceTrack>(queue);
        let activeTrack: TpSliceTrack | undefined;

        const getTrack = (
          params: SuspendResumeTrackParams,
        ): TpSliceTrack | undefined => {
          const res = trackMemo.use({
            key: {trackIds: params.trackIds, maxDepth: params.maxDepth},
            compute: async () => {
              const prev = activeTrack;
              const next = await createTraceProcessorSliceTrack({
                trace,
                uri: trackKey,
                trackIds: params.trackIds,
                maxDepth: params.maxDepth,
                detailsPanel: () =>
                  new SuspendResumeDetailsPanel(trace, threads),
              });
              activeTrack = next;
              prev?.[Symbol.dispose]();
              return next;
            },
          });
          return res.data;
        };

        return {
          render(ctx, params) {
            return getTrack(params)?.render(ctx);
          },
          getHeight(params) {
            return getTrack(params)?.getHeight() ?? 0;
          },
          getSliceVerticalBounds(depth, params) {
            return getTrack(params)?.getSliceVerticalBounds(depth);
          },
          getTrackShellButtons(params) {
            return getTrack(params)?.getTrackShellButtons();
          },
          onMouseMove(event, params) {
            getTrack(params)?.onMouseMove(event);
          },
          onMouseClick(event, params) {
            return getTrack(params)?.onMouseClick(event) ?? false;
          },
          onMouseDoubleClick(event, params) {
            return getTrack(params)?.onMouseDoubleClick(event) ?? false;
          },
          onMouseOut(params) {
            getTrack(params)?.onMouseOut();
          },
          renderTooltip(params) {
            return getTrack(params)?.renderTooltip();
          },
          getSnapPoint(targetTime, thresholdPx, timescale, params) {
            return getTrack(params)?.getSnapPoint(
              targetTime,
              thresholdPx,
              timescale,
            );
          },
          [Symbol.dispose]() {
            activeTrack?.[Symbol.dispose]();
            activeTrack = undefined;
            trackMemo.dispose();
          },
        };
      },
      async resolveEventBounds(eventId, params) {
        if (params.trackIds.length === 0) return undefined;
        const res = await trace.engine.query(`
          SELECT ts, dur
          FROM slice
          WHERE id = ${eventId} AND track_id IN (${params.trackIds.join(',')})
        `);
        const row = res.maybeFirstRow({ts: LONG, dur: LONG});
        if (row === undefined) return undefined;
        return {
          ts: Time.fromRaw(row.ts),
          dur: Duration.fromRaw(row.dur),
        };
      },
      async findAdjacentEvent(eventId, direction, params) {
        if (params.trackIds.length === 0) return undefined;
        const windowFunc = direction === 'next' ? 'LEAD' : 'LAG';
        const res = await trace.engine.query(`
          WITH cte AS (
            SELECT
              id,
              ${windowFunc}(id) OVER (ORDER BY ts, id) AS adjacentId
            FROM slice
            WHERE track_id IN (${params.trackIds.join(',')})
          )
          SELECT adjacentId FROM cte WHERE id = ${eventId}
        `);
        return res.maybeFirstRow({adjacentId: NUM_NULL})?.adjacentId ?? undefined;
      },
      detailsPanel() {
        return new SuspendResumeDetailsPanel(trace, threads);
      },
    }),
  );
}

export default class implements PerfettoPlugin {
  static readonly id = 'org.kernel.SuspendResumeLatency';
  static readonly dependencies = [ThreadPlugin, TraceProcessorTrackPlugin];

  async onTraceLoad(ctx: Trace): Promise<void> {
    const threads = ctx.plugins.getPlugin(ThreadPlugin).getThreadMap();
    registerSuspendResumeTrackRenderer(ctx, threads);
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
        renderer: SUSPEND_RESUME_TRACK_RENDERER.bind({trackIds, maxDepth}),
        facets: [
          TP_SLICE_FACET.bind({trackIds}),
          TRACK_KIND_FACET.bind({kinds: [SLICE_TRACK_KIND]}),
        ],
      });
      ctx.defaultWorkspace.addChildInOrder(track);
    }
  }
}
