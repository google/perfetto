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

import {afterEach, beforeEach, describe, expect, test} from 'vitest';
import {Clicks} from './clicks';

const LEFT_BUTTON = 0;
const MIDDLE_BUTTON = 1;
const RIGHT_BUTTON = 2;

let counts: Record<string, number>;
let clicks: Clicks;

// The left half of the screen belongs to 'left', the rest to 'right'.
const findAttribution = (x: number) => ({owner: x < 500 ? 'left' : 'right'});

function mouse(
  type: 'mousedown' | 'mouseup',
  x: number,
  y = 0,
  button = LEFT_BUTTON,
): void {
  window.dispatchEvent(new MouseEvent(type, {clientX: x, clientY: y, button}));
}

function click(x: number, button = LEFT_BUTTON): void {
  mouse('mousedown', x, 0, button);
  mouse('mouseup', x, 0, button);
}

beforeEach(() => {
  counts = {};
  clicks = new Clicks((owner) => {
    counts[owner] = (counts[owner] ?? 0) + 1;
  }, findAttribution);
});

afterEach(() => {
  clicks[Symbol.dispose]();
});

describe('Clicks', () => {
  describe('counts', () => {
    test('left clicks for the owner under the pointer', () => {
      click(100);
      click(100);
      click(900);
      expect(counts).toEqual({left: 2, right: 1});
    });

    test('right clicks', () => {
      click(100, RIGHT_BUTTON);
      expect(counts).toEqual({left: 1});
    });

    test('a press and release less than a pixel apart', () => {
      mouse('mousedown', 100, 0);
      mouse('mouseup', 100.5, 0.4);
      expect(counts).toEqual({left: 1});
    });

    test('the owner where the button went down', () => {
      // A tiny move across the boundary between owners.
      mouse('mousedown', 499.8, 0);
      mouse('mouseup', 500.2, 0);
      expect(counts).toEqual({left: 1});
    });
  });

  describe("doesn't count", () => {
    test('middle clicks', () => {
      click(100, MIDDLE_BUTTON);
      expect(counts).toEqual({});
    });

    test('a drag of one pixel or more', () => {
      mouse('mousedown', 100, 0);
      mouse('mouseup', 101, 0);
      mouse('mousedown', 100, 0);
      mouse('mouseup', 100, 1);
      expect(counts).toEqual({});
    });

    test('a release without a press, or of another button', () => {
      mouse('mouseup', 100);
      mouse('mousedown', 100, 0, LEFT_BUTTON);
      mouse('mouseup', 100, 0, RIGHT_BUTTON);
      expect(counts).toEqual({});
    });

    test('clicks after dispose', () => {
      clicks[Symbol.dispose]();
      click(100);
      expect(counts).toEqual({});
    });
  });
});
