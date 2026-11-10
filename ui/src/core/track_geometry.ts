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

import type {VerticalBounds} from '../base/geom';
import {
  type RowLayout,
  rowHeightFromLayout,
  rowTopFromLayout,
} from '../base/renderer';
import {Duration, Time, type duration, type time} from '../base/time';
import type {TimeScale} from '../base/time_scale';
import type {SnapPoint} from '../public/track';
import type {
  MarkerGeometry,
  SliceGeometry,
  StepAreaGeometry,
  TrackGeometry,
} from '../public/track_entity';

export interface GeometryHitResult {
  readonly eventId: number;
  readonly ts: time;
  readonly dur?: duration;
  readonly verticalBounds: VerticalBounds;
}

function verticalBoundsFromRow(
  rowLayout: RowLayout,
  depth: number,
): VerticalBounds {
  const top = rowTopFromLayout(rowLayout, depth);
  const height = rowHeightFromLayout(rowLayout, depth);
  return {top, bottom: top + height};
}

/**
 * Look up the vertical bounds (top & bottom in track-local CSS pixels) of a
 * rendered event or row depth using declarative TrackGeometry.
 *
 * Checks concrete rendered `eventId` positions first (slices, markers, step
 * areas), then falls back to `depth` + `rowLayout` if the event was collapsed
 * into a mipmap bucket or is off-screen horizontally.
 */
export function getVerticalBoundsFromGeometry(
  geometry: TrackGeometry,
  query: {readonly eventId?: number; readonly depth?: number},
): VerticalBounds | undefined {
  const {eventId, depth} = query;

  if (eventId !== undefined && eventId >= 0) {
    for (const prim of geometry.primitives) {
      if (prim.kind === 'slices' || prim.kind === 'markers') {
        for (let i = 0; i < prim.count; i++) {
          if (prim.ids[i] === eventId) {
            const d = prim.depths[i];
            if (d !== undefined) {
              return verticalBoundsFromRow(prim.rowLayout, d);
            }
          }
        }
      } else if (prim.kind === 'step_area' && prim.ids !== undefined) {
        for (let i = 0; i < prim.count; i++) {
          if (prim.ids[i] === eventId) {
            const rawY = prim.ys[i];
            if (rawY !== undefined) {
              const yPx = rawY * prim.yTransform.scale + prim.yTransform.offset;
              return {top: yPx, bottom: yPx};
            }
          }
        }
      }
    }
  }

  if (depth !== undefined) {
    if (geometry.rowLayout !== undefined) {
      return verticalBoundsFromRow(geometry.rowLayout, depth);
    }
    for (const prim of geometry.primitives) {
      if (prim.kind === 'slices' || prim.kind === 'markers') {
        return verticalBoundsFromRow(prim.rowLayout, depth);
      }
    }
  }

  return undefined;
}

/**
 * Hit-tests declarative TrackGeometry at track-local coordinates `(xPx, yPx)`.
 * Markers (instants) are checked in reverse draw order before slices so top
 * layers take priority, matching SliceTrack's visual stacking.
 */
export function hitTestTrackGeometry(
  geometry: TrackGeometry,
  xPx: number,
  yPx: number,
  timescale: TimeScale,
): GeometryHitResult | undefined {
  // Check markers in reverse order first (drawn on top of slices).
  for (let p = geometry.primitives.length - 1; p >= 0; p--) {
    const prim = geometry.primitives[p];
    if (prim === undefined) continue;
    if (prim.kind === 'markers') {
      const hit = hitTestMarkers(prim, xPx, yPx, timescale);
      if (hit !== undefined) return hit;
    }
  }

  for (let p = geometry.primitives.length - 1; p >= 0; p--) {
    const prim = geometry.primitives[p];
    if (prim === undefined) continue;
    if (prim.kind === 'slices') {
      const hit = hitTestSlices(prim, xPx, yPx, timescale);
      if (hit !== undefined) return hit;
    } else if (prim.kind === 'step_area') {
      const hit = hitTestStepArea(prim, xPx, timescale);
      if (hit !== undefined) return hit;
    }
  }

  return undefined;
}

function hitTestMarkers(
  prim: MarkerGeometry,
  xPx: number,
  yPx: number,
  timescale: TimeScale,
): GeometryHitResult | undefined {
  const halfW = prim.markerWidthPx / 2;
  const basePx = timescale.timeToPx(prim.baseTime);
  const pxPerNs = timescale.durationToPx(1n);

  for (let i = 0; i < prim.count; i++) {
    const id = prim.ids[i];
    const xNs = prim.xs[i];
    const depth = prim.depths[i];
    if (
      id === undefined ||
      id < 0 ||
      xNs === undefined ||
      depth === undefined
    ) {
      continue;
    }
    const vb = verticalBoundsFromRow(prim.rowLayout, depth);
    if (yPx < vb.top || yPx > vb.bottom) continue;
    const centerPx = basePx + xNs * pxPerNs;
    if (xPx >= centerPx - halfW && xPx <= centerPx + halfW) {
      const ts = Time.add(prim.baseTime, BigInt(Math.round(xNs)));
      return {eventId: id, ts, dur: Duration.ZERO, verticalBounds: vb};
    }
  }
  return undefined;
}

function hitTestSlices(
  prim: SliceGeometry,
  xPx: number,
  yPx: number,
  timescale: TimeScale,
): GeometryHitResult | undefined {
  const basePx = timescale.timeToPx(prim.baseTime);
  const pxPerNs = timescale.durationToPx(1n);

  for (let i = 0; i < prim.count; i++) {
    const id = prim.ids[i];
    const startNs = prim.starts[i];
    const endNs = prim.ends[i];
    const depth = prim.depths[i];
    const bucketCount = prim.counts?.[i] ?? 1;
    if (
      id === undefined ||
      id < 0 ||
      bucketCount > 1 ||
      startNs === undefined ||
      endNs === undefined ||
      depth === undefined
    ) {
      continue;
    }
    const vb = verticalBoundsFromRow(prim.rowLayout, depth);
    if (yPx < vb.top || yPx > vb.bottom) continue;
    const leftPx = basePx + startNs * pxPerNs;
    const rightPx = Number.isFinite(endNs)
      ? Math.max(leftPx + 1, basePx + endNs * pxPerNs)
      : Number.POSITIVE_INFINITY;
    if (xPx >= leftPx && xPx <= rightPx) {
      const ts = Time.add(prim.baseTime, BigInt(Math.round(startNs)));
      const dur = Number.isFinite(endNs)
        ? Duration.fromRaw(BigInt(Math.max(0, Math.round(endNs - startNs))))
        : Duration.fromRaw(-1n);
      return {eventId: id, ts, dur, verticalBounds: vb};
    }
  }
  return undefined;
}

function hitTestStepArea(
  prim: StepAreaGeometry,
  xPx: number,
  timescale: TimeScale,
): GeometryHitResult | undefined {
  if (prim.ids === undefined) return undefined;
  const basePx = timescale.timeToPx(prim.baseTime);
  const pxPerNs = timescale.durationToPx(1n);

  for (let i = 0; i < prim.count; i++) {
    const id = prim.ids[i];
    const xNs = prim.xs[i];
    const xNextNs = prim.xnext[i];
    const rawY = prim.ys[i];
    if (
      id === undefined ||
      id < 0 ||
      xNs === undefined ||
      xNextNs === undefined ||
      rawY === undefined
    ) {
      continue;
    }
    const leftPx = basePx + xNs * pxPerNs;
    const rightPx = basePx + xNextNs * pxPerNs;
    if (xPx >= leftPx && xPx < rightPx) {
      const ts = Time.add(prim.baseTime, BigInt(Math.round(xNs)));
      const yPx = rawY * prim.yTransform.scale + prim.yTransform.offset;
      return {
        eventId: id,
        ts,
        verticalBounds: {top: yPx, bottom: yPx},
      };
    }
  }
  return undefined;
}

/**
 * Finds the closest snap boundary (slice start/end, marker timestamp, or step
 * transition) within `thresholdPx` inside declarative TrackGeometry.
 */
export function findSnapPointInGeometry(
  geometry: TrackGeometry,
  targetTime: time,
  thresholdPx: number,
  timescale: TimeScale,
): SnapPoint | undefined {
  const targetPx = timescale.timeToPx(targetTime);
  let bestDistPx = thresholdPx;
  let bestTime: time | undefined;

  const considerOffsetNs = (
    baseTime: time,
    offsetNs: number,
    basePx: number,
    pxPerNs: number,
  ) => {
    if (!Number.isFinite(offsetNs)) return;
    const px = basePx + offsetNs * pxPerNs;
    const dist = Math.abs(px - targetPx);
    if (dist <= bestDistPx) {
      bestDistPx = dist;
      bestTime = Time.add(baseTime, BigInt(Math.round(offsetNs)));
    }
  };

  for (const prim of geometry.primitives) {
    const basePx = timescale.timeToPx(prim.baseTime);
    const pxPerNs = timescale.durationToPx(1n);

    if (prim.kind === 'slices') {
      for (let i = 0; i < prim.count; i++) {
        const startNs = prim.starts[i];
        const endNs = prim.ends[i];
        if (startNs !== undefined) {
          considerOffsetNs(prim.baseTime, startNs, basePx, pxPerNs);
        }
        if (endNs !== undefined) {
          considerOffsetNs(prim.baseTime, endNs, basePx, pxPerNs);
        }
      }
    } else if (prim.kind === 'markers' || prim.kind === 'step_area') {
      for (let i = 0; i < prim.count; i++) {
        const xNs = prim.xs[i];
        if (xNs !== undefined) {
          considerOffsetNs(prim.baseTime, xNs, basePx, pxPerNs);
        }
      }
    }
  }

  return bestTime !== undefined ? {time: bestTime} : undefined;
}

/**
 * Finds the nearest visible un-bucketed event in 2D space (`left`, `right`,
 * `up`, `down`) relative to `currentEventId` within a TrackGeometry.
 */
export function findAdjacentVisibleEventInGeometry(
  geometry: TrackGeometry,
  currentEventId: number,
  direction: 'left' | 'right' | 'up' | 'down',
): number | undefined {
  interface Candidate {
    readonly id: number;
    readonly startNs: bigint;
    readonly endNs: bigint;
    readonly depth: number;
  }

  const candidates: Candidate[] = [];
  let current: Candidate | undefined;

  for (const prim of geometry.primitives) {
    if (prim.kind === 'slices') {
      for (let i = 0; i < prim.count; i++) {
        const id = prim.ids[i];
        const startOff = prim.starts[i];
        const endOff = prim.ends[i];
        const depth = prim.depths[i];
        const bucketCount = prim.counts?.[i] ?? 1;
        if (
          id === undefined ||
          id < 0 ||
          bucketCount > 1 ||
          startOff === undefined ||
          endOff === undefined ||
          depth === undefined
        ) {
          continue;
        }
        const startNs = prim.baseTime + BigInt(Math.round(startOff));
        const endNs = Number.isFinite(endOff)
          ? prim.baseTime + BigInt(Math.round(endOff))
          : startNs;
        const cand: Candidate = {
          id,
          startNs,
          endNs,
          depth,
        };
        candidates.push(cand);
        if (id === currentEventId) {
          current = cand;
        }
      }
    } else if (prim.kind === 'markers') {
      for (let i = 0; i < prim.count; i++) {
        const id = prim.ids[i];
        const xOff = prim.xs[i];
        const depth = prim.depths[i];
        if (
          id === undefined ||
          id < 0 ||
          xOff === undefined ||
          depth === undefined
        ) {
          continue;
        }
        const ns = prim.baseTime + BigInt(Math.round(xOff));
        const cand: Candidate = {id, startNs: ns, endNs: ns, depth};
        candidates.push(cand);
        if (id === currentEventId) {
          current = cand;
        }
      }
    }
  }

  if (current === undefined) return undefined;

  if (direction === 'left' || direction === 'right') {
    const sameRow = candidates
      .filter((c) => c.depth === current.depth && c.id !== current.id)
      .sort((a, b) => Number(a.startNs - b.startNs));
    if (direction === 'right') {
      return sameRow.find((c) => c.startNs >= current.startNs)?.id;
    } else {
      for (let i = sameRow.length - 1; i >= 0; i--) {
        const cand = sameRow[i];
        if (cand !== undefined && cand.startNs <= current.startNs) {
          return cand.id;
        }
      }
      return undefined;
    }
  }

  const targetDepth =
    direction === 'down' ? current.depth + 1 : current.depth - 1;
  if (targetDepth < 0) return undefined;

  const targetRow = candidates.filter((c) => c.depth === targetDepth);
  if (targetRow.length === 0) return undefined;

  const curCenter = (current.startNs + current.endNs) / 2n;
  let best: Candidate | undefined;
  let bestDist: bigint | undefined;

  for (const cand of targetRow) {
    // Prefer slices that horizontally overlap the current slice; otherwise
    // pick the closest center.
    const overlaps =
      cand.startNs <= current.endNs && cand.endNs >= current.startNs;
    const candCenter = (cand.startNs + cand.endNs) / 2n;
    const rawDist =
      candCenter >= curCenter ? candCenter - curCenter : curCenter - candCenter;
    const dist = overlaps ? rawDist / 1000n : rawDist + 1_000_000_000_000n;
    if (bestDist === undefined || dist < bestDist) {
      bestDist = dist;
      best = cand;
    }
  }

  return best?.id;
}
