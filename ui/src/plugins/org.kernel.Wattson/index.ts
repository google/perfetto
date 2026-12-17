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

import './styles.scss';
import {z} from 'zod';
import {AsyncMemo, AtomicTaskQueue} from '../../base/async_memo';
import {createAggregationTab} from '../../components/aggregation_adapter';
import {
  type ChartHeightSize,
  chartSizeDescriptor,
  CounterTrack,
  yDisplayDescriptor,
  type YMode,
  yModeDescriptor,
  type YRange,
  yRangeRoundingDescriptor,
  yRangeSettingDescriptor,
} from '../../components/tracks/counter_track';
import {QUERY_COUNTER_CHART_HEIGHT_SCHEMA} from '../../components/tracks/query_counter_track';
import {QUERY_SLICE_TRACK_RENDERER} from '../../components/tracks/query_slice_track';
import type {App} from '../../public/app';
import type {PerfettoPlugin} from '../../public/plugin';
import type {RouteArgs} from '../../public/route_schema';
import type {Trace} from '../../public/trace';
import {
  CPU_FACET,
  defineTrackComponent,
  defineTrackParamSetting,
  defineTrackRendererId,
  TRACK_KIND_FACET,
  type TrackComponentInstance,
} from '../../public/track';
import {SLICE_TRACK_KIND} from '../../public/track_kinds';
import {TrackNode} from '../../public/workspace';
import type {Engine} from '../../trace_processor/engine';
import {NUM} from '../../trace_processor/query_result';
import SchedPlugin from '../dev.perfetto.Sched';
import {WattsonEstimateSelectionAggregator} from './estimate_aggregator';
import {
  WattsonCpuPackageSelectionAggregator,
  WattsonGpuPackageSelectionAggregator,
} from './package_aggregator';
import {WattsonProcessSelectionAggregator} from './process_aggregator';
import {WattsonTaskSummary} from './task_summary';
import {WattsonThreadSelectionAggregator} from './thread_aggregator';
import {
  CPUSS_ESTIMATE_TRACK_KIND,
  GPUSS_ESTIMATE_TRACK_KIND,
  TPUSS_ESTIMATE_TRACK_KIND,
  WATTSON_ESTIMATE_FACET,
} from './track_kinds';
import {createCpuWarnings, missingWattsonCpuConfigs} from './warning';
import {addWattsonThreadTrack} from './wattson_thread_utils';

export const WATTSON_ESTIMATE_TRACK_PARAMS_SCHEMA = z.object({
  queryKey: z.string(),
  yRangeSharingKey: z.string(),
  missingEvents: z.array(z.string()).readonly().optional(),
  yMode: z.enum(['value', 'delta', 'rate']).optional(),
  yRange: z.enum(['all', 'viewport']).optional(),
  yDisplay: z.enum(['zero', 'minmax', 'log']).optional(),
  yRangeRounding: z.enum(['strict', 'human_readable']).optional(),
  chartHeightSize: QUERY_COUNTER_CHART_HEIGHT_SCHEMA.optional(),
});

export type WattsonEstimateTrackParams = z.infer<
  typeof WATTSON_ESTIMATE_TRACK_PARAMS_SCHEMA
>;

export const WATTSON_ESTIMATE_TRACK_RENDERER = defineTrackRendererId(
  'org.kernel.Wattson.EstimateTrack',
  WATTSON_ESTIMATE_TRACK_PARAMS_SCHEMA,
);

function registerWattsonEstimateTrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(WATTSON_ESTIMATE_TRACK_RENDERER.id) !==
    undefined
  ) {
    return;
  }

  let moduleIncluded: Promise<void> | undefined;
  const ensureModule = () => {
    if (moduleIncluded === undefined) {
      moduleIncluded = trace.engine
        .query(`INCLUDE PERFETTO MODULE wattson.ui.continuous_estimates;`)
        .then(() => undefined);
    }
    return moduleIncluded;
  };

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<WattsonEstimateTrackParams>({
      id: WATTSON_ESTIMATE_TRACK_RENDERER.id,
      schema: WATTSON_ESTIMATE_TRACK_PARAMS_SCHEMA,
      pluginId: 'org.kernel.Wattson',
      description: (params) =>
        params.missingEvents !== undefined && params.missingEvents.length > 0
          ? createCpuWarnings([...params.missingEvents])
          : undefined,
      settings: [
        defineTrackParamSetting({
          descriptor: yModeDescriptor,
          getValue: (p: WattsonEstimateTrackParams): YMode =>
            p.yMode ?? 'value',
          setValue: (p, yMode) => ({...p, yMode}),
        }),
        defineTrackParamSetting({
          descriptor: yRangeSettingDescriptor,
          getValue: (p: WattsonEstimateTrackParams): YRange =>
            p.yRange ?? 'all',
          setValue: (p, yRange) => ({...p, yRange}),
        }),
        defineTrackParamSetting({
          descriptor: yDisplayDescriptor,
          getValue: (
            p: WattsonEstimateTrackParams,
          ): 'zero' | 'minmax' | 'log' => p.yDisplay ?? 'zero',
          setValue: (p, yDisplay) => ({...p, yDisplay}),
        }),
        defineTrackParamSetting({
          descriptor: yRangeRoundingDescriptor,
          getValue: (
            p: WattsonEstimateTrackParams,
          ): 'strict' | 'human_readable' =>
            p.yRangeRounding ?? 'human_readable',
          setValue: (p, yRangeRounding) => ({...p, yRangeRounding}),
        }),
        defineTrackParamSetting({
          descriptor: chartSizeDescriptor,
          getValue: (p: WattsonEstimateTrackParams): ChartHeightSize =>
            p.chartHeightSize ?? 1,
          setValue: (p, chartHeightSize) => ({...p, chartHeightSize}),
        }),
      ],
      createInstance: ({
        trackKey,
      }): TrackComponentInstance<WattsonEstimateTrackParams> => {
        const queue = new AtomicTaskQueue();
        const moduleMemo = new AsyncMemo<boolean>(queue);
        let currentParams: WattsonEstimateTrackParams | undefined;

        const counterTrack = CounterTrack.create({
          trace,
          uri: trackKey,
          sqlSource: () => {
            const qk = currentParams?.queryKey ?? '';
            return `SELECT ts, ${qk} AS value FROM _system_state_${qk}`;
          },
          unit: 'mW',
        });

        const syncDisplayOptions = (params: WattsonEstimateTrackParams) => {
          counterTrack.setDisplayOptions({
            yMode: params.yMode ?? 'value',
            yRange: params.yRange ?? 'all',
            yDisplay: params.yDisplay ?? 'zero',
            yRangeRounding: params.yRangeRounding ?? 'human_readable',
            chartHeightSize: params.chartHeightSize ?? 1,
            unit: 'mW',
            yRangeSharingKey: params.yRangeSharingKey,
          });
        };

        return {
          render(ctx, params) {
            currentParams = params;
            syncDisplayOptions(params);
            const res = moduleMemo.use({
              key: true,
              compute: async () => {
                await ensureModule();
                return true;
              },
            });
            if (res.data === undefined) {
              return;
            }
            return counterTrack.render(ctx);
          },
          getHeight(params) {
            syncDisplayOptions(params);
            return counterTrack.getHeight();
          },
          onMouseMove(event, params) {
            currentParams = params;
            counterTrack.onMouseMove(event);
          },
          onMouseOut(params) {
            currentParams = params;
            counterTrack.onMouseOut();
          },
          renderTooltip(params) {
            currentParams = params;
            return counterTrack.renderTooltip();
          },
          [Symbol.dispose]() {
            counterTrack[Symbol.dispose]();
            moduleMemo.dispose();
          },
        };
      },
    }),
  );
}

const WINDOW_MAP: Record<string, string> = {
  perfetto_wattson_markers: 'markers',
  perfetto_wattson_trace: 'trace',
  perfetto_wattson_apps: 'atrace_apps',
  perfetto_wattson_app_startup: 'app_startup',
};

export default class Wattson implements PerfettoPlugin {
  static readonly id = `org.kernel.Wattson`;
  static readonly dependencies = [SchedPlugin];
  public static windowsOfInterest = new Set<string>();

  static onActivate(_app: App, args: RouteArgs): void {
    const metrics: string[] = [];
    if (typeof args.metrics === 'string') {
      metrics.push(...args.metrics.split('--'));
    }
    Wattson.updateWindowsOfInterest(metrics);
  }

  async onTraceLoad(ctx: Trace): Promise<void> {
    const [markersSupported, cpuSupported, gpuSupported, tpuSupported] =
      await Promise.all([
        hasWattsonMarkersSupport(ctx.engine),
        hasWattsonCpuSupport(ctx.engine),
        hasWattsonGpuSupport(ctx.engine),
        hasWattsonTpuSupport(ctx.engine),
      ]);

    const missingEvents = markersSupported
      ? await missingWattsonCpuConfigs(ctx.engine)
      : [];

    // Short circuit if Wattson is not supported for this Perfetto trace
    if (!(markersSupported || cpuSupported || gpuSupported || tpuSupported)) {
      return;
    }

    registerWattsonEstimateTrackRenderer(ctx);

    // Register selection aggregators that are common to all subsystems.
    ctx.selection.registerAreaSelectionTab(
      createAggregationTab(ctx, new WattsonEstimateSelectionAggregator()),
    );

    const group = new TrackNode({name: 'Wattson', isSummary: true});
    ctx.defaultWorkspace.addChildInOrder(group);

    if (markersSupported) {
      await addWattsonMarkersElements(ctx, group);
    }
    if (cpuSupported || markersSupported) {
      await addWattsonCpuElements(ctx, group, missingEvents);
    }
    if (gpuSupported) {
      await addWattsonGpuElements(ctx, group);
    }
    if (tpuSupported) {
      await addWattsonTpuElements(ctx, group);
    }

    if (Wattson.windowsOfInterest.size > 0) {
      await this.pinThreadPowerTracks(ctx);
      Wattson.windowsOfInterest.clear();
    }
  }

  async pinThreadPowerTracks(ctx: Trace) {
    if (Wattson.windowsOfInterest.size === 0) return;

    // Gather all utids from all windows
    const windowQueries = Array.from(Wattson.windowsOfInterest)
      .map((window) => {
        const suffix = WINDOW_MAP[window];
        if (suffix === undefined) return undefined;
        return `
          INCLUDE PERFETTO MODULE wattson.aggregation;
          INCLUDE PERFETTO MODULE wattson.windows;

          SELECT utid
          FROM wattson_threads_aggregation!(wattson_window_${suffix})
          GROUP BY utid
          ORDER BY SUM(total_mws) DESC
          LIMIT 3
        `;
      })
      .filter((q): q is string => q !== undefined);

    const queryResults = await Promise.all(
      windowQueries.map((q) => ctx.engine.query(q)),
    );

    const utidsToPin = new Set<number>();
    for (const result of queryResults) {
      const it = result.iter({utid: NUM});
      for (; it.valid(); it.next()) {
        utidsToPin.add(it.utid);
      }
    }

    // Only add tracks of unique utids
    for (const utid of utidsToPin) {
      await addWattsonThreadTrack(ctx, utid, {pin: true, scrollTo: false});
    }
  }

  public static updateWindowsOfInterest(metrics: string[]) {
    for (const metric of metrics) {
      for (const key of Object.keys(WINDOW_MAP)) {
        if (metric.includes(key)) {
          Wattson.windowsOfInterest.add(key);
        }
      }
    }
  }
}

async function hasWattsonMarkersSupport(engine: Engine): Promise<boolean> {
  const result = await engine.query(`
    INCLUDE PERFETTO MODULE wattson.windows;
    SELECT EXISTS (
      SELECT 1 FROM wattson_window_markers
    ) AS supported
  `);
  return !!result.firstRow({supported: NUM}).supported;
}

async function hasWattsonCpuSupport(engine: Engine): Promise<boolean> {
  const result = await engine.query(`
    INCLUDE PERFETTO MODULE wattson.device_infos;
    SELECT
      EXISTS (SELECT 1 FROM _wattson_device) as device,
      EXISTS (SELECT 1 FROM cpu_counter_track WHERE type = 'cpu_frequency') as freq,
      EXISTS (SELECT 1 FROM cpu_counter_track WHERE type = 'cpu_idle') as idle
  `);
  const row = result.firstRow({device: NUM, freq: NUM, idle: NUM});
  return !!row.device && !!row.freq && !!row.idle;
}

async function hasWattsonGpuSupport(engine: Engine): Promise<boolean> {
  const result = await engine.query(`
    INCLUDE PERFETTO MODULE android.gpu.frequency;
    INCLUDE PERFETTO MODULE wattson.gpu.freq_idle;
    INCLUDE PERFETTO MODULE wattson.curves.utils;
    SELECT
      EXISTS (SELECT 1 FROM android_gpu_frequency) as freq,
      EXISTS (SELECT 1 FROM _gpu_power_state) as idle,
      EXISTS (SELECT 1 FROM _gpu_filtered_curves) as has_curves
  `);
  const row = result.firstRow({freq: NUM, idle: NUM, has_curves: NUM});
  return !!row.freq && !!row.idle && !!row.has_curves;
}

async function hasWattsonTpuSupport(engine: Engine): Promise<boolean> {
  const result = await engine.query(`
    INCLUDE PERFETTO MODULE wattson.tpu.freq_idle;
    SELECT EXISTS (
      SELECT 1 FROM _tpu_freq WHERE dur IS NOT NULL
    ) AS supported
  `);
  return !!result.firstRow({supported: NUM}).supported;
}

async function addWattsonMarkersElements(_ctx: Trace, group: TrackNode) {
  group.addChildInOrder(
    new TrackNode({
      name: 'Wattson markers window',
      renderer: QUERY_SLICE_TRACK_RENDERER.bind({
        sqlSource: '_wattson_markers_window',
        hasId: false,
        hasDur: true,
        hasName: true,
        modules: ['wattson.windows'],
      }),
      facets: [TRACK_KIND_FACET.bind({kinds: [SLICE_TRACK_KIND]})],
    }),
  );
}

async function addWattsonCpuElements(
  ctx: Trace,
  group: TrackNode,
  missingEvents: string[],
) {
  const taskSummary = new WattsonTaskSummary(ctx.engine);

  // CPUs estimate as part of CPU subsystem
  const cpuResult = await ctx.engine.query(
    `SELECT cpu FROM cpu WHERE machine_id = 0`,
  );
  const it = cpuResult.iter({cpu: NUM});
  for (; it.valid(); it.next()) {
    const queryKey = `cpu${it.cpu}_mw`;
    group.addChildInOrder(
      new TrackNode({
        name: `Cpu${it.cpu} estimate`,
        renderer: WATTSON_ESTIMATE_TRACK_RENDERER.bind({
          queryKey,
          yRangeSharingKey: 'CpuSubsystem',
          missingEvents: missingEvents.length > 0 ? missingEvents : undefined,
        }),
        facets: [
          TRACK_KIND_FACET.bind({kinds: [CPUSS_ESTIMATE_TRACK_KIND]}),
          WATTSON_ESTIMATE_FACET.bind({wattson: `CPU${it.cpu}`}),
          CPU_FACET.bind({cpu: it.cpu}),
        ],
      }),
    );
  }

  group.addChildInOrder(
    new TrackNode({
      name: `DSU/SCU estimate`,
      renderer: WATTSON_ESTIMATE_TRACK_RENDERER.bind({
        queryKey: 'dsu_scu_mw',
        yRangeSharingKey: 'CpuSubsystem',
      }),
      facets: [
        TRACK_KIND_FACET.bind({kinds: [CPUSS_ESTIMATE_TRACK_KIND]}),
        WATTSON_ESTIMATE_FACET.bind({wattson: 'Dsu_Scu'}),
      ],
    }),
  );

  // Register selection aggregators.
  ctx.selection.registerAreaSelectionTab(
    createAggregationTab(
      ctx,
      new WattsonThreadSelectionAggregator(ctx, taskSummary),
    ),
  );
  ctx.selection.registerAreaSelectionTab(
    createAggregationTab(
      ctx,
      new WattsonProcessSelectionAggregator(taskSummary),
    ),
  );

  if (await isProcessMetadataPresent(ctx.engine)) {
    ctx.selection.registerAreaSelectionTab(
      createAggregationTab(
        ctx,
        new WattsonCpuPackageSelectionAggregator(taskSummary),
      ),
    );
  }
}

async function isProcessMetadataPresent(engine: Engine) {
  const packageInfo = await engine.query(`
    INCLUDE PERFETTO MODULE android.process_metadata;
    SELECT COUNT(*) as count FROM android_process_metadata
    WHERE package_name IS NOT NULL
  `);
  return packageInfo.firstRow({count: NUM}).count > 0;
}

async function addWattsonGpuElements(ctx: Trace, group: TrackNode) {
  group.addChildInOrder(
    new TrackNode({
      name: `GPU Estimate`,
      renderer: WATTSON_ESTIMATE_TRACK_RENDERER.bind({
        queryKey: 'gpu_mw',
        yRangeSharingKey: 'GpuSubsystem',
      }),
      facets: [
        TRACK_KIND_FACET.bind({kinds: [GPUSS_ESTIMATE_TRACK_KIND]}),
        WATTSON_ESTIMATE_FACET.bind({wattson: 'Gpu'}),
      ],
    }),
  );

  ctx.selection.registerAreaSelectionTab(
    createAggregationTab(ctx, new WattsonGpuPackageSelectionAggregator()),
  );
}

async function addWattsonTpuElements(_ctx: Trace, group: TrackNode) {
  group.addChildInOrder(
    new TrackNode({
      name: `TPU Estimate`,
      renderer: WATTSON_ESTIMATE_TRACK_RENDERER.bind({
        queryKey: 'tpu_mw',
        yRangeSharingKey: 'TpuSubsystem',
      }),
      facets: [
        TRACK_KIND_FACET.bind({kinds: [TPUSS_ESTIMATE_TRACK_KIND]}),
        WATTSON_ESTIMATE_FACET.bind({wattson: 'Tpu'}),
      ],
    }),
  );
}
