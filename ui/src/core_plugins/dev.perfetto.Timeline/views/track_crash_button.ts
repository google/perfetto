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

import './track_crash_button.scss';
import m from 'mithril';
import {Icons} from '../../../base/semantic_icons';
import {Button, ButtonVariant} from '../../../widgets/button';
import {Intent} from '../../../widgets/common';
import {Popup} from '../../../widgets/popup';

export interface TrackCrashButtonAttrs {
  readonly error: Error;
  readonly pluginId?: string;
}

export class TrackCrashButton implements m.ClassComponent<TrackCrashButtonAttrs> {
  view({attrs}: m.CVnode<TrackCrashButtonAttrs>): m.Children {
    const {error, pluginId} = attrs;
    return m(
      Popup,
      {
        trigger: m(Button, {
          icon: Icons.Crashed,
          compact: true,
        }),
      },
      m(
        '.pf-track__crash-popup',
        m('span', 'This track has crashed.'),
        pluginId !== undefined &&
          pluginId !== '' &&
          m('span', `Owning plugin: ${pluginId}`),
        m(Button, {
          label: 'View & Report Crash',
          intent: Intent.Primary,
          variant: ButtonVariant.Filled,
          className: Popup.DISMISS_POPUP_GROUP_CLASS,
          onclick: () => {
            throw error;
          },
        }),
      ),
    );
  }
}
