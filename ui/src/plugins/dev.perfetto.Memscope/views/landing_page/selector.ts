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

import './selector.scss';
import m from 'mithril';
import {classNames} from '../../../../base/classnames';
import {
  classForIntent,
  type HTMLAttrs,
  type HTMLButtonAttrs,
  Intent,
} from '../../../../widgets/common';
import {Icon} from '../../../../widgets/icon';

export interface SelectorAttrs extends HTMLAttrs {
  // Optional intent accent applied to the outer border, internal dividers, and
  // any Selector.Label inside. Defaults to Intent.None.
  readonly intent?: Intent;
}

// Composable segmented header control. Compose from `Selector.Label`,
// `Selector.Value`, `Selector.Trigger` (a clickable wrapper around label +
// value for `PopupMenu`), and `Selector.Button` (which can also be rendered
// standalone outside `Selector`).
//
// Example:
//   m(
//     Selector,
//     {intent: Intent.Primary},
//     m(
//       PopupMenu,
//       {
//         trigger: m(
//           Selector.Trigger,
//           m(Selector.Label, 'Baseline'),
//           m(Selector.Value, {rightIcon: 'keyboard_arrow_down'}, '#1'),
//         ),
//       },
//       menuItems,
//     ),
//     m(Selector.Button, {icon: Icons.Close, onclick: onRemove}),
//   );
export class Selector implements m.ClassComponent<SelectorAttrs> {
  view({attrs, children}: m.CVnode<SelectorAttrs>): m.Children {
    const {intent = Intent.None, className, ...htmlAttrs} = attrs;
    return m(
      '.pf-memscope-selector',
      {
        ...htmlAttrs,
        className: classNames(classForIntent(intent), className),
      },
      children,
    );
  }
}

export namespace Selector {
  export interface LabelAttrs extends HTMLAttrs {}

  // Compact uppercase label segment inside a Selector.
  export class Label implements m.ClassComponent<LabelAttrs> {
    view({attrs, children}: m.CVnode<LabelAttrs>): m.Children {
      const {className, ...htmlAttrs} = attrs;
      return m(
        'span.pf-memscope-selector__segment.pf-memscope-selector__label',
        {...htmlAttrs, className},
        children,
      );
    }
  }

  export interface TriggerAttrs extends HTMLButtonAttrs {
    // Highlighted active/pressed state (e.g. set by `PopupMenu`).
    readonly active?: boolean;
  }

  // Clickable trigger segment wrapping `Selector.Label` + `Selector.Value` so
  // the entire label and value area opens a `PopupMenu` while keeping sibling
  // `Selector.Button` controls (e.g. a trailing close button) independent.
  export class Trigger implements m.ClassComponent<TriggerAttrs> {
    view({attrs, children}: m.CVnode<TriggerAttrs>): m.Children {
      const {active, className, type = 'button', ...htmlAttrs} = attrs;
      return m(
        'button',
        {
          ...htmlAttrs,
          type,
          className: classNames(
            'pf-memscope-selector__segment',
            'pf-memscope-selector__trigger',
            active && 'pf-active',
            className,
          ),
        },
        children,
      );
    }
  }

  export interface ValueAttrs extends HTMLAttrs {
    // Optional trailing icon (e.g. 'keyboard_arrow_down').
    readonly rightIcon?: string;
  }

  // Value segment inside a Selector.
  export class Value implements m.ClassComponent<ValueAttrs> {
    view({attrs, children}: m.CVnode<ValueAttrs>): m.Children {
      const {rightIcon, className, ...htmlAttrs} = attrs;

      const classes = classNames(
        'pf-memscope-selector__segment',
        'pf-memscope-selector__value',
        className,
      );

      return m('span', {...htmlAttrs, className: classes}, [
        children,
        rightIcon !== undefined &&
          m(Icon, {
            icon: rightIcon,
            className: 'pf-memscope-selector__right-icon',
          }),
      ]);
    }
  }

  export interface ButtonAttrs extends HTMLButtonAttrs {
    // Optional leading icon.
    readonly icon?: string;
    // Optional uppercase button label.
    readonly label?: string;
    // Optional trailing icon.
    readonly rightIcon?: string;
    // Quieter visual treatment for secondary standalone actions (transparent
    // background and subtle border until hovered/active).
    readonly muted?: boolean;
    // Highlighted active/pressed state (e.g. set by `PopupMenu`).
    readonly active?: boolean;
  }

  // Action button usable both as a segment inside a Selector (e.g. a trailing
  // close button) and standalone on the header bar (e.g. the Compare button).
  export class Button implements m.ClassComponent<ButtonAttrs> {
    view({attrs}: m.CVnode<ButtonAttrs>): m.Children {
      const {
        icon,
        label,
        rightIcon,
        muted = false,
        active,
        className,
        type = 'button',
        ...htmlAttrs
      } = attrs;
      const iconOnly = label === undefined && rightIcon === undefined;

      return m(
        'button',
        {
          ...htmlAttrs,
          type,
          className: classNames(
            'pf-memscope-selector__segment',
            'pf-memscope-selector__button',
            iconOnly && 'pf-memscope-selector__button--icon-only',
            muted && 'pf-memscope-selector__button--muted',
            active && 'pf-active',
            className,
          ),
        },
        [
          icon !== undefined &&
            m(Icon, {icon, className: 'pf-memscope-selector__button-icon'}),
          label !== undefined &&
            m('span.pf-memscope-selector__button-label', label),
          rightIcon !== undefined &&
            m(Icon, {
              icon: rightIcon,
              className: 'pf-memscope-selector__button-icon',
            }),
        ],
      );
    }
  }
}
