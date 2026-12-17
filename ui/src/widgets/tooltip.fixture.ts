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

// Component harness fixtures for Tooltip. Only bundled into the component
// harness (ui/build --enable-component-harness), never shipped.

import m from 'mithril';
import type {FixtureModule} from '../component_harness/registry';
import {Button, ButtonGroup, ButtonVariant} from './button';
import {HelpTooltip} from './help_tooltip';
import {HotkeyGlyphs} from './hotkey_glyphs';
import {Icon} from './icon';
import {PopupPosition} from './popup';
import {Tooltip} from './tooltip';

const LONG_TEXT =
  'Lorem ipsum dolor sit amet, consectetur adipiscing elit, sed do eiusmod ' +
  'tempor incididunt ut labore et dolore magna aliqua.';

export default {
  // Single-line tooltips (with and without descenders). Hover to open.
  text_single_line: () => ({
    view: () =>
      m(
        '',
        {style: {padding: '64px 32px', display: 'flex', gap: '16px'}},
        m(
          Tooltip,
          {
            trigger: m(Button, {label: 'No descenders'}),
            position: PopupPosition.Top,
            showDelayMs: 0,
          },
          'Redo the undone action',
        ),
        m(
          Tooltip,
          {
            trigger: m(Button, {label: 'With descenders'}),
            position: PopupPosition.Top,
            showDelayMs: 0,
          },
          'Copy & paste query (gpqy)',
        ),
      ),
  }),

  // Multiline wrapping tooltip text.
  text_multiline: () => ({
    view: () =>
      m(
        '',
        {style: {padding: '96px 32px'}},
        m(
          Tooltip,
          {
            trigger: m(Button, {label: 'Hover for multiline'}),
            position: PopupPosition.Top,
            showDelayMs: 0,
          },
          LONG_TEXT,
        ),
      ),
  }),

  // Rich tooltip with inline icon and hotkey glyph.
  rich_content: () => ({
    view: () =>
      m(
        '',
        {style: {padding: '64px 32px', display: 'flex', gap: '16px'}},
        m(
          Tooltip,
          {
            trigger: m(Button, {label: 'With icon'}),
            position: PopupPosition.Top,
            showDelayMs: 0,
          },
          [m(Icon, {icon: 'info'}), ' Opens trace details'],
        ),
        m(
          Tooltip,
          {
            trigger: m(Button, {label: 'With hotkey'}),
            position: PopupPosition.Top,
            showDelayMs: 0,
          },
          ['Run query ', m(HotkeyGlyphs, {hotkey: 'Mod+Enter'})],
        ),
      ),
  }),

  // Button built-in tooltips (12px font size, including compact & icon-only).
  button_tooltips: () => ({
    view: () =>
      m(
        '',
        {
          style: {
            padding: '64px 32px',
            display: 'flex',
            alignItems: 'baseline',
            gap: '16px',
          },
        },
        m(ButtonGroup, [
          m(Button, {
            label: 'Undo',
            icon: 'undo',
            tooltip: 'Undo the last action',
          }),
          m(Button, {
            label: 'Redo',
            icon: 'redo',
            tooltip: 'Redo the undone action',
          }),
          m(Button, {
            icon: 'content_copy',
            tooltip: 'Copy query (gpqy)',
          }),
        ]),
        m(Button, {
          icon: 'settings',
          compact: true,
          variant: ButtonVariant.Outlined,
          tooltip: 'Open settings',
        }),
      ),
  }),

  // HelpTooltip inline next to labels of different font sizes.
  help_tooltip: () => ({
    view: () =>
      m(
        '',
        {
          style: {
            padding: '80px 32px',
            display: 'flex',
            flexDirection: 'column',
            gap: '16px',
          },
        },
        m('div', {style: {fontSize: '18px', fontWeight: 500}}, [
          'Section heading ',
          m(HelpTooltip, 'Short explanation of this section.'),
        ]),
        m('div', {style: {fontSize: '12px', textTransform: 'uppercase'}}, [
          'Billboard label ',
          m(HelpTooltip, [
            m('p', 'First paragraph describing the metric.'),
            m('p', 'Second paragraph with extra detail.'),
          ]),
        ]),
      ),
  }),

  // Triggers demonstrating all four cardinal placements.
  positions: () => ({
    view: () =>
      m(
        '',
        {
          style: {
            padding: '80px 140px',
            display: 'flex',
            gap: '16px',
          },
        },
        [
          PopupPosition.Top,
          PopupPosition.Bottom,
          PopupPosition.Left,
          PopupPosition.Right,
        ].map((position) =>
          m(
            Tooltip,
            {
              trigger: m(Button, {label: position}),
              position,
              showDelayMs: 0,
            },
            `Tooltip (${position})`,
          ),
        ),
      ),
  }),
} satisfies FixtureModule;
