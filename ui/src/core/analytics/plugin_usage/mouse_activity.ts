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
import {bindEventListener} from '../../../base/dom_utils';
import {
  type Attribution,
  findAttributionForEventTarget,
  UNATTRIBUTED,
} from '../../ownership';
import {getUnattributedHint} from './unattributed_hint';

// Mouse activity is counted in steps of this length.
export const MOUSE_STEP_MS = 250;

// Listens for pointer movement and wheel scrolling on the window and reports
// active mouse time to a callback in fixed MOUSE_STEP_MS steps per owner.
//
// Time is split into steps of MOUSE_STEP_MS. The first movement or scroll in
// a step credits the whole step to the owner under the pointer, and any
// further events in that step are ignored. That caps owner lookups at one per
// step regardless of event rate.
//
// Movement while a mouse button is held down (a drag) isn't counted because a
// drag usually crosses several owners and belongs to the drag action rather
// than to any single owner along the path.
export class MouseActivity implements Disposable {
  private readonly trash = new DisposableStack();
  // The step that was last credited.
  private lastStep?: number;

  constructor(
    // Called whenever a step of mouse activity is recorded.
    private readonly onActivity: (
      attribution: Attribution,
      ms: number,
      unattributedHint?: string,
    ) => void,
  ) {
    // Listened for in the capture phase, so that handlers which stop
    // propagation don't hide them.
    const options = {capture: true, passive: true};
    const handler = (e: MouseEvent) => this.onMouseEvent(e);
    for (const type of ['mousemove', 'wheel'] as const) {
      this.trash.use(bindEventListener(window, type, handler, options));
    }
  }

  [Symbol.dispose](): void {
    this.trash.dispose();
  }

  private onMouseEvent(e: MouseEvent): void {
    if (e.buttons !== 0) return;
    const step = Math.floor(performance.now() / MOUSE_STEP_MS);
    if (step === this.lastStep) return;
    this.lastStep = step;
    const attribution = findAttributionForEventTarget(e.target);
    const unattributedHint =
      attribution.owner === UNATTRIBUTED
        ? getUnattributedHint(e.target)
        : undefined;
    this.onActivity(attribution, MOUSE_STEP_MS, unattributedHint);
  }
}
