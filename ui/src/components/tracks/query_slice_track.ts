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
  defineTrackRendererId,
  type TrackComponentInstance,
} from '../../public/track';
import {SourceDataset, type DatasetSchema} from '../../trace_processor/dataset';
import type {Engine} from '../../trace_processor/engine';
import {
  type InferRowType,
  LONG,
  LONG_NULL,
  NUM,
  NUM_NULL,
  type SqlValue,
  STR_NULL,
} from '../../trace_processor/query_result';
import {escapeSearchQuery} from '../../trace_processor/query_utils';
import {stripTrailingSemicolons} from '../../trace_processor/sql_utils';
import {SliceTrack} from './slice_track';
import {SliceTrackDetailsPanel} from './slice_track_details_panel';

export const QUERY_SLICE_TRACK_PARAMS_SCHEMA = z.object({
  // SQL query or table/view name exposing at least `ts`.
  sqlSource: z.string(),
  // Whether `sqlSource` exposes an integer `id` column. When false/omitted,
  // `SliceTrack` auto-generates `id` via `ROW_NUMBER() OVER (ORDER BY ts)`.
  hasId: z.boolean().optional(),
  // Whether `sqlSource` exposes `dur`. Defaults to true. Set false for
  // instant-only event tracks.
  hasDur: z.boolean().optional(),
  // Whether `sqlSource` exposes `name`. Defaults to true.
  hasName: z.boolean().optional(),
  // Whether `sqlSource` exposes `depth`. When false/omitted, layout depth is
  // computed automatically.
  hasDepth: z.boolean().optional(),
  // Whether `sqlSource` exposes `layer`. Defaults to false.
  hasLayer: z.boolean().optional(),
  // Optional root SQL table name (for SQL selection & flow attribution).
  rootTableName: z.string().optional(),
  // Optional initial max depth estimate for height before first load.
  initialMaxDepth: z.number().optional(),
  // Optional Perfetto SQL modules to INCLUDE before querying `sqlSource`.
  modules: z.array(z.string()).readonly().optional(),
  // Optional track description displayed in the track shell.
  description: z.string().optional(),
});

export type QuerySliceTrackParams = z.infer<
  typeof QUERY_SLICE_TRACK_PARAMS_SCHEMA
>;

export const QUERY_SLICE_TRACK_RENDERER = defineTrackRendererId(
  'dev.perfetto.QuerySliceTrack',
  QUERY_SLICE_TRACK_PARAMS_SCHEMA,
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

type QuerySliceRowSchema = {
  readonly id?: typeof NUM;
  readonly ts: typeof LONG;
  readonly dur?: typeof LONG_NULL;
  readonly name?: typeof STR_NULL;
  readonly depth?: typeof NUM;
  readonly layer?: typeof NUM;
} & DatasetSchema;

function buildDataset(
  params: QuerySliceTrackParams,
): SourceDataset<QuerySliceRowSchema> {
  const schema: QuerySliceRowSchema = {
    ts: LONG,
    ...(params.hasId === true ? {id: NUM} : {}),
    ...(params.hasDur !== false ? {dur: LONG_NULL} : {}),
    ...(params.hasName !== false ? {name: STR_NULL} : {}),
    ...(params.hasDepth === true ? {depth: NUM} : {}),
    ...(params.hasLayer === true ? {layer: NUM} : {}),
  };
  return new SourceDataset({
    src: stripTrailingSemicolons(params.sqlSource),
    schema,
  });
}

function queryWithId(params: QuerySliceTrackParams): string {
  const dataset = buildDataset(params);
  if (params.hasId === true) {
    return dataset.query();
  }
  return `
    SELECT
      ROW_NUMBER() OVER (ORDER BY ts) AS id,
      *
    FROM (${dataset.query()})
  `;
}

/**
 * Registers the reusable `QUERY_SLICE_TRACK_RENDERER` TrackComponent (plus
 * node search support) on `trace`. Registered automatically by core during
 * trace load; safe to call multiple times on the same trace.
 */
export function registerQuerySliceTrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(QUERY_SLICE_TRACK_RENDERER.id) !== undefined
  ) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<QuerySliceTrackParams>({
      id: QUERY_SLICE_TRACK_RENDERER.id,
      schema: QUERY_SLICE_TRACK_PARAMS_SCHEMA,
      description: (params) => params.description,
      rootTableName: (params) => params.rootTableName,
      createInstance: ({
        trackKey,
      }): TrackComponentInstance<QuerySliceTrackParams> => {
        const queue = new AtomicTaskQueue();
        const modulesMemo = new AsyncMemo<boolean>(queue);
        let currentParams: QuerySliceTrackParams | undefined;
        let sliceTrack: SliceTrack<QuerySliceRowSchema> | undefined;

        const getOrCreateTrack = (
          params: QuerySliceTrackParams,
        ): SliceTrack<QuerySliceRowSchema> => {
          currentParams = params;
          if (sliceTrack === undefined) {
            sliceTrack = SliceTrack.create({
              trace,
              uri: trackKey,
              rootTableName: params.rootTableName,
              initialMaxDepth: params.initialMaxDepth,
              dataset: () => buildDataset(currentParams ?? params),
            });
          }
          return sliceTrack;
        };

        return {
          render(ctx, params) {
            const track = getOrCreateTrack(params);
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
            return track.render(ctx);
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
            modulesMemo.dispose();
          },
        };
      },
      async resolveEventBounds(eventId, params) {
        if (params.modules !== undefined && params.modules.length > 0) {
          await ensureModulesIncluded(trace.engine, params.modules);
        }
        const dataset = buildDataset(params);
        const query = queryWithId(params);
        const result = await trace.engine.query(`
          SELECT *
          FROM (${query})
          WHERE id = ${eventId}
        `);
        const row = result.iter(dataset.schema);
        if (!row.valid()) return undefined;

        const data: Record<string, SqlValue> = {};
        for (const col of result.columns()) {
          data[col] = row.get(col);
        }
        return {
          ...data,
          ts: Time.fromRaw(row.ts),
        };
      },
      async findAdjacentEvent(eventId, direction, params) {
        if (params.modules !== undefined && params.modules.length > 0) {
          await ensureModulesIncluded(trace.engine, params.modules);
        }
        const query = queryWithId(params);
        const windowFunc = direction === 'next' ? 'LEAD' : 'LAG';
        const res = await trace.engine.query(`
          WITH cte AS (
            SELECT
              id,
              ${windowFunc}(id) OVER (ORDER BY ts, id) AS adjacentId
            FROM (${query})
          )
          SELECT adjacentId FROM cte WHERE id = ${eventId}
        `);
        const adjacentId = res.maybeFirstRow({
          adjacentId: NUM_NULL,
        })?.adjacentId;
        return adjacentId ?? undefined;
      },
      detailsPanel(sel, params) {
        const dataset = buildDataset(params);
        return new SliceTrackDetailsPanel(
          trace,
          dataset,
          sel as unknown as InferRowType<QuerySliceRowSchema>,
        );
      },
    }),
  );

  trace.search?.registerNodeSearchProvider({
    name: 'Query slice tracks',
    async search(nodes, searchTerm, engine) {
      const searchLiteral = escapeSearchQuery(searchTerm);
      const parsedId = Number(searchTerm);
      const idClause = Number.isInteger(parsedId) ? `OR id = ${parsedId}` : '';
      const matches = [];

      for (const node of nodes) {
        const params = node.getRendererParams(QUERY_SLICE_TRACK_RENDERER);
        if (params === undefined || params.hasName === false) continue;
        if (params.modules !== undefined && params.modules.length > 0) {
          await ensureModulesIncluded(engine, params.modules);
        }
        const query = queryWithId(params);
        const res = await engine.query(`
          SELECT id, ts
          FROM (${query})
          WHERE name GLOB ${searchLiteral} ${idClause}
          ORDER BY ts
        `);
        const it = res.iter({id: NUM, ts: LONG});
        for (; it.valid(); it.next()) {
          matches.push({
            eventId: it.id,
            ts: Time.fromRaw(it.ts),
            trackKey: node.key,
          });
        }
      }
      return matches;
    },
  });
}
