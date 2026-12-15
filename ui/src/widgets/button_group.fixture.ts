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

// Component harness fixtures for ButtonGroup. Only bundled into the component
// harness (ui/build --enable-component-harness), never shipped.

import m from 'mithril';
import {Icons} from '../base/semantic_icons';
import {
  type FixtureArgs,
  type FixtureModule,
  record,
} from '../component_harness/registry';
import {Button, ButtonGroup, ButtonVariant} from './button';
import {Intent} from './common';
import {MenuDivider, MenuItem, PopupMenu} from './menu';
import {PopupPosition} from './popup';
import {Select} from './select';
import {Inline, Stack} from './stack';

interface GroupOpts {
  readonly variant: ButtonVariant;
  readonly intent: Intent;
}

function parseVariant(arg: string | undefined): ButtonVariant {
  const lower = arg?.toLowerCase();
  return (
    Object.values(ButtonVariant).find((v) => v.toLowerCase() === lower) ??
    ButtonVariant.Outlined
  );
}

function parseIntent(arg: string | undefined): Intent {
  const lower = arg?.toLowerCase();
  return (
    Object.values(Intent).find((i) => i.toLowerCase() === lower) ?? Intent.None
  );
}

function withControls(
  args: FixtureArgs,
  renderGroup: (opts: GroupOpts) => m.Children,
): m.Component {
  let variant = parseVariant(args.variant);
  let intent = parseIntent(args.intent);
  return {
    view: () =>
      m(
        Stack,
        {spacing: 'large', style: {width: 'fit-content'}},
        m(Inline, {spacing: 'medium'}, [
          m('label', [
            'Variant ',
            m(
              Select,
              {
                value: variant,
                onchange: (e: Event) => {
                  variant = (e.target as HTMLSelectElement)
                    .value as ButtonVariant;
                  record({variant});
                },
              },
              Object.values(ButtonVariant).map((v) =>
                m('option', {value: v, selected: v === variant}, v),
              ),
            ),
          ]),
          m('label', [
            'Intent ',
            m(
              Select,
              {
                value: intent,
                onchange: (e: Event) => {
                  intent = (e.target as HTMLSelectElement).value as Intent;
                  record({intent});
                },
              },
              Object.values(Intent).map((i) =>
                m('option', {value: i, selected: i === intent}, i),
              ),
            ),
          ]),
        ]),
        m('', {style: {width: 'fit-content'}}, renderGroup({variant, intent})),
      ),
  };
}

export default {
  // Three normal buttons in a row.
  default: (args: FixtureArgs) => {
    let selected = 'one';
    return withControls(args, ({variant, intent}) =>
      m(ButtonGroup, [
        m(Button, {
          label: 'One',
          variant,
          intent,
          active: selected === 'one',
          onclick: () => {
            selected = 'one';
            record({selected});
          },
        }),
        m(Button, {
          label: 'Two',
          variant,
          intent,
          active: selected === 'two',
          onclick: () => {
            selected = 'two';
            record({selected});
          },
        }),
        m(Button, {
          label: 'Three',
          variant,
          intent,
          active: selected === 'three',
          onclick: () => {
            selected = 'three';
            record({selected});
          },
        }),
      ]),
    );
  },

  // Split button: labelled primary action on the left, icon-only dropdown with
  // a PopupMenu on the right.
  split_button: (args: FixtureArgs) =>
    withControls(args, ({variant, intent}) =>
      m(ButtonGroup, [
        m(Button, {
          label: 'Save',
          icon: Icons.Save,
          variant,
          intent,
          onclick: () => record('save'),
        }),
        m(
          PopupMenu,
          {
            position: PopupPosition.BottomEnd,
            trigger: m(Button, {
              icon: Icons.ContextMenu,
              variant,
              intent,
            }),
          },
          m(MenuItem, {
            label: 'Save as…',
            icon: Icons.Save,
            onclick: () => record('saveAs'),
          }),
          m(MenuItem, {
            label: 'Download',
            icon: Icons.Download,
            onclick: () => record('download'),
          }),
          m(MenuDivider),
          m(MenuItem, {
            label: 'Delete',
            icon: Icons.Delete,
            onclick: () => record('delete'),
          }),
        ),
      ]),
    ),

  // Three buttons in a row with tooltips on all buttons.
  with_tooltips: (args: FixtureArgs) =>
    withControls(args, ({variant, intent}) =>
      m(ButtonGroup, [
        m(Button, {
          label: 'Undo',
          icon: Icons.Undo,
          variant,
          intent,
          tooltip: 'Undo the last action',
          onclick: () => record('undo'),
        }),
        m(Button, {
          label: 'Redo',
          icon: Icons.Redo,
          variant,
          intent,
          tooltip: 'Redo the undone action',
          onclick: () => record('redo'),
        }),
        m(Button, {
          label: 'Reset',
          icon: Icons.ResetState,
          variant,
          intent,
          tooltip: 'Reset back to defaults',
          onclick: () => record('reset'),
        }),
      ]),
    ),
} satisfies FixtureModule;
