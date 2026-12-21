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

/**
 * Pure, slot-based timeline layout shell providing:
 * - `header` slot (typically a `TimelineHeader`)
 * - Optional `pinned` slot with a vertical resize handle (max 40% when auto,
 *   double-click to reset)
 * - Main scrolling pane via `vnode.children` (typically a `TrackTree` with
 *   class `pf-timeline__scrolling`)
 * - Optional `overlay` slot (e.g. a `TrackSearchBox`)
 * - Optional `hotkeys` scoped to the timeline via `HotkeyContext`
 * - Horizontal track-shell-width resize handle managing `--track-shell-width`
 */

import './timeline.scss';
import m from 'mithril';
import {classNames} from '../../../base/classnames';
import {findRef} from '../../../base/dom_utils';
import {OWNER_ATTRIBUTE} from '../../../base/owner_attribute';
import {
  type HotkeyConfig,
  HotkeyContext,
} from '../../../widgets/hotkey_context';
import {ResizeHandle} from '../../../widgets/resize_handle';
import {DEFAULT_TRACK_SHELL_WIDTH_PX} from './track_tree';

const DEFAULT_MIN_SHELL_WIDTH_PX = 100;
const DEFAULT_MAX_SHELL_WIDTH_PX = 1000;
const PINNED_PANE_REF = 'pinned-track-pane';

export interface TimelineAttrs {
  readonly className?: string;
  readonly pinnedClassName?: string;

  // Track shell width in CSS pixels. If `onShellWidthChange` is omitted,
  // dragging the horizontal resize handle updates width internally and exposes
  // it to children via the `--track-shell-width` CSS custom property.
  readonly shellWidthPx?: number;
  readonly minShellWidthPx?: number;
  readonly maxShellWidthPx?: number;
  readonly onShellWidthChange?: (widthPx: number) => void;
  readonly resizeHandleOwner?: string;

  // Optional hotkeys scoped to the timeline container.
  readonly hotkeys?: ReadonlyArray<HotkeyConfig>;

  // Layout slots.
  readonly header?: m.Children;
  readonly pinned?: m.Children;
  readonly overlay?: m.Children;
}

export class Timeline implements m.ClassComponent<TimelineAttrs> {
  private dom?: Element;
  private internalShellWidthPx?: number;
  private pinnedTracksHeight: number | 'auto' = 'auto';

  view({attrs, children}: m.CVnode<TimelineAttrs>): m.Children {
    const {
      className,
      pinnedClassName,
      minShellWidthPx = DEFAULT_MIN_SHELL_WIDTH_PX,
      maxShellWidthPx = DEFAULT_MAX_SHELL_WIDTH_PX,
      hotkeys = [],
      header,
      pinned,
      overlay,
    } = attrs;

    const shellWidthPx =
      attrs.onShellWidthChange !== undefined
        ? (attrs.shellWidthPx ?? DEFAULT_TRACK_SHELL_WIDTH_PX)
        : (this.internalShellWidthPx ??
          attrs.shellWidthPx ??
          DEFAULT_TRACK_SHELL_WIDTH_PX);

    const hasPinned =
      pinned !== undefined && pinned !== null && pinned !== false;

    return m(
      '.pf-timeline',
      {
        className: classNames(className),
        style: {'--track-shell-width': `${shellWidthPx}px`},
      },
      m(
        HotkeyContext,
        {hotkeys: [...hotkeys], fillHeight: true},
        header,
        hasPinned && [
          m(
            '.pf-timeline__pinned',
            {
              ref: PINNED_PANE_REF,
              className: classNames(pinnedClassName),
              style:
                this.pinnedTracksHeight === 'auto'
                  ? {maxHeight: '40%'}
                  : {height: `${this.pinnedTracksHeight}px`},
            },
            pinned,
          ),
          m(ResizeHandle, {
            onResize: (deltaPx: number) => {
              if (this.pinnedTracksHeight === 'auto' && this.dom) {
                const pinnedEl = findRef(this.dom, PINNED_PANE_REF);
                if (pinnedEl) {
                  this.pinnedTracksHeight =
                    pinnedEl.getBoundingClientRect().height;
                }
              }
              if (typeof this.pinnedTracksHeight === 'number') {
                this.pinnedTracksHeight = Math.max(
                  0,
                  this.pinnedTracksHeight + deltaPx,
                );
                m.redraw();
              }
            },
            ondblclick: () => {
              this.pinnedTracksHeight = 'auto';
            },
          }),
        ],
        children,
        m(ResizeHandle, {
          direction: 'horizontal',
          [OWNER_ATTRIBUTE]: attrs.resizeHandleOwner,
          style: {
            position: 'absolute',
            left: `${shellWidthPx}px`,
            top: '0',
            bottom: '0',
          },
          onResizeAbsolute: (positionPx: number) => {
            const clamped = Math.max(
              minShellWidthPx,
              Math.min(maxShellWidthPx, positionPx),
            );
            if (attrs.onShellWidthChange) {
              attrs.onShellWidthChange(clamped);
            } else {
              this.internalShellWidthPx = clamped;
              m.redraw();
            }
          },
        }),
        overlay,
      ),
    );
  }

  oncreate({dom}: m.VnodeDOM<TimelineAttrs>) {
    this.dom = dom;
  }

  onupdate({dom}: m.VnodeDOM<TimelineAttrs>) {
    this.dom = dom;
  }
}
