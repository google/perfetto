// Copyright (C) 2025 The Android Open Source Project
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
import {clamp} from '../../base/math_utils';
import {Duration, type duration, type time} from '../../base/time';
import {makeColorScheme} from '../../components/colorizer';
import {SliceTrack} from '../../components/tracks/slice_track';
import {DurationWidget} from '../../components/widgets/duration';
import {Timestamp} from '../../components/widgets/timestamp';
import type {TrackEventDetailsPanel} from '../../public/details_panel';
import type {Trace} from '../../public/trace';
import {defineTrackRendererId} from '../../public/track';
import {SourceDataset} from '../../trace_processor/dataset';
import {LONG, NUM, STR} from '../../trace_processor/query_result';
import {Section} from '../../widgets/section';
import {Tree, TreeNode} from '../../widgets/tree';

export const FLAT_COLORED_DURATION_TRACK_PARAMS_SCHEMA = z.object({
  sqlSrc: z.string(),
});

export type FlatColoredDurationTrackParams = z.infer<
  typeof FLAT_COLORED_DURATION_TRACK_PARAMS_SCHEMA
>;

export const FLAT_COLORED_DURATION_TRACK_RENDERER = defineTrackRendererId(
  'org.chromium.ChromeScrollJank.FlatColoredDurationTrack',
  FLAT_COLORED_DURATION_TRACK_PARAMS_SCHEMA,
);

function buildSql(sqlSrc: string): string {
  return `
    SELECT
      id,
      ts,
      dur,
      printf('%.3fms', dur / 1e6) AS name,
      0 as depth
    FROM (${sqlSrc})
  `;
}

function createDurationDetailsPanel(
  trace: Trace,
  id: number,
  ts: time,
  dur: duration,
): TrackEventDetailsPanel {
  return {
    render() {
      return m(
        Section,
        {title: 'Details'},
        m(
          Tree,
          m(TreeNode, {
            left: 'ID',
            right: id,
          }),
          m(TreeNode, {
            left: 'Timestamp',
            right: m(Timestamp, {trace, ts}),
          }),
          m(TreeNode, {
            left: 'Duration',
            right: m(DurationWidget, {trace, dur}),
          }),
          // TODO: Consider adding a link to the original event.
        ),
      );
    },
  };
}

/*
  This is a custom track which displays the intervals between uniform events
  and colors the durations based on the duration of the interval, focusing
  on the [4ms, 32ms] range.
*/
export function registerFlatColoredDurationTrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(FLAT_COLORED_DURATION_TRACK_RENDERER.id) !==
    undefined
  ) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    SliceTrack.defineComponent({
      id: FLAT_COLORED_DURATION_TRACK_RENDERER.id,
      schema: FLAT_COLORED_DURATION_TRACK_PARAMS_SCHEMA,
      trace,
      dataset: (params) =>
        new SourceDataset({
          schema: {
            id: NUM,
            ts: LONG,
            dur: LONG,
            name: STR,
            depth: NUM,
          },
          src: buildSql(params.sqlSrc),
        }),
      colorizer: (row) => {
        // Use the log2 of the duration in ms as the value, as we want to
        // focus on differentiating between 4ms, 8ms, 16ms and 32ms values.
        const rawValue = Math.log2(Math.max(Number(row.dur) / 1e6, 1));
        // Normalise this to [0, 5] range.
        const value = clamp(rawValue, 1, 6) - 1;
        // 60 offset in hue forces the colors to be visually distinct.
        return makeColorScheme(new HSLColor([60 * value, 80, 70]));
      },
    }),
  );

  trace.selection.registerTrackEventDetailsPanel({
    id: 'org.chromium.ChromeScrollJank.FlatColoredDurationDetails',
    name: 'Duration Details',
    create(sel, node) {
      if (
        node.getRendererParams(FLAT_COLORED_DURATION_TRACK_RENDERER) ===
        undefined
      ) {
        return undefined;
      }
      return createDurationDetailsPanel(
        trace,
        sel.eventId,
        sel.ts,
        sel.dur ?? Duration.ZERO,
      );
    },
  });
}
