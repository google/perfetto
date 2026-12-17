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

import {NUM} from '../../trace_processor/query_result';
import type {Trace} from '../../public/trace';
import type {PerfettoPlugin} from '../../public/plugin';
import {PROCESS_FACET, THREAD_FACET} from '../../public/track';
import type {TrackNode} from '../../public/workspace';
import FramesPlugin from '../dev.perfetto.Frames';
import {ACTUAL_FRAMES_TRACK_RENDERER} from '../dev.perfetto.Frames/actual_frames_track';
import {EXPECTED_FRAMES_TRACK_RENDERER} from '../dev.perfetto.Frames/expected_frames_track';

function isProcessFrameTimeline(track: TrackNode, upid: number): boolean {
  const actual = track.getRendererParams(ACTUAL_FRAMES_TRACK_RENDERER);
  if (
    actual !== undefined &&
    actual.upid === upid &&
    actual.layerName === undefined
  ) {
    return true;
  }
  const expected = track.getRendererParams(EXPECTED_FRAMES_TRACK_RENDERER);
  return (
    expected !== undefined &&
    expected.upid === upid &&
    expected.layerName === undefined
  );
}

// List of tracks to pin, in addition to the frame timelines
const TRACKS_TO_PIN: string[] = [
  'ndroid.systemui',
  'IKeyguardService',
  'Transition:',
  'L<',
  'UI Events',
];
const SYSTEM_UI_PROCESS: string = 'com.android.systemui';

// Plugin that pins the tracks relevant to System UI
export default class implements PerfettoPlugin {
  static readonly id = 'com.android.PinSysUITracks';
  static readonly dependencies = [FramesPlugin];
  async onTraceLoad(ctx: Trace): Promise<void> {
    // Find the upid for the sysui process
    const result = await ctx.engine.query(`
      INCLUDE PERFETTO MODULE android.process_metadata;
      select
        _process_available_info_summary.upid
      from _process_available_info_summary
      join process using(upid)
      where process.name = 'com.android.systemui';
    `);
    if (result.numRows() === 0) {
      return;
    }
    const sysuiUpid = result.firstRow({
      upid: NUM,
    }).upid;

    ctx.commands.registerCommand({
      id: 'com.android.PinSysUITracks',
      name: 'Pin: System UI Related Tracks',
      callback: () => {
        ctx.currentWorkspace.flatTracks.forEach((track) => {
          // Ensure we only grab tracks that are in the SysUI process group
          const trackUpid =
            track.getFacet(PROCESS_FACET)?.upid ??
            track.getFacet(THREAD_FACET)?.upid;
          if (trackUpid !== sysuiUpid) return;
          if (
            !isProcessFrameTimeline(track, sysuiUpid) &&
            !TRACKS_TO_PIN.some((trackName) => track.name.startsWith(trackName))
          ) {
            return;
          }
          track.pin();
        });

        // expand the sysui process tracks group
        ctx.currentWorkspace.flatTracks.forEach((track) => {
          if (track.hasChildren && track.name.startsWith(SYSTEM_UI_PROCESS)) {
            track.expand();
          }
        });
      },
    });
  }
}
