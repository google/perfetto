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

import {drawBezierArrow} from '../../base/bezier_arrow';
import {type time, Time} from '../../base/time';
import type {TimeScale} from '../../base/time_scale';
import type {Trace} from '../../public/trace';
import type {TrackBounds} from '../../public/track';

/**
 * Represents a specific point in time and space (track + vertical depth)
 * where an arrow might start or end.
 */
export interface ArrowPoint {
  trackUri: string;
  ts: time;
  depth?: number;
  eventId?: number;
}

export interface ArrowConnection {
  start: ArrowPoint;
  end: ArrowPoint;
  color?: string;
}

export class ArrowVisualiser {
  private static readonly DEFAULT_LINE_COLOR = `hsla(0, 100%, 60%, 1.00)`;
  private static readonly LINE_WIDTH = 2;

  constructor(private readonly trace: Trace) {}

  draw(
    canvasCtx: CanvasRenderingContext2D,
    timescale: TimeScale,
    renderedTracks: ReadonlyArray<TrackBounds>,
    connections: ArrowConnection[],
  ): void {
    canvasCtx.lineWidth = ArrowVisualiser.LINE_WIDTH;

    const trackBoundsMap = new Map<string, TrackBounds>();
    for (const track of renderedTracks) {
      if (track.node.hasContent) {
        trackBoundsMap.set(track.node.key, track);
        if (track.node.uri !== undefined) {
          trackBoundsMap.set(track.node.uri, track);
        }
      }
    }

    for (const connection of connections) {
      const leftTrackBounds = trackBoundsMap.get(connection.start.trackUri);
      const rightTrackBounds = trackBoundsMap.get(connection.end.trackUri);

      // We can only draw if both source and dest tracks are currently rendered
      if (leftTrackBounds && rightTrackBounds) {
        canvasCtx.strokeStyle =
          connection.color || ArrowVisualiser.DEFAULT_LINE_COLOR;

        const arrowStartX = timescale.timeToPx(
          Time.fromRaw(connection.start.ts),
        );
        const arrowEndX = timescale.timeToPx(Time.fromRaw(connection.end.ts));

        const arrowStartY = this.getYCoordinate(
          leftTrackBounds,
          connection.start.trackUri,
          connection.start.depth,
          connection.start.eventId,
        );
        const arrowEndY = this.getYCoordinate(
          rightTrackBounds,
          connection.end.trackUri,
          connection.end.depth,
          connection.end.eventId,
        );

        drawBezierArrow(
          canvasCtx,
          {x: arrowStartX, y: arrowStartY},
          {x: arrowEndX, y: arrowEndY},
        );
      }
    }
    canvasCtx.setLineDash([]);
  }

  /**
   * Calculates the Y coordinate.
   * Uses rendered TrackGeometry when available (by eventId or depth), falling
   * back to getSliceVerticalBounds(depth) or the vertical center of the track.
   */
  private getYCoordinate(
    trackBounds: TrackBounds,
    trackUri: string,
    depth?: number,
    eventId?: number,
  ): number {
    const trackRect = trackBounds.verticalBounds;
    if (eventId !== undefined || depth !== undefined) {
      const sliceRectRaw = this.trace.tracks.getEventVerticalBounds(trackUri, {
        eventId,
        depth,
      });
      if (sliceRectRaw) {
        return (
          trackRect.top +
          sliceRectRaw.top +
          (sliceRectRaw.bottom - sliceRectRaw.top) / 2
        );
      }
    }
    return trackRect.top + (trackRect.bottom - trackRect.top) / 2;
  }
}
