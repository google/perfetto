// Copyright (C) 2023 The Android Open Source Project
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
import {assertTrue} from '../../base/assert';
import {AsyncMemo, AtomicTaskQueue} from '../../base/async_memo';
import {BigintMath as BIMath} from '../../base/bigint_math';
import {clamp} from '../../base/math_utils';
import {Duration, Time} from '../../base/time';
import {exists} from '../../base/utils';
import {getColorForSlice} from '../../components/colorizer';
import {ThreadSliceDetailsPanel} from '../../components/details/thread_slice_details_tab';
import {SliceTrack, renderTooltip} from '../../components/tracks/slice_track';
import type {TrackEventDetailsPanel} from '../../public/details_panel';
import type {Trace} from '../../public/trace';
import {
  defineTrackComponent,
  defineTrackFacet,
  defineTrackRendererId,
  type TrackComponentInstance,
} from '../../public/track';
import {SourceDataset} from '../../trace_processor/dataset';
import type {Engine} from '../../trace_processor/engine';
import {
  LONG,
  LONG_NULL,
  NUM,
  NUM_NULL,
  STR_NULL,
} from '../../trace_processor/query_result';
import {createPerfettoTable} from '../../trace_processor/sql_utils';
import {CallstackDetailsSection} from './callstack_details_section';
import {SLICE_TRACK_SCHEMAS} from './slice_tracks';

export const TP_CALLSTACK_FACET = defineTrackFacet(
  'dev.perfetto.TpCallstack',
  z.object({
    hasCallstacks: z.boolean(),
  }),
);

export const TP_SLICE_TRACK_PARAMS_SCHEMA = z.object({
  trackIds: z.array(z.number()).readonly(),
  maxDepth: z.number().optional(),
  depthTableName: z.string().optional(),
  showCallstackDetails: z.boolean().optional(),
  description: z.string().optional(),
  schemaType: z.string().optional(),
  trackName: z.string().optional(),
});

export type TraceProcessorSliceTrackParams = z.infer<
  typeof TP_SLICE_TRACK_PARAMS_SCHEMA
>;

export const TP_SLICE_TRACK_RENDERER = defineTrackRendererId(
  'dev.perfetto.TraceProcessorSliceTrack',
  TP_SLICE_TRACK_PARAMS_SCHEMA,
);

const sliceSchemaByType = new Map(SLICE_TRACK_SCHEMAS.map((s) => [s.type, s]));

function buildSyncDataset(
  trackIds: ReadonlyArray<number>,
  depthTableName?: string,
) {
  assertTrue(trackIds.length > 0);

  if (trackIds.length === 1) {
    return new SourceDataset({
      schema,
      select: {
        id: 'id',
        ts: 'ts',
        dur: 'dur',
        depth: 'depth',
        name: 'name',
        thread_dur: 'thread_dur',
        track_id: 'track_id',
        category: 'category',
        correlation_id: "extract_arg(arg_set_id, 'correlation_id')",
        arg_set_id: 'arg_set_id',
        parent_id: 'parent_id',
      },
      src: 'slice',
      filter: {
        col: 'track_id',
        eq: trackIds[0]!,
      },
    });
  }

  const tableName = depthTableName ?? `__async_slice_depth_${trackIds[0]}`;
  return new SourceDataset({
    schema,
    select: {
      id: 'id',
      ts: 'ts',
      dur: 'dur',
      depth: {
        join: 'depth',
        expr: 'depth.depth',
      },
      name: 'name',
      thread_dur: 'thread_dur',
      track_id: 'track_id',
      category: 'category',
      correlation_id: "extract_arg(arg_set_id, 'correlation_id')",
      arg_set_id: 'arg_set_id',
      parent_id: 'parent_id',
    },
    src: 'slice',
    joins: {
      depth: {
        from: `${tableName} USING (id)`,
        unique: true,
      },
    },
    filter: {
      col: 'track_id',
      in: trackIds,
    },
  });
}

function createTpSliceDetailsPanel(
  trace: Trace,
  showCallstackDetails?: boolean,
): TrackEventDetailsPanel {
  if (showCallstackDetails) {
    return new ThreadSliceDetailsPanel(trace, {
      rightSections: [new CallstackDetailsSection(trace)],
    });
  }
  return new ThreadSliceDetailsPanel(trace);
}

export function registerTraceProcessorSliceTrackRenderer(trace: Trace): void {
  if (trace.tracks.getTrackRenderer(TP_SLICE_TRACK_RENDERER.id) !== undefined) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<TraceProcessorSliceTrackParams>({
      id: TP_SLICE_TRACK_RENDERER.id,
      schema: TP_SLICE_TRACK_PARAMS_SCHEMA,
      rootTableName: 'slice',
      description: (params) => {
        const s =
          params.schemaType !== undefined
            ? sliceSchemaByType.get(params.schemaType)
            : undefined;
        const renderer = s?.description?.({
          name: params.trackName,
          description: params.description,
        });
        if (renderer !== undefined) {
          return renderer();
        }
        return params.description;
      },
      createInstance: ({
        trackKey,
      }): TrackComponentInstance<TraceProcessorSliceTrackParams> => {
        const queue = new AtomicTaskQueue();
        const depthTableMemo = new AsyncMemo<string>(queue);
        let currentParams: TraceProcessorSliceTrackParams | undefined;
        let resolvedDepthTable: string | undefined;
        let sliceTrack: SliceTrack<typeof schema> | undefined;

        const getOrCreateTrack = (
          params: TraceProcessorSliceTrackParams,
        ): SliceTrack<typeof schema> => {
          currentParams = params;
          if (sliceTrack === undefined) {
            sliceTrack = SliceTrack.create({
              trace,
              uri: trackKey,
              dataset: () => {
                const p = currentParams ?? params;
                return buildSyncDataset(
                  p.trackIds,
                  p.depthTableName ?? resolvedDepthTable,
                );
              },
              sliceName: (row) => (row.name === null ? '[null]' : row.name),
              initialMaxDepth: params.maxDepth,
              rootTableName: 'slice',
              fillRatio: (row) => {
                if (row.dur > 0n && row.thread_dur !== null) {
                  return clamp(BIMath.ratio(row.thread_dur, row.dur), 0, 1);
                }
                return 1;
              },
              tooltip: (slice) =>
                renderTooltip(trace, slice, {
                  title: slice.title,
                  extras:
                    exists(slice.row.category) &&
                    m('', 'Category: ', slice.row.category),
                }),
              detailsPanel: () =>
                createTpSliceDetailsPanel(
                  trace,
                  currentParams?.showCallstackDetails,
                ),
              colorizer: (row) => {
                if (row.correlation_id) {
                  return getColorForSlice(row.correlation_id, {
                    stripTrailingDigits: false,
                  });
                }
                if (row.name) {
                  return getColorForSlice(row.name);
                }
                return getColorForSlice(`${row.id}`);
              },
            });
          }
          return sliceTrack;
        };

        return {
          render(ctx, params) {
            currentParams = params;
            if (
              params.trackIds.length > 1 &&
              params.depthTableName === undefined
            ) {
              const tableName = `__async_slice_depth_${params.trackIds[0]}`;
              const res = depthTableMemo.use({
                key: {trackIds: params.trackIds},
                compute: async () => {
                  await createPerfettoTable({
                    name: tableName,
                    engine: trace.engine,
                    as: `
                      select
                        id,
                        layout_depth as depth,
                        ${Math.min(...params.trackIds)} AS minTrackId
                      from experimental_slice_layout('${params.trackIds.join(',')}')
                    `,
                  });
                  return tableName;
                },
              });
              if (res.data === undefined) {
                return;
              }
              resolvedDepthTable = res.data;
            }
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
            depthTableMemo.dispose();
          },
        };
      },
      async resolveEventBounds(eventId, params) {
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
        const adjacentId = res.maybeFirstRow({
          adjacentId: NUM_NULL,
        })?.adjacentId;
        return adjacentId ?? undefined;
      },
      detailsPanel(_sel, params) {
        return createTpSliceDetailsPanel(trace, params.showCallstackDetails);
      },
    }),
  );
}

export interface TraceProcessorSliceTrackAttrs {
  readonly trace: Trace;
  readonly uri: string;
  readonly maxDepth?: number;
  readonly trackIds: ReadonlyArray<number>;
  readonly detailsPanel?: (row: {id: number}) => TrackEventDetailsPanel;
  readonly depthTableName?: string;
}

const schema = {
  id: NUM,
  ts: LONG,
  dur: LONG,
  name: STR_NULL,
  depth: NUM,
  thread_dur: LONG_NULL,
  category: STR_NULL,
  correlation_id: STR_NULL,
  arg_set_id: NUM_NULL,
  parent_id: NUM_NULL,
  track_id: NUM,
};

export async function createTraceProcessorSliceTrack({
  trace,
  uri,
  maxDepth,
  trackIds,
  detailsPanel,
  depthTableName,
}: TraceProcessorSliceTrackAttrs) {
  return SliceTrack.create({
    trace,
    uri,
    dataset: await getDataset(trace.engine, trackIds, depthTableName),
    sliceName: (row) => (row.name === null ? '[null]' : row.name),
    initialMaxDepth: maxDepth,
    rootTableName: 'slice',
    fillRatio: (row) => {
      if (row.dur > 0n && row.thread_dur !== null) {
        return clamp(BIMath.ratio(row.thread_dur, row.dur), 0, 1);
      } else {
        return 1;
      }
    },
    tooltip: (slice) => {
      return renderTooltip(trace, slice, {
        title: slice.title,
        extras:
          exists(slice.row.category) && m('', 'Category: ', slice.row.category),
      });
    },
    detailsPanel: detailsPanel
      ? (row) => detailsPanel(row)
      : () => new ThreadSliceDetailsPanel(trace),
    colorizer: (row) => {
      if (row.correlation_id) {
        return getColorForSlice(row.correlation_id, {
          stripTrailingDigits: false,
        });
      }
      if (row.name) {
        return getColorForSlice(row.name);
      }
      return getColorForSlice(`${row.id}`);
    },
  });
}

async function getDataset(
  engine: Engine,
  trackIds: ReadonlyArray<number>,
  depthTableName?: string,
) {
  assertTrue(trackIds.length > 0);

  if (trackIds.length === 1) {
    // Single track case - use depth directly from slice table
    return new SourceDataset({
      schema,
      select: {
        id: 'id',
        ts: 'ts',
        dur: 'dur',
        depth: 'depth',
        name: 'name',
        thread_dur: 'thread_dur',
        track_id: 'track_id',
        category: 'category',
        correlation_id: "extract_arg(arg_set_id, 'correlation_id')",
        arg_set_id: 'arg_set_id',
        parent_id: 'parent_id',
      },
      src: 'slice',
      filter: {
        col: 'track_id',
        eq: trackIds[0]!,
      },
    });
  } else {
    // Multiple tracks case - need to compute layout depths.
    // If no depth table name provided, create one with a constant name.
    const tableName = depthTableName ?? `__async_slice_depth_${trackIds[0]}`;

    if (depthTableName === undefined) {
      // Create the depth table if not provided by caller
      await createPerfettoTable({
        name: tableName,
        engine,
        as: `
          select
            id,
            layout_depth as depth,
            ${Math.min(...trackIds)} AS minTrackId
          from experimental_slice_layout('${trackIds.join(',')}')
        `,
      });
    }

    // Join slice with the depth table (caller-provided or self-created).
    return new SourceDataset({
      schema,
      select: {
        id: 'id',
        ts: 'ts',
        dur: 'dur',
        depth: {
          join: 'depth',
          expr: 'depth.depth',
        },
        name: 'name',
        thread_dur: 'thread_dur',
        track_id: 'track_id',
        category: 'category',
        correlation_id: "extract_arg(arg_set_id, 'correlation_id')",
        arg_set_id: 'arg_set_id',
        parent_id: 'parent_id',
      },
      src: 'slice',
      joins: {
        depth: {
          from: `${tableName} USING (id)`,
          unique: true,
        },
      },
      filter: {
        col: 'track_id',
        in: trackIds,
      },
    });
  }
}
