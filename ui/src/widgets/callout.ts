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

import './callout.scss';
import m from 'mithril';
import {classForIntent, type HTMLAttrs, Intent} from './common';
import {Button} from './button';
import {Icon} from './icon';
import {classNames} from '../base/classnames';

interface CalloutAttrs extends HTMLAttrs {
  // An icon to show to the left of the callout content.
  readonly icon?: string;

  // Optional title shown above the main content.
  readonly title?: string;

  // Color the callout by specifying an intent.
  readonly intent?: Intent;

  // Adds a close button to the callout.
  readonly dismissible?: boolean;

  // A callback to be invoked when the callout's close button is clicked.
  readonly onDismiss?: () => void;
}

export class Callout implements m.ClassComponent<CalloutAttrs> {
  view({attrs, children}: m.CVnode<CalloutAttrs>) {
    const {
      icon,
      title,
      intent = Intent.None,
      className,
      dismissible = false,
      onDismiss,
      ...htmlAttrs
    } = attrs;

    return m(
      '.pf-callout',
      {
        className: classNames(classForIntent(intent), className),
        ...htmlAttrs,
      },
      icon && m('span.pf-callout__icon', m(Icon, {icon})),
      m(
        '.pf-callout__body',
        title && m('.pf-callout__title', title),
        m('.pf-callout__content', children),
      ),
      dismissible &&
        m(Button, {
          className: 'pf-callout__dismiss',
          icon: 'close',
          onclick: onDismiss,
          title: 'Dismiss callout',
        }),
    );
  }
}
