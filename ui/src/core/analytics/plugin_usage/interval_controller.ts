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

import {DisposableStack} from '../../../base/disposable_stack';

// The longest an interval runs before it ends and a new one starts.
export const MAX_INTERVAL_MS = 60_000;

// How long without any input before the user counts as away.
export const IDLE_TIMEOUT_MS = 10 * 60_000;

// Input that shows the user is at the screen. Listened for in the capture
// phase, so that handlers which stop propagation don't hide it.
const ACTIVITY_EVENTS = ['mousemove', 'wheel', 'mousedown', 'keydown'] as const;

// Receives interval lifecycle callbacks from `IntervalController`.
// Note: `onIntervalStart()` may fire synchronously during construction if the
// page is already visible.
export interface IntervalListener {
  // An interval started.
  onIntervalStart(): void;
  // The running interval ended, after `durationMs` milliseconds.
  onIntervalEnd(durationMs: number): void;
}

// Splits the time someone spends using the UI into intervals, so that usage
// can be reported once per interval. An interval runs only while the page is
// visible and the user is active:
//
//  |-- 60s --|-- ... --|  idle (paused)  |-- ... --|  hidden  |-- ... --|--
//  ^         ^         ^                 ^         ^          ^         ^
//  start   60s flush  10m no input     input   hide/unload  visible  restart()
//
// Call `restart()` when context changes (e.g. a new trace loads) so that each
// interval belongs to one trace.
export class IntervalController implements Disposable {
  // Collects all DOM event listener removals and timer cleanups so
  // `[Symbol.dispose]()` tears everything down in one place without leaking
  // listeners or timers.
  private readonly trash = new DisposableStack();

  // Timestamps come from performance.now() (monotonic clock), so changes to
  // the system clock don't distort durations or idle checks.
  //
  // When the running interval started, or undefined if none is running.
  private startMs?: number;
  // When the last input arrived. The user counts as active from the moment
  // the controller is created: they've just opened the page or turned on the
  // setting that created it.
  private lastActivityMs = performance.now();
  private intervalTimer?: ReturnType<typeof setTimeout>;
  private idleTimer?: ReturnType<typeof setTimeout>;

  // Attaches visibility, unload, and capture-phase input listeners, registers
  // timer cleanup in `trash`, starts the idle-check loop, and calls
  // `maybeStart()` (which may fire `onIntervalStart()` synchronously if the
  // page is already visible).
  constructor(private readonly listener: IntervalListener) {
    this.listen(document, 'visibilitychange', () => this.onVisibilityChange());
    // Browsers don't reliably fire `visibilitychange` when a tab is closed,
    // which is why `pagehide` is listened for too. When both fire, the
    // interval still ends only once.
    this.listen(window, 'pagehide', () => this.end());
    for (const type of ACTIVITY_EVENTS) {
      this.listen(window, type, () => this.onActivity());
    }
    this.trash.defer(() => {
      clearTimeout(this.intervalTimer);
      clearTimeout(this.idleTimer);
    });
    this.scheduleIdleCheck();
    this.maybeStart();
  }

  get isRunning(): boolean {
    return this.startMs !== undefined;
  }

  // How long the running interval has run so far, or undefined if none is
  // running.
  get elapsedMs(): number | undefined {
    if (this.startMs === undefined) return undefined;
    return performance.now() - this.startMs;
  }

  // Ends the running interval and starts a new one right away, if the page is
  // visible and the user is active.
  restart(): void {
    this.end();
    this.maybeStart();
  }

  // Stops listening and drops the running interval without ending it, so its
  // listener isn't called again.
  [Symbol.dispose](): void {
    this.startMs = undefined;
    this.trash.dispose();
  }

  private listen(target: EventTarget, type: string, handler: () => void): void {
    const options = {capture: true, passive: true};
    target.addEventListener(type, handler, options);
    this.trash.defer(() => target.removeEventListener(type, handler, options));
  }

  private onVisibilityChange(): void {
    if (document.visibilityState === 'visible') {
      // Coming back to the tab is input too: the user is clearly there.
      this.onActivity();
    } else {
      this.end();
    }
  }

  private onActivity(): void {
    this.lastActivityMs = performance.now();
    if (this.idleTimer === undefined) this.scheduleIdleCheck();
    this.maybeStart();
  }

  // Starts a new interval only when none is running, the page is visible, and
  // the user is not idle; otherwise a no-op.
  private maybeStart(): void {
    if (this.isRunning) return;
    if (document.visibilityState !== 'visible') return;
    if (this.isIdle()) return;
    this.startMs = performance.now();
    this.intervalTimer = setTimeout(() => this.restart(), MAX_INTERVAL_MS);
    this.listener.onIntervalStart();
  }

  private end(): void {
    if (this.startMs === undefined) return;
    const durationMs = performance.now() - this.startMs;
    this.startMs = undefined;
    clearTimeout(this.intervalTimer);
    this.intervalTimer = undefined;
    this.listener.onIntervalEnd(durationMs);
  }

  private isIdle(): boolean {
    return performance.now() - this.lastActivityMs >= IDLE_TIMEOUT_MS;
  }

  // Checks for idleness when IDLE_TIMEOUT_MS has passed since the last input.
  // Input doesn't move the timer, because that would mean resetting a timer on
  // every mouse move. Instead, when the timer finds that input came in since
  // it was set, it's set again for the remaining time. Once the user is idle,
  // the next input sets it again.
  private scheduleIdleCheck(): void {
    const remainingMs =
      this.lastActivityMs + IDLE_TIMEOUT_MS - performance.now();
    this.idleTimer = setTimeout(() => {
      this.idleTimer = undefined;
      if (this.isIdle()) {
        this.end();
      } else {
        this.scheduleIdleCheck();
      }
    }, remainingMs);
  }
}
