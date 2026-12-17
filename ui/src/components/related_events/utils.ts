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

import type {Trace} from '../../public/trace';
import {TP_SLICE_FACET} from '../../public/track';
import {NUM} from '../../trace_processor/query_result';

export function getTrackUriForTrackId(trace: Trace, trackId: number): string {
  const node = trace.currentWorkspace.flatTracks.find((n) =>
    n.getFacet(TP_SLICE_FACET)?.trackIds.includes(trackId),
  );
  return node?.key ?? `/slice_${trackId}`;
}

interface DepthTarget {
  id: number;
  trackUri: string;
  depth: number;
}

// Enriches a list of targets with their depth within their respective tracks.
export async function enrichDepths(
  trace: Trace,
  targets: ReadonlyArray<DepthTarget>,
): Promise<void> {
  const eventIds = new Set<number>();
  const nodeMap = new Map<number, DepthTarget[]>();

  for (const target of targets) {
    if (target.trackUri) {
      eventIds.add(target.id);
      if (!nodeMap.has(target.id)) nodeMap.set(target.id, []);
      nodeMap.get(target.id)!.push(target);
    }
  }

  if (eventIds.size === 0) return;

  const idsArray = Array.from(eventIds);
  const sql = `SELECT id, depth FROM slice WHERE id IN (${idsArray.join(',')})`;

  try {
    const result = await trace.engine.query(sql);
    const it = result.iter({id: NUM, depth: NUM});
    while (it.valid()) {
      const nodes = nodeMap.get(it.id);
      if (nodes) {
        nodes.forEach((n) => (n.depth = Number(it.depth)));
      }
      it.next();
    }
  } catch (e) {
    console.error(`Error fetching depths:`, e);
  }
}

export class TrackPinningManager {
  // Tracks that were pinned by this manager. We only unpin tracks that are in this set
  // to avoid overriding manual pins or pins by other plugins.
  private managedPinnedTrackUris = new Set<string>();

  constructor(private readonly trace: Trace) {}

  pinTracks(uris: ReadonlyArray<string>) {
    uris.forEach((uri) => {
      const trackNode = this.trace.currentWorkspace.getTrackByKey(uri);
      if (trackNode) {
        if (!trackNode.isPinned) {
          trackNode.pin();
          this.managedPinnedTrackUris.add(uri);
        }
      }
    });
  }

  unpinTracks(uris: ReadonlyArray<string>) {
    uris.forEach((uri) => {
      if (this.managedPinnedTrackUris.has(uri)) {
        const trackNode = this.trace.currentWorkspace.getTrackByKey(uri);
        if (trackNode && trackNode.isPinned) {
          trackNode.unpin();
        }
        this.managedPinnedTrackUris.delete(uri);
      }
    });
  }

  isTrackPinned(uri: string): boolean {
    const trackNode = this.trace.currentWorkspace.getTrackByKey(uri);
    const isTimelinePinned = trackNode?.isPinned ?? false;

    // If the track was unpinned manually on the timeline, forget that we managed it.
    // This prevents accidentally unpinning it later if the user pins it again manually.
    if (!isTimelinePinned && this.managedPinnedTrackUris.has(uri)) {
      this.managedPinnedTrackUris.delete(uri);
    }

    return isTimelinePinned;
  }

  getPinnedUris(): ReadonlySet<string> {
    const uris = new Set<string>();
    this.trace.currentWorkspace.flatTracks.forEach((t) => {
      if (t.hasContent && t.isPinned) {
        uris.add(t.key);
      }
    });
    return uris;
  }
}
