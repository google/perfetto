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

// Component harness fixtures for Popup. Only bundled into the component
// harness (ui/build --enable-component-harness), never shipped.

import m from 'mithril';
import type {FixtureModule} from '../component_harness/registry';
import {Button, ButtonVariant} from './button';
import {Intent} from './common';
import {HelpTooltip} from './help_tooltip';
import {Icon} from './icon';
import {OverlayContainer} from './overlay_container';
import {Popup, PopupPosition} from './popup';
import {Stack} from './stack';
import {TextInput} from './text_input';

const POPUP_CONTENT =
  'Lorem ipsum dolor sit amet, consectetur adipiscing elit, sed do eiusmod ' +
  'tempor incididunt ut labore et dolore magna aliqua.';

function openPopup(): m.Children {
  return m(
    Popup,
    {
      trigger: m(Button, {label: 'Trigger'}),
      isOpen: true,
      position: PopupPosition.Right,
    },
    m('', {style: {maxWidth: '240px'}}, POPUP_CONTENT),
  );
}

function renderTallContent(): m.Children {
  return m(
    'div',
    {style: {width: '220px'}},
    Array.from({length: 60}, (_, i) =>
      m(
        'div',
        {
          style: {
            padding: '6px 8px',
            borderBottom: '1px solid var(--pf-color-border)',
          },
        },
        `Item ${i + 1}`,
      ),
    ),
  );
}

export default {
  // An open popup whose trigger lives in a scroll box (.scroll-container).
  // The box starts scrolled to the middle with the trigger in view, so it can
  // be scrolled out of view in either direction.
  scroll_container: () => ({
    view: () =>
      m(
        '.scroll-container',
        {
          style: {
            height: '200px',
            width: '300px',
            overflow: 'auto',
            border: '1px solid var(--pf-color-border)',
          },
          oncreate: ({dom}: m.VnodeDOM) => {
            dom.scrollTop = (dom.scrollHeight - dom.clientHeight) / 2;
          },
        },
        m('', {style: {padding: '400px 16px'}}, openPopup()),
      ),
  }),

  // An open popup whose trigger lives in a container (.trigger-container)
  // that the 'Toggle container' button hides with display:none. The toggle
  // goes through mithril (as it would in the app), so the popup gets redrawn.
  hideable_container: () => {
    let hidden = false;
    return {
      view: () =>
        m('', [
          m(Button, {
            label: 'Toggle container',
            onclick: () => (hidden = !hidden),
          }),
          m(
            '.trigger-container',
            {
              style: {
                display: hidden ? 'none' : 'block',
                marginTop: '8px',
                padding: '16px',
                border: '1px solid var(--pf-color-border)',
              },
            },
            openPopup(),
          ),
        ]),
    };
  },

  // Single-line text popups (without and with descenders).
  text_single_line: () => ({
    view: () =>
      m(
        '',
        {style: {padding: '48px 32px', display: 'flex', gap: '260px'}},
        m(
          Popup,
          {
            trigger: m(Button, {label: 'No descenders'}),
            isOpen: true,
            position: PopupPosition.Right,
          },
          'Redo the undone action',
        ),
        m(
          Popup,
          {
            trigger: m(Button, {label: 'With descenders'}),
            isOpen: true,
            position: PopupPosition.Right,
          },
          'Copy & paste query (gpqy)',
        ),
      ),
  }),

  // Multiline paragraph popup showing trimmed outer edges and inner leading.
  text_multiline: () => ({
    view: () =>
      m(
        '',
        {style: {padding: '64px 32px'}},
        m(
          Popup,
          {
            trigger: m(Button, {label: 'Multiline'}),
            isOpen: true,
            position: PopupPosition.Right,
          },
          m('', {style: {maxWidth: '240px'}}, POPUP_CONTENT),
        ),
      ),
  }),

  // Popup containing inline text paired with Material icons.
  text_with_icons: () => ({
    view: () =>
      m(
        '',
        {style: {padding: '48px 32px'}},
        m(
          Popup,
          {
            trigger: m(Button, {label: 'With icons'}),
            isOpen: true,
            position: PopupPosition.Right,
          },
          [
            m(Icon, {icon: 'info'}),
            ' Click ',
            m(Icon, {icon: 'settings'}),
            ' settings to configure.',
          ],
        ),
      ),
  }),

  // Popup holding non-textual block/flex controls (symmetric padding).
  non_textual: () => ({
    view: () =>
      m(
        '',
        {style: {padding: '48px 32px'}},
        m(
          Popup,
          {
            trigger: m(Button, {label: 'Controls'}),
            isOpen: true,
            position: PopupPosition.Right,
          },
          m(Stack, {spacing: 'small'}, [
            m(TextInput, {placeholder: 'Track name...'}),
            m(Stack, {orientation: 'horizontal', spacing: 'small'}, [
              m(Button, {
                label: 'Apply',
                intent: Intent.Primary,
                variant: ButtonVariant.Filled,
              }),
              m(Button, {label: 'Cancel'}),
            ]),
          ]),
        ),
      ),
  }),

  // Mixed font sizes, inline icons, buttons, and HelpTooltip sharing a baseline.
  baseline_alignment: () => ({
    view: () =>
      m(
        '',
        {
          style: {
            padding: '48px 32px',
            display: 'flex',
            flexDirection: 'column',
            gap: '24px',
          },
        },
        [
          m(
            'div',
            {style: {display: 'flex', alignItems: 'baseline', gap: '10px'}},
            [
              m('span', {style: {fontSize: '20px', fontWeight: 500}}, [
                m(Icon, {icon: 'memory'}),
                ' Heading',
              ]),
              m('span', {style: {fontSize: '14px'}}, [
                m(Icon, {icon: 'info'}),
                ' Body text',
              ]),
              m(Button, {
                label: 'Action',
                icon: 'play_arrow',
                variant: ButtonVariant.Outlined,
              }),
              m(Button, {
                label: 'Plain',
                variant: ButtonVariant.Outlined,
              }),
              m(Button, {
                icon: 'settings',
                variant: ButtonVariant.Outlined,
              }),
              m(
                'span',
                {
                  style: {
                    fontSize: '12px',
                    color: 'var(--pf-color-text-muted)',
                  },
                },
                ['Caption ', m(HelpTooltip, 'Help text')],
              ),
            ],
          ),
          m('div', {style: {fontSize: '14px', lineHeight: 1.5}}, [
            'Inline prose with ',
            m(Icon, {icon: 'warning'}),
            ' icons, ',
            m(Icon, {icon: 'check_circle'}),
            ' checks, and a ',
            m(Button, {label: 'compact', icon: 'edit', compact: true}),
            ' button on one baseline.',
          ]),
        ],
      ),
  }),

  // A really tall popup whose content overflows the viewport vertically.
  tall_overflow: () => ({
    view: () =>
      m(
        '',
        {style: {padding: '24px'}},
        m(
          Popup,
          {
            trigger: m(Button, {label: 'Tall popup trigger'}),
            isOpen: true,
            position: PopupPosition.Bottom,
          },
          renderTallContent(),
        ),
      ),
  }),

  // A bounded OverlayContainer containing a really tall popup that overflows.
  overlay_container_overflow: () => ({
    view: () =>
      m(
        'div',
        {
          style: {
            width: '400px',
            height: '300px',
            border: '1px solid var(--pf-color-border)',
            position: 'relative',
          },
        },
        m(
          OverlayContainer,
          {fillHeight: true},
          m(
            '',
            {style: {padding: '24px'}},
            m(
              Popup,
              {
                trigger: m(Button, {label: 'Overlay popup trigger'}),
                isOpen: true,
                position: PopupPosition.Bottom,
              },
              renderTallContent(),
            ),
          ),
        ),
      ),
  }),

  // A really tall popup placed upward (Top) that overflows the viewport.
  tall_overflow_top: () => ({
    view: () =>
      m(
        '',
        {
          style: {
            display: 'flex',
            alignItems: 'flex-end',
            height: '100vh',
            boxSizing: 'border-box',
            padding: '24px',
          },
        },
        m(
          Popup,
          {
            trigger: m(Button, {label: 'Tall popup trigger'}),
            isOpen: true,
            position: PopupPosition.Top,
          },
          renderTallContent(),
        ),
      ),
  }),

  // A really tall popup placed horizontally (Right) that overflows vertically.
  tall_overflow_horizontal: () => ({
    view: () =>
      m(
        '',
        {style: {padding: '24px'}},
        m(
          Popup,
          {
            trigger: m(Button, {label: 'Tall popup trigger'}),
            isOpen: true,
            position: PopupPosition.Right,
          },
          renderTallContent(),
        ),
      ),
  }),

  // A bounded OverlayContainer containing a really tall popup placed
  // horizontally (Right) that overflows vertically.
  overlay_container_overflow_horizontal: () => ({
    view: () =>
      m(
        'div',
        {
          style: {
            width: '480px',
            height: '300px',
            border: '1px solid var(--pf-color-border)',
            position: 'relative',
          },
        },
        m(
          OverlayContainer,
          {fillHeight: true},
          m(
            '',
            {style: {padding: '24px'}},
            m(
              Popup,
              {
                trigger: m(Button, {label: 'Overlay popup trigger'}),
                isOpen: true,
                position: PopupPosition.Right,
              },
              renderTallContent(),
            ),
          ),
        ),
      ),
  }),
} satisfies FixtureModule;
