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

import m from 'mithril';
import {Icons} from '../base/semantic_icons';
import {Icon} from './icon';
import {Tooltip} from './tooltip';
import './help_tooltip.scss';
import {classNames} from '../base/classnames';

export interface HelpTooltipAttrs {
  // Optional class name.
  readonly className?: string;
}

// A small filled question-mark icon that reveals `content` in a tooltip.
// Used for section/billboard help text so the visible layout stays terse.
export const HelpTooltip: m.Component<HelpTooltipAttrs> = {
  view({attrs, children}: m.Vnode<HelpTooltipAttrs>) {
    const {className} = attrs;
    return m(
      Tooltip,
      {
        showDelayMs: 0,
        trigger: m(Icon, {
          className: classNames('pf-help-tooltip', className),
          icon: Icons.Help,
        }),
      },
      m('.pf-help-tooltip__content', children),
    );
  },
};
