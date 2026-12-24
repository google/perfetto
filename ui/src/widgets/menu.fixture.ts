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

// Component harness fixtures for PopupMenu. Only bundled into the component
// harness (ui/build --enable-component-harness), never shipped.

import m from 'mithril';
import type {FixtureModule} from '../component_harness/registry';
import {Button} from './button';
import {MenuItem, PopupMenu} from './menu';
import {PopupPosition} from './popup';

function renderTallMenuItems(prefix = 'Item'): m.Children {
  return Array.from({length: 60}, (_, i) =>
    m(MenuItem, {label: `${prefix} ${i + 1}`}),
  );
}

export default {
  // A really tall PopupMenu placed vertically (Bottom) that overflows the viewport.
  tall_overflow: () => ({
    view: () =>
      m(
        '',
        {style: {padding: '24px'}},
        m(
          PopupMenu,
          {
            trigger: m(Button, {label: 'Tall menu trigger'}),
            isOpen: true,
            position: PopupPosition.Bottom,
          },
          renderTallMenuItems(),
        ),
      ),
  }),

  // A really tall PopupMenu placed horizontally (Right) that overflows the viewport.
  tall_overflow_horizontal: () => ({
    view: () =>
      m(
        '',
        {style: {padding: '24px'}},
        m(
          PopupMenu,
          {
            trigger: m(Button, {label: 'Tall menu trigger'}),
            isOpen: true,
            position: PopupPosition.Right,
          },
          renderTallMenuItems(),
        ),
      ),
  }),

  // A PopupMenu with a really tall nested submenu (mirrors the timezone menu).
  nested_submenu_overflow: () => ({
    view: () =>
      m(
        '',
        {style: {padding: '24px'}},
        m(
          PopupMenu,
          {
            trigger: m(Button, {label: 'Parent menu trigger'}),
            isOpen: true,
            position: PopupPosition.Bottom,
          },
          m(MenuItem, {label: 'First action'}),
          m(
            MenuItem,
            {label: 'More options'},
            renderTallMenuItems('Submenu item'),
          ),
          m(MenuItem, {label: 'Last action'}),
        ),
      ),
  }),

  // A PopupMenu anchored near the bottom of the viewport with a tall nested
  // submenu (mirrors Start time -> Time format -> Custom in the details panel).
  nested_submenu_overflow_bottom: () => ({
    view: () =>
      m(
        '',
        {
          style: {
            display: 'flex',
            alignItems: 'flex-end',
            height: '100vh',
            boxSizing: 'border-box',
            padding: '24px 24px 140px',
          },
        },
        m(
          PopupMenu,
          {
            trigger: m(Button, {label: 'Parent menu trigger'}),
            isOpen: true,
            position: PopupPosition.Bottom,
          },
          m(MenuItem, {label: 'First action'}),
          m(
            MenuItem,
            {label: 'More options'},
            renderTallMenuItems('Submenu item'),
          ),
          m(MenuItem, {label: 'Last action'}),
        ),
      ),
  }),
} satisfies FixtureModule;
