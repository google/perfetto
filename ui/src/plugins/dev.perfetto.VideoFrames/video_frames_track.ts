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

import './video_frames.scss';
import m from 'mithril';
import {z} from 'zod';
import {AsyncMemo} from '../../base/async_memo';
import {Time} from '../../base/time';
import {materialColorScheme} from '../../components/colorizer';
import {SliceTrack} from '../../components/tracks/slice_track';
import type {Trace} from '../../public/trace';
import {
  defineTrackComponent,
  defineTrackRendererId,
  type TrackComponentInstance,
} from '../../public/track';
import {SourceDataset} from '../../trace_processor/dataset';
import {LONG, NUM, NUM_NULL, STR} from '../../trace_processor/query_result';
import {VideoFrameDetailsPanel} from './video_frame_details_panel';
import {VideoFramePlayer} from './video_frame_player';

export const VIDEO_FRAMES_TRACK_PARAMS_SCHEMA = z.object({
  displayId: z.number(),
});

export type VideoFramesTrackParams = z.infer<
  typeof VIDEO_FRAMES_TRACK_PARAMS_SCHEMA
>;

export const VIDEO_FRAMES_TRACK_RENDERER = defineTrackRendererId(
  'dev.perfetto.VideoFramesTrack',
  VIDEO_FRAMES_TRACK_PARAMS_SCHEMA,
);

function buildVideoFramesSql(displayId: number): string {
  // dur spans each frame to the next (last frame: 0). is_config rows are
  // decoder setup, not displayable, so excluded. Frames before the first key
  // frame can't be decoded (no key frame to seed the decoder, e.g. a ring
  // buffer whose GOP start was overwritten), so start the track at the first
  // key frame.
  return `
    SELECT
      id,
      ts,
      COALESCE(LEAD(ts) OVER (ORDER BY ts) - ts, 0) AS dur,
      0 AS depth,
      -- When the frame is aligned to a SurfaceFlinger composite, name it by
      -- that vsync id; otherwise fall back to the frame number.
      CASE
        WHEN frame_timeline_vsync_id IS NOT NULL
          THEN 'vsync ' || frame_timeline_vsync_id
        ELSE 'Frame ' || frame_number
      END AS name
    FROM __intrinsic_video_frames
    WHERE display_id = ${displayId}
      AND COALESCE(is_config, 0) = 0
      AND ts >= (
        SELECT MIN(ts) FROM __intrinsic_video_frames
        WHERE display_id = ${displayId} AND is_key_frame = 1
      )
  `;
}

export function registerVideoFramesTrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(VIDEO_FRAMES_TRACK_RENDERER.id) !== undefined
  ) {
    return;
  }

  // Singleton player + panel per trackKey so Mithril patches in place instead
  // of remounting the canvas on every selection (a remount would detach the
  // canvas and stop playback, and flicker).
  const stateByTrackKey = new Map<
    string,
    {
      readonly displayId: number;
      readonly player: VideoFramePlayer;
      readonly panel: VideoFrameDetailsPanel;
    }
  >();

  const getOrCreateState = (trackKey: string, displayId: number) => {
    let entry = stateByTrackKey.get(trackKey);
    if (entry === undefined || entry.displayId !== displayId) {
      const player = new VideoFramePlayer(trace, trackKey, displayId);
      const panel = new VideoFrameDetailsPanel(player);
      entry = {displayId, player, panel};
      stateByTrackKey.set(trackKey, entry);
    }
    return entry;
  };

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<VideoFramesTrackParams>({
      id: VIDEO_FRAMES_TRACK_RENDERER.id,
      schema: VIDEO_FRAMES_TRACK_PARAMS_SCHEMA,
      rootTableName: '__intrinsic_video_frames',
      createInstance: (
        {trackKey},
        initialParams,
      ): TrackComponentInstance<VideoFramesTrackParams> => {
        const createTrack = (displayId: number) => {
          const {player, panel} = getOrCreateState(trackKey, displayId);
          return createVideoFramesTrack(
            trace,
            trackKey,
            displayId,
            player,
            panel,
          );
        };

        let lastDisplayId = initialParams.displayId;
        let sliceTrack = createTrack(initialParams.displayId);

        const ensureTrack = (params: VideoFramesTrackParams) => {
          if (lastDisplayId !== params.displayId) {
            sliceTrack[Symbol.dispose]();
            lastDisplayId = params.displayId;
            sliceTrack = createTrack(params.displayId);
          }
          return sliceTrack;
        };

        return {
          render(ctx, params) {
            return ensureTrack(params).render(ctx);
          },
          getHeight(params) {
            return ensureTrack(params).getHeight();
          },
          getSliceVerticalBounds(depth, params) {
            return ensureTrack(params).getSliceVerticalBounds(depth);
          },
          getTrackShellButtons(params) {
            return ensureTrack(params).getTrackShellButtons();
          },
          onMouseMove(event, params) {
            ensureTrack(params).onMouseMove(event);
          },
          onMouseClick(event, params) {
            return ensureTrack(params).onMouseClick(event);
          },
          onMouseDoubleClick(event, params) {
            return ensureTrack(params).onMouseDoubleClick(event);
          },
          onMouseOut(params) {
            ensureTrack(params).onMouseOut();
          },
          renderTooltip(params) {
            return ensureTrack(params).renderTooltip();
          },
          getSnapPoint(targetTime, thresholdPx, timescale, params) {
            return ensureTrack(params).getSnapPoint(
              targetTime,
              thresholdPx,
              timescale,
            );
          },
          [Symbol.dispose]() {
            sliceTrack[Symbol.dispose]();
            stateByTrackKey.delete(trackKey);
          },
        };
      },
      async resolveEventBounds(eventId, params) {
        const res = await trace.engine.query(`
          SELECT ts, dur
          FROM (${buildVideoFramesSql(params.displayId)})
          WHERE id = ${eventId}
        `);
        const row = res.maybeFirstRow({ts: LONG, dur: LONG});
        if (row === undefined) return undefined;
        return {ts: Time.fromRaw(row.ts), dur: row.dur};
      },
      async findAdjacentEvent(eventId, direction, params) {
        const windowFunc = direction === 'next' ? 'LEAD' : 'LAG';
        const res = await trace.engine.query(`
          WITH cte AS (
            SELECT
              id,
              ${windowFunc}(id) OVER (ORDER BY ts, id) AS adjacentId
            FROM (${buildVideoFramesSql(params.displayId)})
          )
          SELECT adjacentId FROM cte WHERE id = ${eventId}
        `);
        return (
          res.maybeFirstRow({adjacentId: NUM_NULL})?.adjacentId ?? undefined
        );
      },
    }),
  );

  trace.selection.registerTrackEventDetailsPanel({
    id: 'dev.perfetto.VideoFramesDetails',
    name: 'Video Frame',
    priority: 10,
    create(sel, node) {
      const params = node.getRendererParams(VIDEO_FRAMES_TRACK_RENDERER);
      if (params === undefined) return undefined;
      return getOrCreateState(sel.trackUri, params.displayId).panel;
    },
  });
}

export function createVideoFramesTrack(
  trace: Trace,
  uri: string,
  displayId: number,
  player: VideoFramePlayer,
  existingPanel?: VideoFrameDetailsPanel,
) {
  const src = buildVideoFramesSql(displayId);

  // QuerySlot caches the decoded hover image per frame id.
  const imageSlot = new AsyncMemo<string | undefined>();

  // Singleton panel so mithril patches in place instead of remounting the
  // canvas on every selection (a remount would detach the canvas and stop
  // playback, and flicker).
  const panel = existingPanel ?? new VideoFrameDetailsPanel(player);

  return SliceTrack.create({
    trace,
    uri,
    rootTableName: '__intrinsic_video_frames',
    dataset: new SourceDataset({
      schema: {id: NUM, ts: LONG, dur: LONG, name: STR, depth: NUM},
      src,
    }),
    detailsPanel: () => panel,
    colorizer: (row) => materialColorScheme(row.name),
    tooltip: (data) => {
      const image = imageSlot.use({
        key: {id: data.id},
        // Keep the previous frame on screen while the next decodes, so
        // sweeping the cursor doesn't blink back to 'Loading...'.
        retainOn: ['id'],
        compute: () => player.decodeFrameImage(data.id),
      });
      if (image.data) {
        return [m('img.pf-video-frame-tooltip__img', {src: image.data})];
      }
      return 'Loading...';
    },
  });
}
