// Copyright (C) 2025 The Android Open Source Project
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

import './statusbar.scss';
import m from 'mithril';
import {featureFlags} from '../core/feature_flags';
import {Button, ButtonVariant} from '../widgets/button';
import {Popup, PopupPosition} from '../widgets/popup';
import {TaskStatus} from './task_status';
import type {App} from '../public/app';
import {OWNER_ATTRIBUTE, withOwner} from '../base/owner_attribute';
import {CORE_OWNER, getOwner} from '../core/ownership';

const SHOW_TASK_TRACKER_FLAG = featureFlags.register({
  id: 'showTaskTracker',
  name: 'Show task tracker',
  description: 'Show the task tracker widget in the status bar',
  defaultValue: false,
});

/**
 * A persistent status bar component typically rendered at the bottom of the UI.
 */
export function renderStatusBar(app: App): m.Children {
  return m(
    '.pf-statusbar',
    {[OWNER_ATTRIBUTE]: CORE_OWNER},
    SHOW_TASK_TRACKER_FLAG.get() && m(TaskStatus, {app}),
    app.trace?.statusbar.statusBarItems.map((item) => {
      const {icon, label, intent, onclick} = item.renderItem();
      const popupContent = item.popupContent?.();
      const itemContent = m(Button, {
        label,
        icon,
        intent,
        onclick,
        variant: ButtonVariant.Filled,
      });
      // Each item gets a wrapper that names its owner.
      return withOwner(
        getOwner(item),
        Boolean(popupContent)
          ? m(
              Popup,
              {
                position: PopupPosition.Top,
                trigger: itemContent,
              },
              popupContent,
            )
          : itemContent,
        item.feature,
      );
    }),
  );
}
