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
import {FEATURE_ATTRIBUTE} from '../../../base/feature_name';
import {OWNER_ATTRIBUTE} from '../../../base/owner_attribute';
import {formatAttribution} from '../../ownership';
import {Clicks} from './clicks';

const LEFT_BUTTON = 0;
const MIDDLE_BUTTON = 1;
const RIGHT_BUTTON = 2;

let counts: Record<string, number>;
let clicks: Clicks;
let left: HTMLElement;
let right: HTMLElement;

function mouse(
  target: EventTarget,
  type: 'mousedown' | 'mouseup',
  x = 0,
  y = 0,
  button = LEFT_BUTTON,
): void {
  target.dispatchEvent(
    new MouseEvent(type, {bubbles: true, clientX: x, clientY: y, button}),
  );
}

function click(target: EventTarget, button = LEFT_BUTTON): void {
  mouse(target, 'mousedown', 0, 0, button);
  mouse(target, 'mouseup', 0, 0, button);
}

beforeEach(() => {
  left = document.createElement('div');
  left.setAttribute(OWNER_ATTRIBUTE, 'left');
  right = document.createElement('div');
  right.setAttribute(OWNER_ATTRIBUTE, 'right');
  document.body.append(left, right);
  counts = {};
  clicks = new Clicks((attr) => {
    const label = formatAttribution(attr);
    counts[label] = (counts[label] ?? 0) + 1;
  });
});

afterEach(() => {
  clicks[Symbol.dispose]();
  left.remove();
  right.remove();
});

describe('Clicks', () => {
  describe('counts', () => {
    test('left clicks for the owner under the pointer', () => {
      click(left);
      click(left);
      click(right);
      expect(counts).toEqual({left: 2, right: 1});
    });

    test('right clicks', () => {
      click(left, RIGHT_BUTTON);
      expect(counts).toEqual({left: 1});
    });

    test('a press and release less than a pixel apart', () => {
      mouse(left, 'mousedown', 100, 0);
      mouse(left, 'mouseup', 100.5, 0.4);
      expect(counts).toEqual({left: 1});
    });

    test('the owner and feature where the button went down', () => {
      const chart = document.createElement('div');
      chart.setAttribute(FEATURE_ATTRIBUTE, 'cpu_chart');
      left.appendChild(chart);
      // A tiny move across the boundary between owners.
      mouse(chart, 'mousedown', 499.8, 0);
      mouse(right, 'mouseup', 500.2, 0);
      expect(counts).toEqual({'left/cpu_chart': 1});
    });
  });

  describe("doesn't count", () => {
    test('middle clicks', () => {
      click(left, MIDDLE_BUTTON);
      expect(counts).toEqual({});
    });

    test('a drag of one pixel or more', () => {
      mouse(left, 'mousedown', 100, 0);
      mouse(left, 'mouseup', 101, 0);
      mouse(left, 'mousedown', 100, 0);
      mouse(left, 'mouseup', 100, 1);
      expect(counts).toEqual({});
    });

    test('a release without a press, or of another button', () => {
      mouse(left, 'mouseup', 100);
      mouse(left, 'mousedown', 100, 0, LEFT_BUTTON);
      mouse(left, 'mouseup', 100, 0, RIGHT_BUTTON);
      expect(counts).toEqual({});
    });

    test('clicks after dispose', () => {
      clicks[Symbol.dispose]();
      click(left);
      expect(counts).toEqual({});
    });
  });
});
