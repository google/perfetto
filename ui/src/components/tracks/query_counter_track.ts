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
import type {Trace} from '../../public/trace';
import {defineTrackRendererId} from '../../public/track';
import type {Engine} from '../../trace_processor/engine';
import {stripTrailingSemicolons} from '../../trace_processor/sql_utils';
import {
  COUNTER_CHART_HEIGHT_SCHEMA,
  COUNTER_DISPLAY_PARAMS_SCHEMA,
  counterDisplayParamSettings,
  CounterTrack,
} from './counter_track';

export const QUERY_COUNTER_CHART_HEIGHT_SCHEMA = COUNTER_CHART_HEIGHT_SCHEMA;

export const QUERY_COUNTER_TRACK_PARAMS_SCHEMA =
  COUNTER_DISPLAY_PARAMS_SCHEMA.extend({
    // SQL query or table/view name exposing `(ts, value)`.
    sqlSource: z.string(),
    unit: z.string().optional(),
    rateUnit: z.string().optional(),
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
    CounterTrack.defineComponent<QueryCounterTrackParams>({
      id: QUERY_COUNTER_TRACK_RENDERER.id,
      schema: QUERY_COUNTER_TRACK_PARAMS_SCHEMA,
      trace,
      description: (params) => params.description,
      settings: counterDisplayParamSettings<QueryCounterTrackParams>(),
      sqlSource: (params) => stripTrailingSemicolons(params.sqlSource),
      options: (params) => ({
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
      }),
      prepare: (params) =>
        params.modules !== undefined && params.modules.length > 0
          ? {
              key: params.modules.join(','),
              compute: () =>
                ensureModulesIncluded(trace.engine, params.modules!),
            }
          : undefined,
    }),
  );
}
