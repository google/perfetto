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
import {ThreadSliceDetailsPanel} from '../../components/details/thread_slice_details_tab';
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
import TraceProcessorTrackPlugin from '../dev.perfetto.TraceProcessorTrack';
import {createTraceProcessorSliceTrack} from '../dev.perfetto.TraceProcessorTrack/trace_processor_slice_track';

export const LINUX_RPM_TRACK_PARAMS_SCHEMA = z.object({
  trackIds: z.array(z.number()).readonly(),
  maxDepth: z.number().optional(),
});

export type LinuxRpmTrackParams = z.infer<typeof LINUX_RPM_TRACK_PARAMS_SCHEMA>;

export const LINUX_RPM_TRACK_RENDERER = defineTrackRendererId(
  'org.kernel.LinuxKernelSubsystems.RpmTrack',
  LINUX_RPM_TRACK_PARAMS_SCHEMA,
);

function registerLinuxRpmTrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(LINUX_RPM_TRACK_RENDERER.id) !== undefined
  ) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<LinuxRpmTrackParams>({
      id: LINUX_RPM_TRACK_RENDERER.id,
      schema: LINUX_RPM_TRACK_PARAMS_SCHEMA,
      pluginId: 'org.kernel.LinuxKernelSubsystems',
      rootTableName: 'slice',
      createInstance: ({
        trackKey,
      }): TrackComponentInstance<LinuxRpmTrackParams> => {
        type TpSliceTrack = Awaited<
          ReturnType<typeof createTraceProcessorSliceTrack>
        >;
        const queue = new AtomicTaskQueue();
        const trackMemo = new AsyncMemo<TpSliceTrack>(queue);
        let activeTrack: TpSliceTrack | undefined;

        const getTrack = (
          params: LinuxRpmTrackParams,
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
        return new ThreadSliceDetailsPanel(trace);
      },
    }),
  );
}

// This plugin renders visualizations of subsystems of the Linux kernel.
export default class implements PerfettoPlugin {
  static readonly id = 'org.kernel.LinuxKernelSubsystems';
  static readonly dependencies = [TraceProcessorTrackPlugin];

  async onTraceLoad(ctx: Trace): Promise<void> {
    registerLinuxRpmTrackRenderer(ctx);
    const kernel = new TrackNode({
      name: 'Linux Kernel',
      isSummary: true,
    });
    const rpm = await this.addRpmTracks(ctx);
    if (rpm.hasChildren) {
      ctx.defaultWorkspace.addChildInOrder(kernel);
      kernel.addChildInOrder(rpm);
    }
  }

  // Add tracks to visualize the runtime power state transitions for Linux
  // kernel devices (devices managed by Linux drivers).
  async addRpmTracks(ctx: Trace) {
    const numMachines = await getMachineCount(ctx.engine);
    const result = await ctx.engine.query(`
      with rpm_tracks as (
        select
          t.id,
          t.machine_id,
          extract_arg(t.dimension_arg_set_id, 'linux_device') as deviceName,
          coalesce(
            extract_arg(t.dimension_arg_set_id, 'linux_device'),
            'track_' || t.id
          ) as deviceKey
        from track t
        join _slice_track_summary using (id)
        where type = 'linux_rpm'
      )
      select
        t.machine_id as machineId,
        machine.name as machineName,
        machine.label_index as machineLabelIndex,
        min(t.deviceName) as deviceName,
        group_concat(t.id) as trackIds,
        __max_layout_depth(count(), group_concat(t.id)) as maxDepth
      from rpm_tracks t
      left join machine on machine.id = t.machine_id
      group by t.machine_id, t.deviceKey
      order by t.machine_id, lower(t.deviceName);
    `);

    const it = result.iter({
      machineId: NUM,
      machineName: STR_NULL,
      machineLabelIndex: NUM_NULL,
      deviceName: STR_NULL,
      trackIds: STR,
      maxDepth: NUM,
    });
    const rpm = new TrackNode({
      name: 'Runtime Power Management',
      isSummary: true,
    });
    for (; it.valid(); it.next()) {
      const trackIds = it.trackIds.split(',').map(Number);
      const rawName = it.deviceName ?? `Track ${trackIds[0]}`;
      const name = getTrackName({
        name: rawName,
        machineName: it.machineName,
        machineLabelIndex: it.machineLabelIndex,
        numMachines,
      });
      const track = new TrackNode({
        name,
        renderer: LINUX_RPM_TRACK_RENDERER.bind({
          trackIds,
          maxDepth: it.maxDepth,
        }),
        facets: [
          TP_SLICE_FACET.bind({trackIds}),
          TRACK_KIND_FACET.bind({kinds: [SLICE_TRACK_KIND]}),
        ],
      });
      rpm.addChildInOrder(track);
    }
    return rpm;
  }
}
