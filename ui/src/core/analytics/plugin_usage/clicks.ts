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
import {Vector2D} from '../../../base/geom';
import {type Attribution, findAttributionAt} from '../../ownership';

// A press and release this far apart or more is a drag, not a click. It's
// the rule the timeline uses (`minDistance: 1` in its drag handlers).
const MIN_DRAG_DISTANCE_PX = 1;

const LEFT_BUTTON = 0;
const RIGHT_BUTTON = 2;

// Listens for pointer presses and releases on the window and reports completed
// clicks per owner to a callback.
//
// A press of the left or right button followed by its release counts as one
// click for the owner under the pointer when the button went down, as long as
// the pointer moved less than MIN_DRAG_DISTANCE_PX in between. Clicks that do
// nothing count too because they still show someone tried to use that part of
// the UI. Drags don't count because they include area selections, which can
// span several owners, and panning.
export class Clicks implements Disposable {
  private readonly trash = new DisposableStack();
  // The press waiting for its release.
  private press?: {
    readonly position: Vector2D;
    readonly button: number;
    readonly owner: string;
  };

  constructor(
    // Called whenever a click is recorded for an owner.
    private readonly onClick: (owner: string) => void,
    // Finds who owns a point on the screen. Tests pass a fake.
    private readonly findAttribution: (
      x: number,
      y: number,
    ) => Attribution = findAttributionAt,
  ) {
    this.listen('mousedown', (e) => this.onPress(e));
    this.listen('mouseup', (e) => this.onRelease(e));
  }

  [Symbol.dispose](): void {
    this.trash.dispose();
  }

  // Listens in the capture phase, so that handlers which stop propagation
  // don't hide the event.
  private listen(
    type: 'mousedown' | 'mouseup',
    handler: (e: MouseEvent) => void,
  ): void {
    const options = {capture: true, passive: true};
    window.addEventListener(type, handler, options);
    this.trash.defer(() => window.removeEventListener(type, handler, options));
  }

  private onPress(e: MouseEvent): void {
    if (e.button !== LEFT_BUTTON && e.button !== RIGHT_BUTTON) return;
    this.press = {
      position: new Vector2D({x: e.clientX, y: e.clientY}),
      button: e.button,
      owner: this.findAttribution(e.clientX, e.clientY).owner,
    };
  }

  private onRelease(e: MouseEvent): void {
    const press = this.press;
    if (press === undefined || e.button !== press.button) return;
    this.press = undefined;
    const moved = new Vector2D({x: e.clientX, y: e.clientY}).sub(
      press.position,
    ).manhattanDistance;
    if (moved >= MIN_DRAG_DISTANCE_PX) return;
    this.onClick(press.owner);
  }
}
