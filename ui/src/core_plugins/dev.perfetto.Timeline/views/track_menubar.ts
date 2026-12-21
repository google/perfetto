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

import './track_menubar.scss';
import m from 'mithril';
import {classNames} from '../../../base/classnames';
import {ButtonBar} from '../../../widgets/button';

export interface TrackMenubarAttrs {
  readonly className?: string;

  // Optional leading slot (e.g. a collapse chevron button). When omitted, a
  // narrow spacer keeps titles aligned with collapsible rows.
  readonly leading?: m.Children;

  // Optional trailing slot (e.g. action buttons and TrackCrashButton). Wrapped
  // in a ButtonBar that stops click propagation so clicks do not trigger the
  // parent track shell's click handler.
  readonly trailing?: m.Children;

  // Optional subtitle rendered underneath the title row.
  readonly subtitle?: string;
}

/**
 * Pure slot-based header row rendered inside a track shell. Pass the title
 * (typically `m('.pf-track__title', label)`) and any inline chips as children.
 */
export class TrackMenubar implements m.ClassComponent<TrackMenubarAttrs> {
  view({attrs, children}: m.CVnode<TrackMenubarAttrs>): m.Children {
    const {className, leading, trailing, subtitle} = attrs;
    const hasLeading =
      leading !== undefined && leading !== null && leading !== false;

    return m(
      '.pf-track__menubar',
      {className: classNames(className)},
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
    );
  }
}
