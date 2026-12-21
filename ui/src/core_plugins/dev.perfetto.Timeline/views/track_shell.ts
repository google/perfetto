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

import './track_shell.scss';
import m from 'mithril';
import {classNames} from '../../../base/classnames';
import {ButtonBar} from '../../../widgets/button';
import type {HTMLAttrs} from '../../../widgets/common';

export interface TrackShellAttrs extends HTMLAttrs {
  // Optional leading slot inside the sticky menubar (e.g. a collapse chevron).
  // When omitted, a narrow spacer keeps titles aligned with collapsible rows.
  readonly leading?: m.Children;

  // Optional trailing slot inside the sticky menubar (e.g. action buttons and
  // TrackCrashButton). Wrapped in a ButtonBar that stops click propagation so
  // clicks do not trigger the shell's `onclick` handler.
  readonly trailing?: m.Children;

  // Optional subtitle rendered underneath the title row inside the menubar.
  readonly subtitle?: string;

  // Optional extra content rendered below the sticky menubar inside the shell.
  readonly body?: m.Children;

  // Visual shell state modifiers.
  readonly clickable?: boolean;
  readonly highlight?: boolean;
  readonly selected?: boolean;

  // Typed drag-and-drop attributes forwarded onto `.pf-track__shell` alongside
  // all other HTMLAttrs.
  readonly draggable?: boolean;
  readonly ondragstart?: (e: DragEvent) => void;
  readonly ondragover?: (e: DragEvent) => void;
  readonly ondragleave?: (e: DragEvent) => void;
  readonly ondrop?: (e: DragEvent) => void;
}

/**
 * Pure, slot-based left-hand shell cell for a track row (`.pf-track__shell`).
 * Pass the title (typically `m('.pf-track__title', label)`) and any inline
 * chips as children. All standard HTML and drag-and-drop attributes are
 * forwarded directly onto the root `.pf-track__shell` element.
 */
export class TrackShell implements m.ClassComponent<TrackShellAttrs> {
  view({attrs, children}: m.CVnode<TrackShellAttrs>): m.Children {
    const {
      className,
      leading,
      trailing,
      subtitle,
      body,
      clickable,
      highlight,
      selected,
      ...htmlAttrs
    } = attrs;
    const hasLeading =
      leading !== undefined && leading !== null && leading !== false;

    return m(
      '.pf-track__shell',
      {
        ...htmlAttrs,
        className: classNames(
          clickable && 'pf-track__shell--clickable',
          highlight && 'pf-track__shell--highlight',
          selected && 'pf-track__shell--selected',
          className,
        ),
      },
      m(
        '.pf-track__menubar',
        hasLeading ? leading : m('.pf-track__title-spacer'),
        m('.pf-track__title-row', children),
        m(
          ButtonBar,
          {
            className: 'pf-track__buttons',
            // Block button clicks from hitting the shell's onclick handler.
            onclick: (e: MouseEvent) => e.stopPropagation(),
          },
          trailing,
        ),
        subtitle !== undefined &&
          subtitle !== '' &&
          m('.pf-track__subtitle', {title: subtitle}, subtitle),
      ),
      body,
    );
  }
}
