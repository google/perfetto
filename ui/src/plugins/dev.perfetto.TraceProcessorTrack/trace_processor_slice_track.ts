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
import {BigintMath as BIMath} from '../../base/bigint_math';
import {clamp} from '../../base/math_utils';
import {exists} from '../../base/utils';
import {getColorForSlice} from '../../components/colorizer';
import {ThreadSliceDetailsPanel} from '../../components/details/thread_slice_details_tab';
import {SliceTrack, renderTooltip} from '../../components/tracks/slice_track';
import type {TrackEventDetailsPanel} from '../../public/details_panel';
import type {Trace} from '../../public/trace';
import {defineTrackFacet, defineTrackRendererId} from '../../public/track';
import {SourceDataset} from '../../trace_processor/dataset';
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
    SliceTrack.defineComponent({
      id: TP_SLICE_TRACK_RENDERER.id,
      schema: TP_SLICE_TRACK_PARAMS_SCHEMA,
      trace,
      rootTableName: 'slice',
      initialMaxDepth: (params) => params.maxDepth,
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
      prepare: (params) => {
        if (params.trackIds.length <= 1 || params.depthTableName !== undefined) {
          return undefined;
        }
        const tableName = `__async_slice_depth_${params.trackIds[0]}`;
        return {
          key: params.trackIds.join(','),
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
          },
        };
      },
      dataset: (params) =>
        buildSyncDataset(params.trackIds, params.depthTableName),
      sliceName: (row) => (row.name === null ? '[null]' : row.name),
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
    }),
  );

  trace.selection.registerTrackEventDetailsPanel({
    id: 'dev.perfetto.TpSliceDetails',
    name: 'Slice Details',
    priority: 0,
    create(_sel, node) {
      const params = node.getRendererParams(TP_SLICE_TRACK_RENDERER);
      if (params === undefined) return undefined;
      return createTpSliceDetailsPanel(trace, params.showCallstackDetails);
    },
  });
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
