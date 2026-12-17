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

import m from 'mithril';
import {z} from 'zod';
import {BigintMath} from '../../base/bigint_math';
import {clamp} from '../../base/math_utils';
import {Icons} from '../../base/semantic_icons';
import {sqliteString} from '../../base/string_utils';
import type {Trace} from '../../public/trace';
import {defineTrackRendererId} from '../../public/track';
import {SourceDataset} from '../../trace_processor/dataset';
import {LONG, LONG_NULL, NUM, STR} from '../../trace_processor/query_result';
import {Button} from '../../widgets/button';
import {ThreadSliceDetailsPanel} from '../details/thread_slice_details_tab';
import {SliceTrack} from './slice_track';

export const VISUALIZED_ARGS_TRACK_PARAMS_SCHEMA = z.object({
  trackId: z.number(),
  argName: z.string(),
});

export type VisualizedArgsTrackParams = z.infer<
  typeof VISUALIZED_ARGS_TRACK_PARAMS_SCHEMA
>;

export const VISUALIZED_ARGS_TRACK_RENDERER = defineTrackRendererId(
  'dev.perfetto.VisualizedArgsTrack',
  VISUALIZED_ARGS_TRACK_PARAMS_SCHEMA,
);

function removeVisualizedArgsTracksForArg(trace: Trace, argName: string): void {
  const toRemove = [];
  for (const ws of trace.workspaces.all) {
    for (const node of ws.flatTracks) {
      const params = node.getRendererParams(VISUALIZED_ARGS_TRACK_RENDERER);
      if (params?.argName === argName) {
        toRemove.push(node);
      }
    }
  }
  for (const node of toRemove) {
    node.remove();
  }
}

function buildVisualizedArgsDataset(params: VisualizedArgsTrackParams) {
  return new SourceDataset({
    schema: {
      id: NUM,
      ts: LONG,
      dur: LONG,
      name: STR,
      track_id: LONG,
      thread_dur: LONG_NULL,
    },
    src: `
      select s.id, s.ts, s.dur, args.display_value as name, s.track_id, s.thread_dur
      from slice s
      join args using (arg_set_id)
      where args.key = ${sqliteString(params.argName)}
    `,
    filter: {
      col: 'track_id',
      eq: params.trackId,
    },
  });
}

/**
 * Registers the reusable `VISUALIZED_ARGS_TRACK_RENDERER` TrackComponent on
 * `trace`. Registered automatically by core during trace load; safe to call
 * multiple times on the same trace.
 */
export function registerVisualizedArgsTrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(VISUALIZED_ARGS_TRACK_RENDERER.id) !==
    undefined
  ) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    SliceTrack.defineComponent({
      id: VISUALIZED_ARGS_TRACK_RENDERER.id,
      schema: VISUALIZED_ARGS_TRACK_PARAMS_SCHEMA,
      trace,
      dataset: (params) => buildVisualizedArgsDataset(params),
      fillRatio: (row) => {
        if (row.dur > 0n && row.thread_dur !== null) {
          return clamp(BigintMath.ratio(row.thread_dur, row.dur), 0, 1);
        }
        return 1;
      },
      getTrackShellButtons: (params) =>
        m(Button, {
          onclick: () =>
            removeVisualizedArgsTracksForArg(trace, params.argName),
          icon: Icons.Close,
          title: 'Close all visualised args tracks for this arg',
          compact: true,
        }),
    }),
  );

  trace.selection.registerTrackEventDetailsPanel({
    id: 'dev.perfetto.VisualizedArgsDetails',
    name: 'Slice Details',
    priority: 10,
    create(_sel, node) {
      if (
        node.getRendererParams(VISUALIZED_ARGS_TRACK_RENDERER) === undefined
      ) {
        return undefined;
      }
      return new ThreadSliceDetailsPanel(trace);
    },
  });
}
