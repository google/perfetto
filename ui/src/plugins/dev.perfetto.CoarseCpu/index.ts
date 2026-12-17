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

import m from 'mithril';
import {z} from 'zod';
import {ensureExists} from '../../base/assert';
import {Icons} from '../../base/semantic_icons';
import {Time} from '../../base/time';
import {Cpu} from '../../components/cpu';
import {
  type ChartHeightSize,
  chartSizeDescriptor,
  yDisplayDescriptor,
  type YMode,
  yModeDescriptor,
  type YRange,
  yRangeRoundingDescriptor,
  yRangeSettingDescriptor,
} from '../../components/tracks/counter_track';
import {QUERY_COUNTER_CHART_HEIGHT_SCHEMA} from '../../components/tracks/query_counter_track';
import type {PerfettoPlugin} from '../../public/plugin';
import type {Trace} from '../../public/trace';
import {
  CPU_FACET,
  defineTrackComponent,
  defineTrackParamSetting,
  defineTrackRendererId,
  TP_COUNTER_FACET,
  TRACK_KIND_FACET,
  type TrackComponentInstance,
} from '../../public/track';
import {COUNTER_TRACK_KIND} from '../../public/track_kinds';
import {getMachineCount} from '../../public/utils';
import {TrackNode} from '../../public/workspace';
import {
  LONG,
  LONG_NULL,
  NUM,
  NUM_NULL,
  STR,
  STR_NULL,
} from '../../trace_processor/query_result';
import {Anchor} from '../../widgets/anchor';
import StandardGroupsPlugin from '../dev.perfetto.StandardGroups';
import TraceProcessorTrackPlugin from '../dev.perfetto.TraceProcessorTrack';
import {CounterDetailsPanel} from '../dev.perfetto.TraceProcessorTrack/counter_details_panel';
import {TraceProcessorCounterTrack} from '../dev.perfetto.TraceProcessorTrack/trace_processor_counter_track';

export const COARSE_CPU_TRACK_PARAMS_SCHEMA = z.object({
  trackId: z.number(),
  trackName: z.string(),
  metric: z.string(),
  yMode: z.enum(['value', 'delta', 'rate']).optional(),
  yRange: z.enum(['all', 'viewport']).optional(),
  yDisplay: z.enum(['zero', 'minmax', 'log']).optional(),
  yRangeRounding: z.enum(['strict', 'human_readable']).optional(),
  chartHeightSize: QUERY_COUNTER_CHART_HEIGHT_SCHEMA.optional(),
});

export type CoarseCpuTrackParams = z.infer<
  typeof COARSE_CPU_TRACK_PARAMS_SCHEMA
>;

export const COARSE_CPU_TRACK_RENDERER = defineTrackRendererId(
  'dev.perfetto.CoarseCpuTrack',
  COARSE_CPU_TRACK_PARAMS_SCHEMA,
);

const PROC_STAT_MAN_PAGE =
  'https://man7.org/linux/man-pages/man5/proc_stat.5.html';

interface MetricInfo {
  readonly groupName: string;
  readonly sortOrder: number;
  readonly blurb: string;
}

const METRICS: Record<string, MetricInfo> = {
  user_ns: {
    groupName: 'User Time',
    sortOrder: 0,
    blurb: 'Time spent in user mode.',
  },
  user_nice_ns: {
    groupName: 'Nice Time',
    sortOrder: 1,
    blurb: 'Time spent in user mode with low priority (nice).',
  },
  system_mode_ns: {
    groupName: 'Kernel Time',
    sortOrder: 2,
    blurb: 'Time spent in system (kernel) mode.',
  },
  idle_ns: {
    groupName: 'Idle Time',
    sortOrder: 3,
    blurb:
      'Time spent in the idle task. This value should be USER_HZ times the ' +
      'second entry in the /proc/uptime pseudo-file.',
  },
  io_wait_ns: {
    groupName: 'IO Wait Time',
    sortOrder: 4,
    blurb:
      'Time waiting for I/O to complete. This value is not reliable for ' +
      'reasons documented in the man page.',
  },
  irq_ns: {
    groupName: 'Hardware IRQ Time',
    sortOrder: 5,
    blurb: 'Time servicing hardware interrupts.',
  },
  softirq_ns: {
    groupName: 'Soft IRQ Time',
    sortOrder: 6,
    blurb: 'Time servicing softirqs.',
  },
  steal_ns: {
    groupName: 'Steal Time',
    sortOrder: 7,
    blurb:
      'Stolen time: time spent in other operating systems when running in a ' +
      'virtualized environment.',
  },
};

function renderDescription(blurb: string): m.Children {
  return m('', [
    blurb,
    m('br'),
    'Sourced from /proc/stat. See ',
    m(
      Anchor,
      {
        href: PROC_STAT_MAN_PAGE,
        target: '_blank',
        icon: Icons.ExternalLink,
      },
      'proc_stat(5)',
    ),
    ' for details.',
  ]);
}

function registerCoarseCpuTrackRenderer(trace: Trace): void {
  if (trace.tracks.getTrackRenderer(COARSE_CPU_TRACK_RENDERER.id) !== undefined) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<CoarseCpuTrackParams>({
      id: COARSE_CPU_TRACK_RENDERER.id,
      schema: COARSE_CPU_TRACK_PARAMS_SCHEMA,
      description: (params) => {
        const info = METRICS[params.metric];
        return info !== undefined ? renderDescription(info.blurb) : undefined;
      },
      settings: [
        defineTrackParamSetting({
          descriptor: yModeDescriptor,
          getValue: (p: CoarseCpuTrackParams): YMode => p.yMode ?? 'delta',
          setValue: (p, yMode) => ({...p, yMode}),
        }),
        defineTrackParamSetting({
          descriptor: yRangeSettingDescriptor,
          getValue: (p: CoarseCpuTrackParams): YRange => p.yRange ?? 'all',
          setValue: (p, yRange) => ({...p, yRange}),
        }),
        defineTrackParamSetting({
          descriptor: yDisplayDescriptor,
          getValue: (p: CoarseCpuTrackParams): 'zero' | 'minmax' | 'log' =>
            p.yDisplay ?? 'zero',
          setValue: (p, yDisplay) => ({...p, yDisplay}),
        }),
        defineTrackParamSetting({
          descriptor: yRangeRoundingDescriptor,
          getValue: (p: CoarseCpuTrackParams): 'strict' | 'human_readable' =>
            p.yRangeRounding ?? 'human_readable',
          setValue: (p, yRangeRounding) => ({...p, yRangeRounding}),
        }),
        defineTrackParamSetting({
          descriptor: chartSizeDescriptor,
          getValue: (p: CoarseCpuTrackParams): ChartHeightSize =>
            p.chartHeightSize ?? 1,
          setValue: (p, chartHeightSize) => ({...p, chartHeightSize}),
        }),
      ],
      createInstance: ({
        trackKey,
      }): TrackComponentInstance<CoarseCpuTrackParams> => {
        let track: TraceProcessorCounterTrack | undefined;

        const syncTrack = (
          params: CoarseCpuTrackParams,
        ): TraceProcessorCounterTrack => {
          if (track === undefined) {
            track = new TraceProcessorCounterTrack({
              trace,
              uri: trackKey,
              trackId: params.trackId,
              trackName: params.trackName,
              yMode: params.yMode ?? 'delta',
              yRange: params.yRange,
              yDisplay: params.yDisplay,
              yRangeRounding: params.yRangeRounding,
              chartHeightSize: params.chartHeightSize,
            });
          } else {
            track.setDisplayOptions({
              yMode: params.yMode ?? 'delta',
              yRange: params.yRange ?? 'all',
              yDisplay: params.yDisplay ?? 'zero',
              yRangeRounding: params.yRangeRounding ?? 'human_readable',
              chartHeightSize: params.chartHeightSize ?? 1,
            });
          }
          return track;
        };

        return {
          render(ctx, params) {
            return syncTrack(params).render(ctx);
          },
          getHeight(params) {
            return syncTrack(params).getHeight();
          },
          onMouseMove(event, params) {
            syncTrack(params).onMouseMove(event);
          },
          onMouseClick(event, params) {
            return syncTrack(params).onMouseClick(event);
          },
          onMouseOut(params) {
            syncTrack(params).onMouseOut();
          },
          renderTooltip(params) {
            return syncTrack(params).renderTooltip();
          },
          [Symbol.dispose]() {
            track?.[Symbol.dispose]();
          },
        };
      },
      async resolveEventBounds(eventId, params) {
        const res = await trace.engine.query(`
          WITH CTE AS (
            SELECT
              id,
              ts AS leftTs
            FROM counter
            WHERE track_id = ${params.trackId} AND id = ${eventId}
          )
          SELECT
            *,
            (
              SELECT ts
              FROM counter
              WHERE track_id = ${params.trackId} AND ts > leftTs
              ORDER BY ts ASC
              LIMIT 1
            ) AS rightTs
          FROM CTE
        `);
        const row = res.maybeFirstRow({leftTs: LONG, rightTs: LONG_NULL});
        if (row === undefined) return undefined;
        const ts = Time.fromRaw(row.leftTs);
        const dur =
          row.rightTs !== null
            ? Time.sub(Time.fromRaw(row.rightTs), ts)
            : Time.sub(trace.traceInfo.end, ts);
        return {ts, dur};
      },
      detailsPanel(_sel, params) {
        return new CounterDetailsPanel(
          trace,
          params.trackName,
          '',
          '',
          `
            select id, ts, value, arg_set_id
            from counter
            where track_id = ${params.trackId}
          `,
        );
      },
    }),
  );
}

export default class implements PerfettoPlugin {
  static readonly id = 'dev.perfetto.CoarseCpu';
  static readonly dependencies = [
    StandardGroupsPlugin,
    TraceProcessorTrackPlugin,
  ];

  async onTraceLoad(ctx: Trace): Promise<void> {
    registerCoarseCpuTrackRenderer(ctx);
    const numMachines = await getMachineCount(ctx.engine);
    const result = await ctx.engine.query(`
      include perfetto module viz.summary.counters;

      select
        ct.id as trackId,
        extract_arg(ct.dimension_arg_set_id, 'cpu') as cpu,
        extract_arg(ct.dimension_arg_set_id, 'cpustat_key') as metric,
        ct.machine_id as machineId,
        machine.name as machineName,
        machine.label_index as machineLabelIndex,
        ifnull(cpu.ucpu, extract_arg(ct.dimension_arg_set_id, 'cpu')) as ucpu
      from counter_track ct
      join _counter_track_summary using (id)
      left join cpu
        on cpu.cpu = extract_arg(ct.dimension_arg_set_id, 'cpu')
       and cpu.machine_id = ct.machine_id
      left join machine on machine.id = ct.machine_id
      where ct.type = 'cpustat'
      order by metric, ucpu
    `);

    const it = result.iter({
      trackId: NUM,
      cpu: NUM,
      metric: STR,
      machineId: NUM,
      machineName: STR_NULL,
      machineLabelIndex: NUM_NULL,
      ucpu: NUM,
    });
    if (!it.valid()) return;

    const cpuStandardGroup = ctx.plugins
      .getPlugin(StandardGroupsPlugin)
      .getOrCreateStandardGroup(ctx.defaultWorkspace, 'CPU');

    const metricGroups = new Map<string, TrackNode>();

    for (; it.valid(); it.next()) {
      const {
        trackId,
        cpu,
        metric,
        machineId,
        machineName,
        machineLabelIndex,
        ucpu,
      } = it;

      const info = ensureExists(METRICS[metric]);

      let metricGroup = metricGroups.get(metric);
      if (metricGroup === undefined) {
        metricGroup = new TrackNode({
          name: info.groupName,
          isSummary: true,
          sortOrder: info.sortOrder,
        });
        metricGroups.set(metric, metricGroup);
        cpuStandardGroup.addChildInOrder(metricGroup);
      }

      const trackName = `${info.groupName} (CPU ${new Cpu(ucpu, cpu, machineId, machineName ?? undefined, machineLabelIndex ?? undefined, numMachines).toString()})`;

      metricGroup.addChildInOrder(
        new TrackNode({
          name: trackName,
          renderer: COARSE_CPU_TRACK_RENDERER.bind({
            trackId,
            trackName,
            metric,
            yMode: 'delta',
          }),
          facets: [
            TP_COUNTER_FACET.bind({trackId, type: 'cpustat'}),
            CPU_FACET.bind({cpu, ucpu}),
            TRACK_KIND_FACET.bind({
              kinds: [COUNTER_TRACK_KIND],
              type: 'cpustat',
            }),
          ],
        }),
      );
    }
  }
}
