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
import {
  IDLE_TIMEOUT_MS,
  IntervalController,
  MAX_INTERVAL_MS,
} from './interval_controller';

let visibility: DocumentVisibilityState = 'visible';
const controllers: IntervalController[] = [];

function setVisibility(state: DocumentVisibilityState) {
  visibility = state;
  document.dispatchEvent(new Event('visibilitychange'));
}

// Records what the controller reports, e.g. ['start', 'end 60000'].
function createController() {
  const log: string[] = [];
  const controller = new IntervalController({
    onIntervalStart: () => log.push('start'),
    onIntervalEnd: (durationMs) => log.push(`end ${durationMs}`),
  });
  controllers.push(controller);
  return {controller, log};
}

beforeEach(() => {
  vi.useFakeTimers({toFake: ['setTimeout', 'clearTimeout', 'performance']});
  visibility = 'visible';
  vi.spyOn(document, 'visibilityState', 'get').mockImplementation(
    () => visibility,
  );
});

afterEach(() => {
  for (const c of controllers.splice(0)) c[Symbol.dispose]();
  vi.useRealTimers();
  vi.restoreAllMocks();
});

describe('IntervalController', () => {
  describe('startup and rollover', () => {
    test('starts right away when the page is visible', () => {
      const c = createController();
      expect(c.log).toEqual(['start']);
      expect(c.controller.isRunning).toBe(true);
    });

    test('waits for the page to become visible', () => {
      visibility = 'hidden';
      const c = createController();
      expect(c.log).toEqual([]);
      setVisibility('visible');
      expect(c.log).toEqual(['start']);
    });

    test('ends after one minute and starts the next one', () => {
      const c = createController();
      vi.advanceTimersByTime(MAX_INTERVAL_MS);
      expect(c.log).toEqual(['start', `end ${MAX_INTERVAL_MS}`, 'start']);
    });
  });

  describe('visibility and unload', () => {
    test('ends when the page is hidden and restarts when visible', () => {
      const c = createController();
      vi.advanceTimersByTime(20_000);
      setVisibility('hidden');
      expect(c.log).toEqual(['start', 'end 20000']);
      expect(c.controller.isRunning).toBe(false);

      // Nothing runs while hidden, not even the one-minute timer.
      vi.advanceTimersByTime(MAX_INTERVAL_MS);
      expect(c.log).toEqual(['start', 'end 20000']);

      setVisibility('visible');
      expect(c.log).toEqual(['start', 'end 20000', 'start']);
    });

    test('ends on pagehide', () => {
      const c = createController();
      vi.advanceTimersByTime(5_000);
      window.dispatchEvent(new Event('pagehide'));
      expect(c.log).toEqual(['start', 'end 5000']);
    });

    // Browsers may fire visibilitychange('hidden') and pagehide in either order
    // when a tab closes; either way the interval must end only once.
    test('ends only once when hidden and unloaded fire in either order', () => {
      const hiddenFirst = createController();
      vi.advanceTimersByTime(5_000);
      setVisibility('hidden');
      window.dispatchEvent(new Event('pagehide'));
      expect(hiddenFirst.log).toEqual(['start', 'end 5000']);
      hiddenFirst.controller[Symbol.dispose]();

      setVisibility('visible');
      const unloadFirst = createController();
      vi.advanceTimersByTime(5_000);
      window.dispatchEvent(new Event('pagehide'));
      setVisibility('hidden');
      expect(unloadFirst.log).toEqual(['start', 'end 5000']);
    });
  });

  describe('idle timeout and input', () => {
    test('ends when the user is idle and restarts on input', () => {
      const c = createController();
      // Nine full intervals go by without input, then the idle timeout hits
      // after one more minute.
      vi.advanceTimersByTime(IDLE_TIMEOUT_MS);
      const intervals = IDLE_TIMEOUT_MS / MAX_INTERVAL_MS;
      expect(c.log.filter((e) => e === 'start')).toHaveLength(intervals);
      expect(c.log.at(-1)).toBe(`end ${MAX_INTERVAL_MS}`);
      expect(c.controller.isRunning).toBe(false);

      // Stays idle without input.
      vi.advanceTimersByTime(IDLE_TIMEOUT_MS);
      expect(c.log.filter((e) => e === 'start')).toHaveLength(intervals);

      window.dispatchEvent(new MouseEvent('mousemove'));
      expect(c.log.at(-1)).toBe('start');
    });

    test('ends a part-way interval when the user goes idle', () => {
      const c = createController();
      vi.advanceTimersByTime(30_000);
      window.dispatchEvent(new KeyboardEvent('keydown'));
      c.log.length = 0;
      // The idle timeout falls 30 s into an interval.
      vi.advanceTimersByTime(IDLE_TIMEOUT_MS);
      expect(c.log.at(-1)).toBe('end 30000');
      expect(c.controller.isRunning).toBe(false);
    });

    test.each(['mousemove', 'wheel', 'mousedown', 'keydown'])(
      '%s counts as input',
      (type) => {
        const c = createController();
        vi.advanceTimersByTime(IDLE_TIMEOUT_MS - 1);
        window.dispatchEvent(new Event(type));
        vi.advanceTimersByTime(IDLE_TIMEOUT_MS - 1);
        expect(c.controller.isRunning).toBe(true);
      },
    );

    test('input in a child element counts even if propagation is stopped', () => {
      const c = createController();
      const child = document.createElement('div');
      document.body.appendChild(child);
      child.addEventListener('mousemove', (e) => e.stopPropagation());
      vi.advanceTimersByTime(IDLE_TIMEOUT_MS - 1);
      child.dispatchEvent(new MouseEvent('mousemove', {bubbles: true}));
      vi.advanceTimersByTime(IDLE_TIMEOUT_MS - 1);
      expect(c.controller.isRunning).toBe(true);
      child.remove();
    });

    test('coming back to the tab counts as input', () => {
      const c = createController();
      setVisibility('hidden');
      vi.advanceTimersByTime(IDLE_TIMEOUT_MS);
      setVisibility('visible');
      expect(c.controller.isRunning).toBe(true);
    });
  });

  describe('restart and dispose', () => {
    test('restart ends the interval and starts a new one', () => {
      const c = createController();
      vi.advanceTimersByTime(10_000);
      c.controller.restart();
      expect(c.log).toEqual(['start', 'end 10000', 'start']);
      // The new interval gets a full minute.
      vi.advanceTimersByTime(MAX_INTERVAL_MS - 1);
      expect(c.log).toHaveLength(3);
    });

    test('restart while hidden starts nothing', () => {
      visibility = 'hidden';
      const c = createController();
      c.controller.restart();
      expect(c.log).toEqual([]);
    });

    test('stops listening when disposed, without ending the interval', () => {
      const c = createController();
      c.controller[Symbol.dispose]();
      setVisibility('hidden');
      window.dispatchEvent(new Event('pagehide'));
      setVisibility('visible');
      vi.advanceTimersByTime(IDLE_TIMEOUT_MS);
      expect(c.log).toEqual(['start']);
      expect(c.controller.isRunning).toBe(false);
    });
  });
});
