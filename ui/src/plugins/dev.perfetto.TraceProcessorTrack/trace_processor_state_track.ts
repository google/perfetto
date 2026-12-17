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
import {exists} from '../../base/utils';
import {getColorForSlice} from '../../components/colorizer';
import {SliceTrack, renderTooltip} from '../../components/tracks/slice_track';
import type {Trace} from '../../public/trace';
import {defineTrackRendererId} from '../../public/track';
import {SourceDataset} from '../../trace_processor/dataset';
import {LONG, NUM, STR_NULL} from '../../trace_processor/query_result';
import {StateDetailsPanel} from './state_details_panel';

export const TP_STATE_TRACK_PARAMS_SCHEMA = z.object({
  trackId: z.number(),
  trackName: z.string(),
});

export type TraceProcessorStateTrackParams = z.infer<
  typeof TP_STATE_TRACK_PARAMS_SCHEMA
>;

export const TP_STATE_TRACK_RENDERER = defineTrackRendererId(
  'dev.perfetto.TraceProcessorStateTrack',
  TP_STATE_TRACK_PARAMS_SCHEMA,
);

export function registerTraceProcessorStateTrackRenderer(trace: Trace): void {
  if (trace.tracks.getTrackRenderer(TP_STATE_TRACK_RENDERER.id) !== undefined) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    SliceTrack.defineComponent({
      id: TP_STATE_TRACK_RENDERER.id,
      schema: TP_STATE_TRACK_PARAMS_SCHEMA,
      trace,
      rootTableName: 'state',
      initialMaxDepth: 0,
      dataset: (params) =>
        new SourceDataset({
          schema,
          select: {
            id: 'id',
            ts: 'ts',
            dur: 'dur',
            depth: '0',
            value: 'value',
            category: 'category',
          },
          src: "(SELECT * FROM state WHERE value != '')",
          filter: {
            col: 'track_id',
            eq: params.trackId,
          },
        }),
      sliceName: (row) => (row.value === null ? '[null]' : row.value),
      fillRatio: () => 1,
      tooltip: (slice) =>
        renderTooltip(trace, slice, {
          title: slice.title,
          extras:
            exists(slice.row.category) &&
            m('', 'Category: ', slice.row.category),
        }),
      colorizer: (row) => {
        if (row.value) {
          return getColorForSlice(row.value);
        }
        return getColorForSlice(`${row.id}`);
      },
    }),
  );

  trace.selection.registerTrackEventDetailsPanel({
    id: 'dev.perfetto.TpStateDetails',
    name: 'State Details',
    priority: 0,
    create(_sel, node) {
      const params = node.getRendererParams(TP_STATE_TRACK_RENDERER);
      if (params === undefined) return undefined;
      return new StateDetailsPanel(trace, params.trackName);
    },
  });
}

const schema = {
  id: NUM,
  ts: LONG,
  dur: LONG,
  value: STR_NULL,
  depth: NUM, // always 0 in SQL
  category: STR_NULL,
};
