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
import {AsyncMemo, AtomicTaskQueue} from '../../base/async_memo';
import {Time} from '../../base/time';
import type {Trace} from '../../public/trace';
import {
  defineTrackComponent,
  defineTrackParamSetting,
  defineTrackRendererId,
  type TrackComponentInstance,
} from '../../public/track';
import type {Engine} from '../../trace_processor/engine';
import {stripTrailingSemicolons} from '../../trace_processor/sql_utils';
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
} from './counter_track';

export const QUERY_COUNTER_CHART_HEIGHT_SCHEMA = z.union([
  z.literal(1),
  z.literal(2),
  z.literal(4),
  z.literal(8),
  z.literal(16),
  z.literal(32),
]);

export const QUERY_COUNTER_TRACK_PARAMS_SCHEMA = z.object({
  // SQL query or table/view name exposing `(ts, value)`.
  sqlSource: z.string(),
  unit: z.string().optional(),
  rateUnit: z.string().optional(),
  yMode: z.enum(['value', 'delta', 'rate']).optional(),
  yRange: z.enum(['all', 'viewport']).optional(),
  yDisplay: z.enum(['zero', 'minmax', 'log']).optional(),
  yRangeRounding: z.enum(['strict', 'human_readable']).optional(),
  chartHeightSize: QUERY_COUNTER_CHART_HEIGHT_SCHEMA.optional(),
  yOverrideMinimum: z.number().optional(),
  yOverrideMaximum: z.number().optional(),
  yRangeSharingKey: z.string().optional(),
  // Optional end timestamp as a stringified bigint (JSON-safe).
  endTs: z.string().optional(),
  // Optional Perfetto SQL modules to INCLUDE before querying `sqlSource`.
  modules: z.array(z.string()).readonly().optional(),
  // Optional track description displayed in the track shell.
  description: z.string().optional(),
});

export type QueryCounterTrackParams = z.infer<
  typeof QUERY_COUNTER_TRACK_PARAMS_SCHEMA
>;

export const QUERY_COUNTER_TRACK_RENDERER = defineTrackRendererId(
  'dev.perfetto.QueryCounterTrack',
  QUERY_COUNTER_TRACK_PARAMS_SCHEMA,
);

const includedModulesByEngine = new WeakMap<Engine, Set<string>>();

async function ensureModulesIncluded(
  engine: Engine,
  modules: ReadonlyArray<string>,
): Promise<void> {
  if (modules.length === 0) return;
  let included = includedModulesByEngine.get(engine);
  if (included === undefined) {
    included = new Set<string>();
    includedModulesByEngine.set(engine, included);
  }
  const missing = modules.filter((m) => !included.has(m));
  if (missing.length === 0) return;
  await engine.query(
    missing.map((m) => `INCLUDE PERFETTO MODULE ${m};`).join('\n'),
  );
  for (const m of missing) {
    included.add(m);
  }
}

/**
 * Registers the reusable `QUERY_COUNTER_TRACK_RENDERER` TrackComponent on
 * `trace`. Registered automatically by core during trace load; safe to call
 * multiple times on the same trace.
 */
export function registerQueryCounterTrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(QUERY_COUNTER_TRACK_RENDERER.id) !== undefined
  ) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<QueryCounterTrackParams>({
      id: QUERY_COUNTER_TRACK_RENDERER.id,
      schema: QUERY_COUNTER_TRACK_PARAMS_SCHEMA,
      description: (params) => params.description,
      settings: [
        defineTrackParamSetting({
          descriptor: yModeDescriptor,
          getValue: (p: QueryCounterTrackParams): YMode => p.yMode ?? 'value',
          setValue: (p, yMode) => ({...p, yMode}),
        }),
        defineTrackParamSetting({
          descriptor: yRangeSettingDescriptor,
          getValue: (p: QueryCounterTrackParams): YRange => p.yRange ?? 'all',
          setValue: (p, yRange) => ({...p, yRange}),
        }),
        defineTrackParamSetting({
          descriptor: yDisplayDescriptor,
          getValue: (p: QueryCounterTrackParams): 'zero' | 'minmax' | 'log' =>
            p.yDisplay ?? 'zero',
          setValue: (p, yDisplay) => ({...p, yDisplay}),
        }),
        defineTrackParamSetting({
          descriptor: yRangeRoundingDescriptor,
          getValue: (
            p: QueryCounterTrackParams,
          ): 'strict' | 'human_readable' =>
            p.yRangeRounding ?? 'human_readable',
          setValue: (p, yRangeRounding) => ({...p, yRangeRounding}),
        }),
        defineTrackParamSetting({
          descriptor: chartSizeDescriptor,
          getValue: (p: QueryCounterTrackParams): ChartHeightSize =>
            p.chartHeightSize ?? 1,
          setValue: (p, chartHeightSize) => ({...p, chartHeightSize}),
        }),
      ],
      createInstance: ({
        trackKey,
      }): TrackComponentInstance<QueryCounterTrackParams> => {
        const queue = new AtomicTaskQueue();
        const modulesMemo = new AsyncMemo<boolean>(queue);
        let currentParams: QueryCounterTrackParams | undefined;

        const counterTrack = CounterTrack.create({
          trace,
          uri: trackKey,
          sqlSource: () =>
            stripTrailingSemicolons(currentParams?.sqlSource ?? ''),
        });

        const syncDisplayOptions = (params: QueryCounterTrackParams) => {
          counterTrack.setDisplayOptions({
            yMode: params.yMode ?? 'value',
            yRange: params.yRange ?? 'all',
            yDisplay: params.yDisplay ?? 'zero',
            yRangeRounding: params.yRangeRounding ?? 'human_readable',
            chartHeightSize: params.chartHeightSize ?? 1,
            unit: params.unit,
            rateUnit: params.rateUnit,
            yOverrideMinimum: params.yOverrideMinimum,
            yOverrideMaximum: params.yOverrideMaximum,
            yRangeSharingKey: params.yRangeSharingKey,
            endTs:
              params.endTs !== undefined
                ? Time.fromRaw(BigInt(params.endTs))
                : undefined,
          });
        };

        return {
          render(ctx, params) {
            currentParams = params;
            syncDisplayOptions(params);
            if (params.modules !== undefined && params.modules.length > 0) {
              const mods = params.modules;
              const res = modulesMemo.use({
                key: {modules: mods},
                compute: async () => {
                  await ensureModulesIncluded(trace.engine, mods);
                  return true;
                },
              });
              if (res.data === undefined) {
                return;
              }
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
            modulesMemo.dispose();
          },
        };
      },
    }),
  );
}
