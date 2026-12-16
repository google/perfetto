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

import {afterEach, beforeEach, describe, expect, test, vi} from 'vitest';
import {FEATURE_ATTRIBUTE} from '../../../base/feature_name';
import {OWNER_ATTRIBUTE} from '../../../base/owner_attribute';
import {formatAttribution} from '../../ownership';
import {MOUSE_STEP_MS, MouseActivity} from './mouse_activity';

let mouseMs: Record<string, number>;
let mouse: MouseActivity;
let left: HTMLElement;
let right: HTMLElement;

function move(target: EventTarget, init: MouseEventInit = {}) {
  target.dispatchEvent(new MouseEvent('mousemove', {bubbles: true, ...init}));
}

beforeEach(() => {
  vi.useFakeTimers({toFake: ['performance']});
  left = document.createElement('div');
  left.setAttribute(OWNER_ATTRIBUTE, 'left');
  right = document.createElement('div');
  right.setAttribute(OWNER_ATTRIBUTE, 'right');
  document.body.append(left, right);
  mouseMs = {};
  mouse = new MouseActivity((attr, ms) => {
    const label = formatAttribution(attr);
    mouseMs[label] = (mouseMs[label] ?? 0) + ms;
  });
});

afterEach(() => {
  mouse[Symbol.dispose]();
  left.remove();
  right.remove();
  vi.useRealTimers();
});

describe('MouseActivity', () => {
  test('credits a step to the owner under the pointer', () => {
    move(left);
    expect(mouseMs).toEqual({left: MOUSE_STEP_MS});
  });

  test('credits each step once, to the first event in it', () => {
    move(left);
    vi.advanceTimersByTime(100);
    move(right);
    vi.advanceTimersByTime(MOUSE_STEP_MS);
    move(right);
    expect(mouseMs).toEqual({left: MOUSE_STEP_MS, right: MOUSE_STEP_MS});
  });

  test('counts scrolling', () => {
    right.dispatchEvent(new WheelEvent('wheel', {bubbles: true}));
    expect(mouseMs).toEqual({right: MOUSE_STEP_MS});
  });

  test("doesn't count a drag", () => {
    move(left, {buttons: 1});
    expect(mouseMs).toEqual({});
    // The step isn't used up by the drag.
    move(left);
    expect(mouseMs).toEqual({left: MOUSE_STEP_MS});
  });

  test('counts movement even if a handler stops it', () => {
    const child = document.createElement('div');
    left.appendChild(child);
    child.addEventListener('mousemove', (e) => e.stopPropagation());
    move(child);
    expect(mouseMs).toEqual({left: MOUSE_STEP_MS});
  });

  test('credits a step to the owner and feature under the pointer', () => {
    const chart = document.createElement('div');
    chart.setAttribute(FEATURE_ATTRIBUTE, 'cpu_chart');
    left.appendChild(chart);
    move(chart);
    expect(mouseMs).toEqual({'left/cpu_chart': MOUSE_STEP_MS});
  });

  test('stops counting when disposed', () => {
    mouse[Symbol.dispose]();
    move(left);
    expect(mouseMs).toEqual({});
  });
});
