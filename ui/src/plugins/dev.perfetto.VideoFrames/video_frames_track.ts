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
import {materialColorScheme} from '../../components/colorizer';
import {SliceTrack} from '../../components/tracks/slice_track';
import type {Trace} from '../../public/trace';
import {defineTrackRendererId} from '../../public/track';
import {SourceDataset} from '../../trace_processor/dataset';
import {LONG, NUM, STR} from '../../trace_processor/query_result';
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

  // Singleton player + panel + hover decoder per trackKey so Mithril patches
  // in place instead of remounting the canvas on every selection (a remount
  // would detach the canvas and stop playback, and flicker).
  const stateByTrackKey = new Map<
    string,
    {
      readonly displayId: number;
      readonly player: VideoFramePlayer;
      readonly panel: VideoFrameDetailsPanel;
      readonly imageSlot: AsyncMemo<string | undefined>;
    }
  >();

  const getOrCreateState = (trackKey: string, displayId: number) => {
    let entry = stateByTrackKey.get(trackKey);
    if (entry === undefined || entry.displayId !== displayId) {
      const player = new VideoFramePlayer(trace, trackKey, displayId);
      const panel = new VideoFrameDetailsPanel(player);
      const imageSlot = new AsyncMemo<string | undefined>();
      entry = {displayId, player, panel, imageSlot};
      stateByTrackKey.set(trackKey, entry);
    }
    return entry;
  };

  trace.tracks.registerTrackRenderer(
    SliceTrack.defineComponent({
      id: VIDEO_FRAMES_TRACK_RENDERER.id,
      schema: VIDEO_FRAMES_TRACK_PARAMS_SCHEMA,
      trace,
      rootTableName: '__intrinsic_video_frames',
      dataset: (params) =>
        new SourceDataset({
          schema: {id: NUM, ts: LONG, dur: LONG, name: STR, depth: NUM},
          src: buildVideoFramesSql(params.displayId),
        }),
      colorizer: (row) => materialColorScheme(row.name),
      tooltip: (data, params, trackKey) => {
        const {player, imageSlot} = getOrCreateState(
          trackKey,
          params.displayId,
        );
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
      onDispose: (trackKey) => {
        stateByTrackKey.delete(trackKey);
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
