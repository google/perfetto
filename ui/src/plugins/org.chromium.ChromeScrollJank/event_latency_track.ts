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

import {z} from 'zod';
import {getColorForSlice} from '../../components/colorizer';
import {SliceTrack} from '../../components/tracks/slice_track';
import type {Trace} from '../../public/trace';
import {defineTrackRendererId} from '../../public/track';
import {SourceDataset} from '../../trace_processor/dataset';
import {LONG, NUM, STR} from '../../trace_processor/query_result';
import {EventLatencySliceDetailsPanel} from './event_latency_details_panel';
import {JANKY_LATENCY_NAME} from './event_latency_model';
import {JANK_COLOR} from './jank_colors';
import {EVENT_LATENCY_TRACK} from './tracks';

export const EVENT_LATENCY_TRACK_PARAMS_SCHEMA = z.object({});

export type EventLatencyTrackParams = z.infer<
  typeof EVENT_LATENCY_TRACK_PARAMS_SCHEMA
>;

export const EVENT_LATENCY_TRACK_RENDERER = defineTrackRendererId(
  'org.chromium.ChromeScrollJank.EventLatencyTrack',
  EVENT_LATENCY_TRACK_PARAMS_SCHEMA,
);

export function registerEventLatencyTrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(EVENT_LATENCY_TRACK_RENDERER.id) !== undefined
  ) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    SliceTrack.defineComponent({
      id: EVENT_LATENCY_TRACK_RENDERER.id,
      schema: EVENT_LATENCY_TRACK_PARAMS_SCHEMA,
      trace,
      rootTableName: EVENT_LATENCY_TRACK.tableName,
      dataset: () =>
        new SourceDataset({
          schema: {
            id: NUM,
            ts: LONG,
            dur: LONG,
            name: STR,
            depth: NUM,
          },
          src: EVENT_LATENCY_TRACK.tableName,
        }),
      colorizer: (row) =>
        row.name === JANKY_LATENCY_NAME
          ? JANK_COLOR
          : getColorForSlice(row.name),
    }),
  );

  trace.selection.registerTrackEventDetailsPanel({
    id: 'org.chromium.ChromeScrollJank.EventLatencyDetails',
    name: 'Event Latency Details',
    create(sel, node) {
      if (node.getRendererParams(EVENT_LATENCY_TRACK_RENDERER) === undefined) {
        return undefined;
      }
      return new EventLatencySliceDetailsPanel(trace, sel.eventId);
    },
  });

  trace.selection.registerSqlSelectionResolver({
    sqlTableName: EVENT_LATENCY_TRACK.tableName,
    async resolve(ids, nodes) {
      const node = nodes.find(
        (n) => n.getRendererParams(EVENT_LATENCY_TRACK_RENDERER) !== undefined,
      );
      if (node === undefined) return [];
      const res = await trace.engine.query(`
        SELECT id
        FROM ${EVENT_LATENCY_TRACK.tableName}
        WHERE id IN (${ids.join(',')})
      `);
      const matches: {trackUri: string; eventId: number}[] = [];
      for (const it = res.iter({id: NUM}); it.valid(); it.next()) {
        matches.push({trackUri: node.key, eventId: it.id});
      }
      return matches;
    },
  });
}
