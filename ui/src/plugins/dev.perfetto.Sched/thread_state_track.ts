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
import {HSLColor} from '../../base/color';
import type {ColorScheme} from '../../base/color_scheme';
import {Icons} from '../../base/semantic_icons';
import {ColorVariant, SliceTrack} from '../../components/tracks/slice_track';
import type {Trace} from '../../public/trace';
import {defineTrackRendererId} from '../../public/track';
import {SourceDataset} from '../../trace_processor/dataset';
import {LONG, NUM, NUM_NULL, STR} from '../../trace_processor/query_result';
import {Anchor} from '../../widgets/anchor';
import {colorForThreadState} from './common';
import {ThreadStateDetailsPanel} from './thread_state_details_panel';

export const THREAD_STATE_TRACK_PARAMS_SCHEMA = z.object({
  utid: z.number(),
});

export type ThreadStateTrackParams = z.infer<
  typeof THREAD_STATE_TRACK_PARAMS_SCHEMA
>;

export const THREAD_STATE_TRACK_RENDERER = defineTrackRendererId(
  'dev.perfetto.ThreadStateTrack',
  THREAD_STATE_TRACK_PARAMS_SCHEMA,
);

export function buildThreadStateDataset(utid: number) {
  return new SourceDataset({
    schema: {
      id: NUM,
      ts: LONG,
      dur: LONG,
      layer: NUM,
      ucpu: NUM_NULL,
      utid: NUM,
      state: STR,
      depth: NUM,
    },
    select: {
      id: 'id',
      ts: 'ts',
      dur: 'dur',
      ucpu: 'ucpu',
      utid: 'utid',
      state: 'sched_state_io_to_human_readable_string(state, io_wait)',
      depth: '0',
      // Move sleeping and idle slices to the back layer, others on top
      layer: "CASE WHEN state IN ('S', 'I') THEN 0 ELSE 1 END",
    },
    src: 'thread_state',
    filter: {
      col: 'utid',
      eq: utid,
    },
  });
}

export function registerThreadStateTrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(THREAD_STATE_TRACK_RENDERER.id) !== undefined
  ) {
    return;
  }

  const hoveredSliceIdByTrack = new Map<string, number>();

  trace.tracks.registerTrackRenderer(
    SliceTrack.defineComponent({
      id: THREAD_STATE_TRACK_RENDERER.id,
      schema: THREAD_STATE_TRACK_PARAMS_SCHEMA,
      trace,
      rootTableName: 'thread_state',
      description: () =>
        m('', [
          `Shows the scheduling state of the thread over time, e.g. Running, Runnable, Sleeping.`,
          m('br'),
          m(
            Anchor,
            {
              href: 'https://perfetto.dev/docs/data-sources/cpu-scheduling',
              target: '_blank',
              icon: Icons.ExternalLink,
            },
            'Documentation',
          ),
        ]),
      dataset: (params) => buildThreadStateDataset(params.utid),
      // Make thread slice tracks a little shorter in height.
      sliceLayout: {
        sliceHeight: 12,
        titleSizePx: 10,
      },
      // The following set of callbacks work around base slice_track's behaviour
      // of globally highlighting all slices with the same title. Highlighting
      // all "running" or "sleeping" slices across all visible thread tracks is
      // both visually noisy, and distracts from the actual slice being hovered.
      onSliceOver: ({slice}, _params, trackKey) => {
        hoveredSliceIdByTrack.set(trackKey, slice.id);
      },
      onSliceOut: (_args, _params, trackKey) => {
        hoveredSliceIdByTrack.delete(trackKey);
      },
      onUpdatedSlices: (slices, _params, trackKey) => {
        const hoveredSliceId = hoveredSliceIdByTrack.get(trackKey);
        return slices.map((s) =>
          s.id === hoveredSliceId ? ColorVariant.VARIANT : ColorVariant.BASE,
        );
      },
      onDispose: (trackKey) => {
        hoveredSliceIdByTrack.delete(trackKey);
      },
      sliceName: (row) => row.state || '[Unknown]',
      colorizer: (row): ColorScheme => {
        const colorForState = colorForThreadState(row.state || '[Unknown]');
        if (row.state.includes('Sleeping') || row.state.includes('Idle')) {
          // For sleeping/idle slices, return a transparent color scheme with
          // transparent text + a subtle gray variant displayed when hovering the
          // slice.
          return COLOR_SCHEME_SLEEPING_IDLE;
        }
        return colorForState;
      },
    }),
  );

  trace.selection.registerTrackEventDetailsPanel({
    id: 'dev.perfetto.ThreadStateDetails',
    name: 'Thread State',
    priority: 10,
    create(sel, node) {
      if (node.getRendererParams(THREAD_STATE_TRACK_RENDERER) === undefined) {
        return undefined;
      }
      return new ThreadStateDetailsPanel(trace, sel.eventId);
    },
  });
}

const COLOR_TRANSPARENT = new HSLColor([0, 0, 0], 0.0);
const COLOR_SCHEME_SLEEPING_IDLE: ColorScheme = {
  base: COLOR_TRANSPARENT,
  variant: new HSLColor([0, 0, 50], 0.2),
  disabled: COLOR_TRANSPARENT,
  textBase: COLOR_TRANSPARENT,
  textVariant: COLOR_TRANSPARENT,
  textDisabled: COLOR_TRANSPARENT,
};
