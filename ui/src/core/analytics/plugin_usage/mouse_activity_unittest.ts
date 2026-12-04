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
import {MOUSE_STEP_MS, MouseActivity} from './mouse_activity';

let mouseMs: Record<string, number>;
let mouse: MouseActivity;

// The left half of the screen belongs to 'left', the rest to 'right'.
const findAttribution = (x: number) => ({owner: x < 500 ? 'left' : 'right'});

function move(x: number, init: MouseEventInit = {}) {
  window.dispatchEvent(new MouseEvent('mousemove', {clientX: x, ...init}));
}

beforeEach(() => {
  vi.useFakeTimers({toFake: ['performance']});
  mouseMs = {};
  mouse = new MouseActivity((owner, ms) => {
    mouseMs[owner] = (mouseMs[owner] ?? 0) + ms;
  }, findAttribution);
});

afterEach(() => {
  mouse[Symbol.dispose]();
  vi.useRealTimers();
});

describe('MouseActivity', () => {
  test('credits a step to the owner under the pointer', () => {
    move(100);
    expect(mouseMs).toEqual({left: MOUSE_STEP_MS});
  });

  test('credits each step once, to the first event in it', () => {
    move(100);
    vi.advanceTimersByTime(100);
    move(900);
    vi.advanceTimersByTime(MOUSE_STEP_MS);
    move(900);
    expect(mouseMs).toEqual({left: MOUSE_STEP_MS, right: MOUSE_STEP_MS});
  });

  test('counts scrolling', () => {
    window.dispatchEvent(new WheelEvent('wheel', {clientX: 900}));
    expect(mouseMs).toEqual({right: MOUSE_STEP_MS});
  });

  test("doesn't count a drag", () => {
    move(100, {buttons: 1});
    expect(mouseMs).toEqual({});
    // The step isn't used up by the drag.
    move(100);
    expect(mouseMs).toEqual({left: MOUSE_STEP_MS});
  });

  test('counts movement even if a handler stops it', () => {
    const child = document.createElement('div');
    document.body.appendChild(child);
    child.addEventListener('mousemove', (e) => e.stopPropagation());
    child.dispatchEvent(new MouseEvent('mousemove', {bubbles: true}));
    expect(mouseMs).toEqual({left: MOUSE_STEP_MS});
    child.remove();
  });

  test('stops counting when disposed', () => {
    mouse[Symbol.dispose]();
    move(100);
    expect(mouseMs).toEqual({});
  });
});
