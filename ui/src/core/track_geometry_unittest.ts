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

import {HighPrecisionTime} from '../base/high_precision_time';
import {HighPrecisionTimeSpan} from '../base/high_precision_time_span';
import type {RowLayout} from '../base/renderer';
import {Duration, Time} from '../base/time';
import {TimeScale} from '../base/time_scale';
import type {TrackGeometry} from '../public/track_entity';
import {
  findAdjacentVisibleEventInGeometry,
  findSnapPointInGeometry,
  getVerticalBoundsFromGeometry,
  hitTestTrackGeometry,
} from './track_geometry';

const ROW_LAYOUT: RowLayout = {
  paddingTop: 3,
  firstRowHeight: 18,
  rowHeight: 20,
  rowGap: 2,
};

// 1000ns visible window mapped onto [0px, 1000px] => 1px per ns.
function makeOnePxPerNsTimeScale(): TimeScale {
  const window = new HighPrecisionTimeSpan(
    new HighPrecisionTime(Time.fromRaw(0n)),
    1000,
  );
  return new TimeScale(window, {left: 0, right: 1000});
}

describe('track_geometry', () => {
  describe('getVerticalBoundsFromGeometry', () => {
    it('resolves vertical bounds by eventId across slices, markers, and step_area', () => {
      const geometry: TrackGeometry = {
        rowLayout: ROW_LAYOUT,
        primitives: [
          {
            kind: 'slices',
            baseTime: Time.fromRaw(100n),
            rowLayout: ROW_LAYOUT,
            count: 2,
            ids: new Float64Array([10, 20]),
            starts: new Float32Array([0, 50]),
            ends: new Float32Array([30, 90]),
            depths: new Uint16Array([0, 2]),
          },
          {
            kind: 'markers',
            baseTime: Time.fromRaw(100n),
            rowLayout: ROW_LAYOUT,
            markerWidthPx: 8,
            count: 1,
            ids: new Float64Array([30]),
            xs: new Float32Array([120]),
            depths: new Uint16Array([1]),
          },
          {
            kind: 'step_area',
            baseTime: Time.fromRaw(100n),
            yTransform: {scale: -0.5, offset: 40},
            count: 1,
            ids: new Float64Array([40]),
            xs: new Float32Array([200]),
            xnext: new Float32Array([250]),
            ys: new Float32Array([20]),
          },
        ],
      };

      // Depth 0: top = 3, height = 18 => bottom = 21
      expect(getVerticalBoundsFromGeometry(geometry, {eventId: 10})).toEqual({
        top: 3,
        bottom: 21,
      });

      // Depth 2: top = 3 + 18 + 2 + (2 - 1)*(20 + 2) = 45, height = 20 => bottom = 65
      expect(getVerticalBoundsFromGeometry(geometry, {eventId: 20})).toEqual({
        top: 45,
        bottom: 65,
      });

      // Marker at depth 1: top = 3 + 18 + 2 = 23, height = 20 => bottom = 43
      expect(getVerticalBoundsFromGeometry(geometry, {eventId: 30})).toEqual({
        top: 23,
        bottom: 43,
      });

      // Step area: y = 20 * -0.5 + 40 = 30
      expect(getVerticalBoundsFromGeometry(geometry, {eventId: 40})).toEqual({
        top: 30,
        bottom: 30,
      });
    });

    it('falls back to depth + rowLayout when eventId is off-screen or mipmapped', () => {
      const geometry: TrackGeometry = {
        rowLayout: ROW_LAYOUT,
        primitives: [],
      };

      expect(
        getVerticalBoundsFromGeometry(geometry, {eventId: 999, depth: 1}),
      ).toEqual({
        top: 23,
        bottom: 43,
      });

      expect(
        getVerticalBoundsFromGeometry(geometry, {eventId: 999}),
      ).toBeUndefined();
    });
  });

  describe('hitTestTrackGeometry', () => {
    it('prioritizes markers over slices, skips mipmap buckets, and handles incomplete slices', () => {
      const timescale = makeOnePxPerNsTimeScale();
      const geometry: TrackGeometry = {
        rowLayout: ROW_LAYOUT,
        primitives: [
          {
            kind: 'slices',
            baseTime: Time.fromRaw(100n),
            rowLayout: ROW_LAYOUT,
            count: 3,
            ids: new Float64Array([1, 2, 3]),
            starts: new Float32Array([0, 200, 400]),
            ends: new Float32Array([100, 300, Number.POSITIVE_INFINITY]),
            depths: new Uint16Array([0, 0, 1]),
            counts: new Uint32Array([1, 5, 1]), // id=2 is a mipmap summary bucket
          },
          {
            kind: 'markers',
            baseTime: Time.fromRaw(100n),
            rowLayout: ROW_LAYOUT,
            markerWidthPx: 10,
            count: 1,
            ids: new Float64Array([99]),
            xs: new Float32Array([50]), // Overlaps slice id=1 at x=150px
            depths: new Uint16Array([0]),
          },
        ],
      };

      // Overlapping marker at x=150px (base 100 + offset 50), y=10px (depth 0)
      const markerHit = hitTestTrackGeometry(geometry, 150, 10, timescale);
      expect(markerHit).toEqual({
        eventId: 99,
        ts: Time.fromRaw(150n),
        dur: Duration.ZERO,
        verticalBounds: {top: 3, bottom: 21},
      });

      // Slice id=1 outside the marker's width (x=120px, y=10px)
      const sliceHit = hitTestTrackGeometry(geometry, 120, 10, timescale);
      expect(sliceHit).toEqual({
        eventId: 1,
        ts: Time.fromRaw(100n),
        dur: 100n,
        verticalBounds: {top: 3, bottom: 21},
      });

      // Mipmap bucket id=2 (counts=5) at x=350px is skipped
      expect(
        hitTestTrackGeometry(geometry, 350, 10, timescale),
      ).toBeUndefined();

      // Incomplete slice id=3 (+Infinity end) at x=900px, y=30px (depth 1)
      const incompleteHit = hitTestTrackGeometry(geometry, 900, 30, timescale);
      expect(incompleteHit).toEqual({
        eventId: 3,
        ts: Time.fromRaw(500n),
        dur: -1n,
        verticalBounds: {top: 23, bottom: 43},
      });
    });

    it('hit-tests step_area intervals', () => {
      const timescale = makeOnePxPerNsTimeScale();
      const geometry: TrackGeometry = {
        primitives: [
          {
            kind: 'step_area',
            baseTime: Time.fromRaw(0n),
            yTransform: {scale: -1, offset: 50},
            count: 2,
            ids: new Float64Array([101, 102]),
            xs: new Float32Array([100, 200]),
            xnext: new Float32Array([200, 300]),
            ys: new Float32Array([15, 35]),
          },
        ],
      };

      expect(hitTestTrackGeometry(geometry, 150, 20, timescale)).toEqual({
        eventId: 101,
        ts: Time.fromRaw(100n),
        verticalBounds: {top: 35, bottom: 35},
      });
      expect(hitTestTrackGeometry(geometry, 250, 20, timescale)).toEqual({
        eventId: 102,
        ts: Time.fromRaw(200n),
        verticalBounds: {top: 15, bottom: 15},
      });
      expect(
        hitTestTrackGeometry(geometry, 350, 20, timescale),
      ).toBeUndefined();
    });
  });

  describe('findSnapPointInGeometry', () => {
    it('snaps to closest boundary within threshold and ignores +Infinity', () => {
      const timescale = makeOnePxPerNsTimeScale();
      const geometry: TrackGeometry = {
        primitives: [
          {
            kind: 'slices',
            baseTime: Time.fromRaw(100n),
            rowLayout: ROW_LAYOUT,
            count: 2,
            ids: new Float64Array([1, 2]),
            starts: new Float32Array([0, 300]),
            ends: new Float32Array([150, Number.POSITIVE_INFINITY]),
            depths: new Uint16Array([0, 0]),
          },
          {
            kind: 'markers',
            baseTime: Time.fromRaw(100n),
            rowLayout: ROW_LAYOUT,
            markerWidthPx: 6,
            count: 1,
            ids: new Float64Array([3]),
            xs: new Float32Array([500]), // t = 600n
            depths: new Uint16Array([0]),
          },
        ],
      };

      // Target 247n is 3px away from slice 1 end (250n)
      expect(
        findSnapPointInGeometry(geometry, Time.fromRaw(247n), 8, timescale),
      ).toEqual({time: Time.fromRaw(250n)});

      // Target 604n is 4px away from marker (600n)
      expect(
        findSnapPointInGeometry(geometry, Time.fromRaw(604n), 8, timescale),
      ).toEqual({time: Time.fromRaw(600n)});

      // Target 800n is far from any finite boundary
      expect(
        findSnapPointInGeometry(geometry, Time.fromRaw(800n), 8, timescale),
      ).toBeUndefined();
    });
  });

  describe('findAdjacentVisibleEventInGeometry', () => {
    const geometry: TrackGeometry = {
      rowLayout: ROW_LAYOUT,
      primitives: [
        {
          kind: 'slices',
          baseTime: Time.fromRaw(0n),
          rowLayout: ROW_LAYOUT,
          count: 6,
          // Row 0: [10: 100..300], [11 (bucket): 310..350], [12: 400..600]
          // Row 1: [20: 50..90 (non-overlapping)], [21: 180..260 (overlapping 10)], [22: 450..500]
          ids: new Float64Array([10, 11, 12, 20, 21, 22]),
          starts: new Float32Array([100, 310, 400, 50, 180, 450]),
          ends: new Float32Array([300, 350, 600, 90, 260, 500]),
          depths: new Uint16Array([0, 0, 0, 1, 1, 1]),
          counts: new Uint32Array([1, 4, 1, 1, 1, 1]),
        },
      ],
    };

    it('navigates left and right on the same row while skipping mipmap buckets', () => {
      expect(findAdjacentVisibleEventInGeometry(geometry, 10, 'right')).toBe(
        12,
      );
      expect(findAdjacentVisibleEventInGeometry(geometry, 12, 'left')).toBe(10);
      expect(
        findAdjacentVisibleEventInGeometry(geometry, 10, 'left'),
      ).toBeUndefined();
      expect(
        findAdjacentVisibleEventInGeometry(geometry, 12, 'right'),
      ).toBeUndefined();
    });

    it('navigates up and down across depths preferring overlapping slices', () => {
      // From 10 (100..300 at depth 0), moving down to depth 1 picks overlapping 21 (180..260)
      expect(findAdjacentVisibleEventInGeometry(geometry, 10, 'down')).toBe(21);
      // Moving back up from 21 returns 10
      expect(findAdjacentVisibleEventInGeometry(geometry, 21, 'up')).toBe(10);
      // Moving up from non-overlapping 20 (50..90 at depth 1) picks closest slice 10 on depth 0
      expect(findAdjacentVisibleEventInGeometry(geometry, 20, 'up')).toBe(10);
      // Moving up from depth 0 or down past max depth returns undefined
      expect(
        findAdjacentVisibleEventInGeometry(geometry, 10, 'up'),
      ).toBeUndefined();
      expect(
        findAdjacentVisibleEventInGeometry(geometry, 21, 'down'),
      ).toBeUndefined();
    });
  });
});
