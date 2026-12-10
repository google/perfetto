// Copyright (C) 2024 The Android Open Source Project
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

/**
 * Common pan and zoom interactions shared across the timeline page, such as
 * shift+drag panning and mouse wheel / trackpad / touch navigation.
 */

import {DisposableStack} from '../../base/disposable_stack';
import {bindEventListener} from '../../base/dom_utils';
import type {Rect2D} from '../../base/geom';
import type {TimeScale} from '../../base/time_scale';
import {convertTouchIntoMouseEvents} from '../../base/touchscreen_handler';
import type {Zone} from '../../base/zoned_interaction_handler';
import type {TraceImpl} from '../../core/trace_impl';

const WHEEL_ZOOM_SPEED = -0.02;

export function shiftDragPanInteraction(
  trace: TraceImpl,
  rect: Rect2D,
  timescale: TimeScale,
): Zone {
  return {
    id: 'drag-pan',
    area: rect,
    cursor: 'grab',
    keyModifier: 'shift',
    drag: {
      cursorWhileDragging: 'grabbing',
      onDrag: (e) => {
        trace.timeline.pan(timescale.pxToDuration(-e.deltaSinceLastEvent.x));
      },
    },
  };
}

export interface WheelNavigationCallbacks {
  readonly onPanned: (pannedPx: number) => void;
  readonly onZoomed: (zoomedPositionPx: number, zoomRatio: number) => void;
}

export function bindWheelNavigation(
  element: HTMLElement,
  callbacks: WheelNavigationCallbacks,
): Disposable {
  const trash = new DisposableStack();
  trash.use(
    bindEventListener(
      element,
      'wheel',
      (e: WheelEvent) => {
        if (e.defaultPrevented) return;

        if (e.ctrlKey) {
          if (e.deltaY !== 0) {
            const sign = e.deltaY < 0 ? -1 : 1;
            const deltaY = sign * Math.log2(1 + Math.abs(e.deltaY));
            const mouseX = e.clientX - element.getBoundingClientRect().left;
            callbacks.onZoomed(mouseX, deltaY * WHEEL_ZOOM_SPEED);
          }
          e.preventDefault();
        } else if (e.shiftKey) {
          // Translate vertical scrolling into horizontal panning when Shift is
          // held (or use deltaX directly if the browser already mapped
          // Shift+wheel to horizontal deltas).
          const deltaPx =
            Math.abs(e.deltaX) > Math.abs(e.deltaY) ? e.deltaX : e.deltaY;
          if (deltaPx !== 0) {
            callbacks.onPanned(deltaPx);
          }
          e.preventDefault();
        } else if (Math.abs(e.deltaX) > Math.abs(e.deltaY)) {
          callbacks.onPanned(e.deltaX);
        }
      },
      {passive: false},
    ),
  );
  trash.use(
    convertTouchIntoMouseEvents(element, ['pan-x', 'pinch-zoom-as-ctrl-wheel']),
  );
  return trash;
}
