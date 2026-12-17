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
import {HSLColor} from '../../base/color';
import type {ColorScheme} from '../../base/color_scheme';
import {getColorForSlice, makeColorScheme} from '../../components/colorizer';
import {SliceTrack} from '../../components/tracks/slice_track';
import type {Trace} from '../../public/trace';
import {defineTrackRendererId} from '../../public/track';
import {SourceDataset} from '../../trace_processor/dataset';
import {LONG, NUM, STR} from '../../trace_processor/query_result';
import {JANK_COLOR} from './jank_colors';
import {ScrollTimelineV4DetailsPanel} from './scroll_timeline_v4_details_panel';
import {ScrollFrameClassification} from './scroll_timeline_v4_model';
import {SCROLL_TIMELINE_V4_TRACK} from './tracks';

const INDIGO = makeColorScheme(new HSLColor([231, 48, 48]));
const GOLD = makeColorScheme(new HSLColor([48, 95, 55]));
const TANGERINE = makeColorScheme(new HSLColor([32, 100, 50]));
const DARK_GREEN = makeColorScheme(new HSLColor([120, 44, 34]));
const TEAL = makeColorScheme(new HSLColor([187, 90, 42]));

export const SCROLL_TIMELINE_V4_TRACK_PARAMS_SCHEMA = z.object({});

export type ScrollTimelineV4TrackParams = z.infer<
  typeof SCROLL_TIMELINE_V4_TRACK_PARAMS_SCHEMA
>;

export const SCROLL_TIMELINE_V4_TRACK_RENDERER = defineTrackRendererId(
  'org.chromium.ChromeScrollJank.ScrollTimelineV4Track',
  SCROLL_TIMELINE_V4_TRACK_PARAMS_SCHEMA,
);

function toColorScheme(
  classification: ScrollFrameClassification,
): ColorScheme | undefined {
  switch (classification) {
    case ScrollFrameClassification.DEFAULT:
      return INDIGO;
    case ScrollFrameClassification.JANKY:
      return JANK_COLOR;
    case ScrollFrameClassification.NON_DAMAGING:
      return GOLD;
    case ScrollFrameClassification.SYNTHETIC:
      return TANGERINE;
    case ScrollFrameClassification.FIRST_FRAME_IN_SCROLL:
      return DARK_GREEN;
    case ScrollFrameClassification.INERTIAL:
      return TEAL;
    case ScrollFrameClassification.DESCENDANT_SLICE:
      return undefined;
  }
}

export function registerScrollTimelineV4TrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(SCROLL_TIMELINE_V4_TRACK_RENDERER.id) !==
    undefined
  ) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    SliceTrack.defineComponent({
      id: SCROLL_TIMELINE_V4_TRACK_RENDERER.id,
      schema: SCROLL_TIMELINE_V4_TRACK_PARAMS_SCHEMA,
      trace,
      rootTableName: SCROLL_TIMELINE_V4_TRACK.tableName,
      dataset: () =>
        new SourceDataset({
          src: SCROLL_TIMELINE_V4_TRACK.tableName,
          schema: {
            id: NUM,
            ts: LONG,
            dur: LONG,
            depth: NUM,
            name: STR,
            classification: NUM,
          },
        }),
      colorizer: (row) =>
        toColorScheme(row.classification) ?? getColorForSlice(row.name),
    }),
  );

  trace.selection.registerTrackEventDetailsPanel({
    id: 'org.chromium.ChromeScrollJank.ScrollTimelineV4Details',
    name: 'Scroll Timeline v4 Details',
    create(sel, node) {
      if (
        node.getRendererParams(SCROLL_TIMELINE_V4_TRACK_RENDERER) === undefined
      ) {
        return undefined;
      }
      return new ScrollTimelineV4DetailsPanel(trace, sel.eventId);
    },
  });

  trace.selection.registerSqlSelectionResolver({
    sqlTableName: SCROLL_TIMELINE_V4_TRACK.tableName,
    async resolve(ids, nodes) {
      const node = nodes.find(
        (n) =>
          n.getRendererParams(SCROLL_TIMELINE_V4_TRACK_RENDERER) !== undefined,
      );
      if (node === undefined) return [];
      const res = await trace.engine.query(`
        SELECT id
        FROM ${SCROLL_TIMELINE_V4_TRACK.tableName}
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
