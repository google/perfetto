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

import {sqliteString} from '../../base/string_utils';
import type {Trace} from '../../public/trace';
import {TP_SLICE_FACET} from '../../public/track';
import {TrackNode} from '../../public/workspace';
import {NUM} from '../../trace_processor/query_result';
import {
  registerVisualizedArgsTrackRenderer,
  VISUALIZED_ARGS_TRACK_RENDERER,
} from './visualized_args_track';

export async function addVisualizedArgTracks(trace: Trace, argName: string) {
  registerVisualizedArgsTrackRenderer(trace);

  const result = await trace.engine.query(`
    select distinct track_id as trackId
    from slice
    where arg_set_id in (select arg_set_id from args where key = ${sqliteString(argName)})
  `);

  const it = result.iter({trackId: NUM});
  for (; it.valid(); it.next()) {
    const trackId = it.trackId;

    // Find the thread slice track that corresponds with this trackId and insert
    // this track before it.
    const threadSliceTrack = trace.currentWorkspace.flatTracks.find(
      (trackNode) =>
        trackNode.getFacet(TP_SLICE_FACET)?.trackIds.includes(trackId) === true,
    );

    const parentGroup = threadSliceTrack?.parent;
    if (parentGroup) {
      const newTrack = new TrackNode({
        name: argName,
        chips: ['arg'],
        renderer: VISUALIZED_ARGS_TRACK_RENDERER.bind({trackId, argName}),
      });
      parentGroup.addChildBefore(newTrack, threadSliceTrack);
    }
  }
}
