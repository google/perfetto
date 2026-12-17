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

import './styles.scss';
import m from 'mithril';
import {z} from 'zod';
import {HSLColor} from '../../base/color';
import {Duration, Time} from '../../base/time';
import {makeColorScheme} from '../../components/colorizer';
import type {ColorScheme} from '../../base/color_scheme';
import {
  LONG,
  NUM,
  NUM_NULL,
  STR,
  STR_NULL,
} from '../../trace_processor/query_result';
import type {Trace} from '../../public/trace';
import {
  defineTrackComponent,
  defineTrackRendererId,
  type TrackComponentInstance,
} from '../../public/track';
import {SourceDataset} from '../../trace_processor/dataset';
import {SliceTrack} from '../../components/tracks/slice_track';
import {ThreadSliceDetailsPanel} from '../../components/details/thread_slice_details_tab';
import {sqlValueToSqliteString} from '../../trace_processor/sql_utils';
import {VideoFrameLinkSection} from './video_frame_link';

// color named and defined based on Material Design color palettes
// 500 colors indicate a timeline slice is not a partial jank (not a jank or
// full jank)
const BLUE_500 = makeColorScheme(new HSLColor('#03A9F4'));
const BLUE_200 = makeColorScheme(new HSLColor('#90CAF9'));
const GREEN_500 = makeColorScheme(new HSLColor('#4CAF50'));
const GREEN_200 = makeColorScheme(new HSLColor('#A5D6A7'));
const YELLOW_500 = makeColorScheme(new HSLColor('#FFEB3B'));
const YELLOW_100 = makeColorScheme(new HSLColor('#FFF9C4'));
const RED_500 = makeColorScheme(new HSLColor('#FF5722'));
const RED_200 = makeColorScheme(new HSLColor('#EF9A9A'));
const LIGHT_GREEN_500 = makeColorScheme(new HSLColor('#C0D588'));
const LIGHT_GREEN_100 = makeColorScheme(new HSLColor('#DCEDC8'));
const PINK_500 = makeColorScheme(new HSLColor('#F515E0'));
const PINK_200 = makeColorScheme(new HSLColor('#F48FB1'));
const WHITE_200 = makeColorScheme(new HSLColor('#F5F5F5'));

const JANK_TYPE_DESCRIPTIONS: Record<string, string> = {
  'App Deadline Missed':
    'The application failed to finish rendering the frame within its deadline.',
  'SurfaceFlinger CPU Deadline Missed':
    'SurfaceFlinger composition work failed to finish within the deadline in HWC composition.',
  'SurfaceFlinger GPU Deadline Missed':
    'SurfaceFlinger composition work failed to finish within the deadline in GPU composition.',
  'SurfaceFlinger Scheduling':
    'The frame was presented at an unexpected time due to reasons within SurfaceFlinger.',
  'Prediction Error':
    'Discrepancy between predicted VSYNC timestamp and actual display hardware presentation timestamp.',
  'Display HAL':
    'The frame was presented at an unexpected time due to reasons within Hardware Composer.',
  'Buffer Stuffing':
    'The frame was presented late as there was a prior frame in the queue that was presented instead.',
  'SurfaceFlinger Stuffing':
    'A SurfaceFlinger composited frame was presented late as there was a prior frame in the HWC queue that was presented instead.',
  'App Resynced Jitter':
    'The application shifted/changed its animation time due to delays in Choreographer execution.',
  'Dropped Frame': 'The frame buffer was not presented on display.',
  'Non Animating':
    'The frame was not presented on time, but it is not causing a perceivable jank as it is not part of an animation (e.g. a cursor blinking).',
  'Display not ON':
    'The frame was presented while the display was not on (off or doze).',
  'ModeChange in progress':
    'The frame was not presented on time due to a display mode change (refresh rate or resolution).',
  'PowerModeChange in progress':
    'The frame was not presented on time due to an active display power state transition.',
  'DequeueBuffer Delay':
    'The frame missed its deadline due to time spent waiting for an available buffer in dequeueBuffer.',
  'Unknown Jank': 'The frame was not presented on time due to unknown reasons.',
};

/**
 * Layer tracks are filtered views of the frames of their process' timeline, so
 * they don't claim ownership of their slices: only the process level tracks
 * set `rootTableName`. As a result, selecting a slice by id (e.g. from a query
 * result) and flows always resolve to the process level timelines, and
 * selecting a slice on a layer track doesn't show its flows.
 */
export function frameTrackRootTableName(
  layerName: string | undefined,
): string | undefined {
  return layerName === undefined ? 'slice' : undefined;
}

export const ACTUAL_FRAMES_TRACK_PARAMS_SCHEMA = z.object({
  upid: z.number(),
  maxDepth: z.number(),
  useExperimentalJank: z.boolean(),
  layerName: z.string().optional(),
});

export type ActualFramesTrackParams = z.infer<
  typeof ACTUAL_FRAMES_TRACK_PARAMS_SCHEMA
>;

export const ACTUAL_FRAMES_TRACK_RENDERER = defineTrackRendererId(
  'dev.perfetto.ActualFramesTrack',
  ACTUAL_FRAMES_TRACK_PARAMS_SCHEMA,
);

export function buildActualFramesDataset(upid: number, layerName?: string) {
  const layerClause =
    layerName === undefined
      ? ''
      : `and layer_name = ${sqlValueToSqliteString(layerName)}`;
  return new SourceDataset({
    src: `
      select * from actual_frame_timeline_slice
      where upid = ${upid} ${layerClause}
    `,
    schema: {
      id: NUM,
      name: STR,
      ts: LONG,
      dur: LONG,
      jank_type: STR,
      jank_tag: STR_NULL,
      jank_tag_experimental: STR_NULL,
      jank_severity_type: STR_NULL,
      arg_set_id: NUM,
      track_id: NUM,
    },
  });
}

export function registerActualFramesTrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(ACTUAL_FRAMES_TRACK_RENDERER.id) !== undefined
  ) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<ActualFramesTrackParams>({
      id: ACTUAL_FRAMES_TRACK_RENDERER.id,
      schema: ACTUAL_FRAMES_TRACK_PARAMS_SCHEMA,
      rootTableName: (params) => frameTrackRootTableName(params.layerName),
      createInstance: ({
        trackKey,
      }): TrackComponentInstance<ActualFramesTrackParams> => {
        let track: ReturnType<typeof createActualFramesTrack> | undefined;

        const getOrCreateTrack = (params: ActualFramesTrackParams) => {
          if (track === undefined) {
            track = createActualFramesTrack(
              trace,
              trackKey,
              params.maxDepth,
              params.upid,
              params.useExperimentalJank,
              params.layerName,
            );
          }
          return track;
        };

        return {
          render(ctx, params) {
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
            track?.[Symbol.dispose]();
          },
        };
      },
      async resolveEventBounds(eventId, params) {
        const layerClause =
          params.layerName === undefined
            ? ''
            : `and layer_name = ${sqlValueToSqliteString(params.layerName)}`;
        const res = await trace.engine.query(`
          SELECT ts, dur
          FROM actual_frame_timeline_slice
          WHERE id = ${eventId} AND upid = ${params.upid} ${layerClause}
        `);
        const row = res.maybeFirstRow({ts: LONG, dur: LONG});
        if (row === undefined) return undefined;
        return {
          ts: Time.fromRaw(row.ts),
          dur: Duration.fromRaw(row.dur),
        };
      },
      async findAdjacentEvent(eventId, direction, params) {
        const layerClause =
          params.layerName === undefined
            ? ''
            : `and layer_name = ${sqlValueToSqliteString(params.layerName)}`;
        const windowFunc = direction === 'next' ? 'LEAD' : 'LAG';
        const res = await trace.engine.query(`
          WITH cte AS (
            SELECT
              id,
              ${windowFunc}(id) OVER (ORDER BY ts, id) AS adjacentId
            FROM actual_frame_timeline_slice
            WHERE upid = ${params.upid} ${layerClause}
          )
          SELECT adjacentId FROM cte WHERE id = ${eventId}
        `);
        const adjacentId = res.maybeFirstRow({
          adjacentId: NUM_NULL,
        })?.adjacentId;
        return adjacentId ?? undefined;
      },
      detailsPanel() {
        return new ThreadSliceDetailsPanel(trace, {
          topSections: [new VideoFrameLinkSection(trace)],
        });
      },
    }),
  );
}

/**
 * Creates a track renderer for Actual Frame Timeline slices.
 *
 * The process is selected in the dataset's source query rather than with a
 * dataset filter on upid: dataset filters are used to map events back to their
 * track, and the expected and actual timelines of a process would both claim
 * the same upid.
 *
 * @param trace - The trace context.
 * @param uri - Unique URI for the track.
 * @param maxDepth - Initial best guess of the depth of the track, used to
 * avoid pop-in while the track loads. Replaced by the actual depth once known.
 * @param upid - The process whose frames to show.
 * @param useExperimentalJankForClassification - Whether to use experimental
 * jank classification tags to color and classify slices instead of standard tags.
 * @param layerName - If set, only show the frames of this layer of the process.
 */
export function createActualFramesTrack(
  trace: Trace,
  uri: string,
  maxDepth: number,
  upid: number,
  useExperimentalJankForClassification: boolean,
  layerName?: string,
) {
  const layerClause =
    layerName === undefined
      ? ''
      : `and layer_name = ${sqlValueToSqliteString(layerName)}`;
  return SliceTrack.create({
    trace,
    uri,
    dataset: new SourceDataset({
      src: `
        select * from actual_frame_timeline_slice
        where upid = ${upid} ${layerClause}
      `,
      schema: {
        id: NUM,
        name: STR,
        ts: LONG,
        dur: LONG,
        jank_type: STR,
        jank_tag: STR_NULL,
        jank_tag_experimental: STR_NULL,
        jank_severity_type: STR_NULL,
        arg_set_id: NUM,
        track_id: NUM,
      },
    }),
    tooltip: (slice) => {
      const row = slice.row;
      const tag = useExperimentalJankForClassification
        ? row.jank_tag_experimental
        : row.jank_tag;
      const jankType = row.jank_type;

      if (tag && tag !== 'No Jank' && tag !== 'None') {
        const elements: m.Vnode[] = [];
        elements.push(
          m('div', {class: 'pf-actual-frames-tooltip__header'}, tag),
        );

        if (jankType && jankType !== 'None' && jankType !== 'Unspecified') {
          const reasons = jankType
            .split(',')
            .map((r) => r.trim())
            .filter(Boolean);
          for (const reason of reasons) {
            const desc = JANK_TYPE_DESCRIPTIONS[reason];
            elements.push(
              m('div', {class: 'pf-actual-frames-tooltip__reason'}, [
                m(
                  'span',
                  {class: 'pf-actual-frames-tooltip__reason-name'},
                  `${reason}: `,
                ),
                m('span', desc || 'Rendering performance delay.'),
              ]),
            );
          }
        }

        return elements;
      }
      return undefined;
    },
    colorizer: (row) => {
      return getColorSchemeForJank(
        useExperimentalJankForClassification
          ? row.jank_tag_experimental
          : row.jank_tag,
        row.jank_severity_type,
      );
    },
    initialMaxDepth: maxDepth,
    rootTableName: frameTrackRootTableName(layerName),
    // Link, above the standard details, to the captured display-video frame
    // this composite produced (self-hides when the trace has no video frames).
    detailsPanel: () =>
      new ThreadSliceDetailsPanel(trace, {
        topSections: [new VideoFrameLinkSection(trace)],
      }),
  });
}

function getColorSchemeForJank(
  jankTag: string | null,
  jankSeverityType: string | null,
): ColorScheme {
  if (jankSeverityType === 'Partial') {
    switch (jankTag) {
      case 'Self Jank':
        return RED_200;
      case 'Other Jank':
        return YELLOW_100;
      case 'Dropped Frame':
        return BLUE_200;
      case 'Buffer Stuffing':
      case 'SurfaceFlinger Stuffing':
        return LIGHT_GREEN_100;
      case 'No Jank': // should not happen
        return GREEN_200;
      case 'Non-perceivable Jank':
        return WHITE_200;
      default:
        return PINK_200;
    }
  } else {
    switch (jankTag) {
      case 'Self Jank':
        return RED_500;
      case 'Other Jank':
        return YELLOW_500;
      case 'Dropped Frame':
        return BLUE_500;
      case 'Buffer Stuffing':
      case 'SurfaceFlinger Stuffing':
        return LIGHT_GREEN_500;
      case 'No Jank':
        return GREEN_500;
      case 'Non-perceivable Jank':
        return WHITE_200;
      default:
        return PINK_500;
    }
  }
}
