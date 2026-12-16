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

// Component harness fixtures for TrackShell. Only bundled into the component
// harness (ui/build --enable-component-harness), never shipped.

import m from 'mithril';
import {
  type FixtureArgs,
  type FixtureModule,
  record,
} from '../../component_harness/registry';
import {Button} from '../../widgets/button';
import {TrackShell, type TrackShellAttrs} from './track_shell';

function dummyButtons(): m.Children {
  return [
    m(Button, {
      icon: 'push_pin',
      compact: true,
      onclick: () => record('pin'),
    }),
    m(Button, {
      icon: 'more_vert',
      compact: true,
      onclick: () => record('menu'),
    }),
  ];
}

function wrap(args: FixtureArgs, content: () => m.Children): m.Component {
  return {
    view: () =>
      m(
        '',
        {
          style: {
            width: args.width ?? '600px',
            border: '1px solid var(--pf-color-border)',
          },
        },
        content(),
      ),
  };
}

function shell(
  overrides: Partial<TrackShellAttrs> = {},
  children?: m.Children,
): m.Children {
  return m(
    TrackShell,
    {
      title: 'CPU 0',
      subtitle: 'sched_switch',
      heightPx: 32,
      collapsed: true,
      collapsible: false,
      buttons: dummyButtons(),
      chips: ['metric'],
      ...overrides,
    },
    children,
  );
}

export default {
  // Standard track row with title, subtitle, chip, and action buttons.
  default: (args) => wrap(args, () => shell()),

  // Track with no subtitle, chips, or buttons.
  minimal: (args) =>
    wrap(args, () =>
      shell({
        title: 'Minimal track',
        subtitle: undefined,
        chips: undefined,
        buttons: undefined,
      }),
    ),

  // Long title and subtitle demonstrating truncation and ellipsis.
  long_title: (args) =>
    wrap(args, () =>
      shell({
        title:
          'com.android.systemui / RenderThread — very long track title that should truncate',
        subtitle:
          'This is a long subtitle describing a detailed slice track source',
        chips: ['debug', 'pinned'],
      }),
    ),

  // Interactive collapsible group track in collapsed and expanded states.
  collapsible: (args) => {
    let collapsed = args.collapsed !== 'false';
    return wrap(args, () =>
      shell(
        {
          title: 'Process 1234',
          subtitle: 'com.example.app',
          collapsible: true,
          collapsed,
          onCollapsedChanged: (next, shiftKey) => {
            collapsed = next;
            record({collapsed: next, shiftKey});
          },
        },
        !collapsed && [
          shell({title: 'Main thread', subtitle: 'tid 1234', depth: 1}),
          shell({title: 'RenderThread', subtitle: 'tid 1250', depth: 1}),
        ],
      ),
    );
  },

  // Summary group header with nested children at multiple indentation depths.
  summary_nested: (args) =>
    wrap(args, () =>
      shell(
        {
          title: 'com.example.app (1234)',
          subtitle: 'Process summary',
          summary: true,
          collapsible: true,
          collapsed: false,
          chips: ['process'],
        },
        [
          shell({
            title: 'Main thread',
            subtitle: 'tid 1234',
            depth: 1,
          }),
          shell(
            {
              title: 'Worker pool',
              subtitle: undefined,
              collapsible: true,
              collapsed: false,
              depth: 1,
            },
            [
              shell({title: 'Worker-1', subtitle: 'tid 1301', depth: 2}),
              shell({title: 'Worker-2', subtitle: 'tid 1302', depth: 2}),
            ],
          ),
        ],
      ),
    ),

  // Highlighted and selected track states.
  states: (args) =>
    wrap(args, () => [
      shell({title: 'Normal track'}),
      shell({title: 'Highlighted track', highlight: true}),
      shell({title: 'Selected track', selected: true}),
      shell({title: 'Highlighted & selected', highlight: true, selected: true}),
      shell({title: 'Reorderable track', reorderable: true}),
    ]),

  // Crashed track showing the error styling and crash popup trigger.
  crashed: (args) =>
    wrap(args, () => [
      shell({
        title: 'Broken track',
        subtitle: 'Failed to render',
        pluginId: 'com.example.BrokenPlugin',
        error: new Error('SQL error: no such table: missing_slices'),
      }),
      shell({
        title: 'Broken track (no plugin ID)',
        subtitle: undefined,
        error: new Error('Unexpected null pointer in track renderer'),
      }),
    ]),

  // Lite mode used for off-screen tracks (omits buttons, chips, and owner attrs).
  lite: (args) =>
    wrap(args, () => [
      shell({
        title: 'Lite track',
        subtitle: 'Hidden details',
        lite: true,
        pluginId: 'com.example.Plugin',
      }),
      shell({
        title: 'Lite collapsible track',
        subtitle: undefined,
        collapsible: true,
        collapsed: true,
        lite: true,
      }),
      shell({
        title: 'Lite nested track',
        depth: 2,
        lite: true,
      }),
    ]),

  // Taller track showing how subtitle and sticky shell align with heightPx.
  tall: (args) =>
    wrap(args, () =>
      shell({
        title: 'Tall slice track',
        subtitle: 'heightPx: 120',
        heightPx: 120,
      }),
    ),
} satisfies FixtureModule;
