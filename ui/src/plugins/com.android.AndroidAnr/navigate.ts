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

import {type time, Time} from '../../base/time';
import type {Trace} from '../../public/trace';
import {TP_SLICE_FACET} from '../../public/track';

// Finds the track key of a main thread track by its track ID, searching
// through the workspace's track facets.
export function findMainThreadTrackUri(
  trace: Trace,
  mainThreadTrackId: number,
): string | undefined {
  const node = trace.currentWorkspace.flatTracks.find((track) => {
    const sliceFacet = track.getFacet(TP_SLICE_FACET);
    return sliceFacet?.trackIds.includes(mainThreadTrackId) ?? false;
  });
  return node?.key;
}

// Scrolls to a track at a specific time region and selects the area on
// the given tracks.
export function scrollToTrackAndSelect(
  trace: Trace,
  trackToScroll: string,
  tracksToSelect: string[],
  startTime: time,
  dur: bigint,
): void {
  const endTime = Time.fromRaw(startTime + dur);

  trace.scrollTo({
    track: {
      uri: trackToScroll,
      expandGroup: true,
    },
    time:
      dur > 0n
        ? {
            start: startTime,
            end: endTime,
            behavior: {viewPercentage: 0.8},
          }
        : {
            start: startTime,
            behavior: 'focus',
          },
  });

  trace.selection.selectArea(
    {
      start: startTime,
      end: endTime,
      trackUris: tracksToSelect,
    },
    {
      switchToCurrentSelectionTab: true,
    },
  );
}
