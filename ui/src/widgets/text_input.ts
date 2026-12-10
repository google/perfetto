// Copyright (C) 2023 The Android Open Source Project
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

import './text_input.scss';
import m from 'mithril';
import {isEmptyVnodes} from '../base/mithril_utils';
import type {HTMLInputAttrs} from './common';
import {Icon} from './icon'; // Import Icon component

export type TextInputAttrs = HTMLInputAttrs & {
  // Whether the input should autofocus when it is created.
  readonly autofocus?: boolean;
  // Optional icon to display on the left of the text field.
  readonly leftIcon?: string;
  // Optional content (e.g. clear or toggle buttons) to display on the right
  // inside the text field.
  readonly rightContent?: m.Children;
  // Callback fired when the input value changes (on every keystroke).
  readonly onInput?: (value: string) => void;
  // Callback fired when the input loses focus or enter is pressed.
  readonly onChange?: (value: string) => void;
};

export class TextInput implements m.ClassComponent<TextInputAttrs> {
  oncreate(vnode: m.CVnodeDOM<TextInputAttrs>) {
    if (vnode.attrs.autofocus) {
      // Focus the actual input element inside the wrapper
      const inputElement = vnode.dom.querySelector('input');
      if (inputElement) {
        inputElement.focus();
      }
    }
  }

  view({attrs}: m.CVnode<TextInputAttrs>) {
    const {
      leftIcon,
      rightContent,
      className,
      style,
      onInput,
      onChange,
      ...inputAttrs
    } = attrs;

    return m(
      '.pf-text-input',
      {
        className,
        style,
      },
      leftIcon &&
        m(Icon, {icon: leftIcon, className: 'pf-text-input__left-icon'}),
      m('input.pf-text-input__input', {
        ...inputAttrs,
        oninput: onInput
          ? (e: InputEvent) => {
              inputAttrs.oninput?.(e);
              const target = e.target as HTMLInputElement;
              onInput(target.value);
            }
          : inputAttrs.oninput,
        onchange: onChange
          ? (e: InputEvent) => {
              inputAttrs.onchange?.(e);
              const target = e.target as HTMLInputElement;
              onChange(target.value);
            }
          : inputAttrs.onchange,
      }),
      !isEmptyVnodes(rightContent) && m('.pf-text-input__right', rightContent),
    );
  }
}
