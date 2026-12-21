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
import {Icons} from '../../../base/semantic_icons';
import {
  type FixtureArgs,
  type FixtureModule,
  record,
} from '../../../component_harness/registry';
import {Button} from '../../../widgets/button';
import {Chip} from '../../../widgets/chip';
import {TrackCrashButton} from './track_crash_button';
import {TrackShell} from './track_shell';

function rowBox(width: string, child: m.Children, height?: string): m.Vnode {
  return m(
    '',
    {
      style: {
        width,
        height,
        border: '1px solid var(--pf-color-border)',
        background: 'var(--pf-color-background)',
      },
    },
    child,
  );
}

export default {
  states: (args: FixtureArgs) => {
    const width = args.width ?? '260px';
    let collapsed = false;
    return {
      view: () =>
        m(
          '',
          {
            style: {
              padding: '16px',
              display: 'flex',
              flexDirection: 'column',
              gap: '8px',
            },
          },
          rowBox(width, m(TrackShell, m('.pf-track__title', 'CPU 0'))),
          rowBox(
            width,
            m(
              TrackShell,
              {
                selected: true,
                subtitle: 'Selected track',
                trailing: m(Button, {
                  className: 'pf-visible-on-hover',
                  icon: Icons.Pin,
                  title: 'Pin track (hover to reveal)',
                  onclick: () => record({type: 'pin-selected'}),
                }),
              },
              m('.pf-track__title', 'mem.rss'),
            ),
          ),
          rowBox(
            width,
            m(
              TrackShell,
              {highlight: true},
              m('.pf-track__title', 'Highlighted track'),
            ),
          ),
          rowBox(
            width,
            m(
              TrackShell,
              {
                clickable: true,
                onclick: () => {
                  collapsed = !collapsed;
                  record({type: 'toggle', collapsed});
                },
                leading: m(Button, {
                  className: 'pf-track__collapse-button',
                  icon: collapsed ? Icons.ExpandDown : Icons.ExpandUp,
                }),
                subtitle: '18 threads',
                trailing: m(Button, {
                  icon: Icons.Pin,
                  title: 'Pin track',
                  onclick: () => record({type: 'pin'}),
                }),
              },
              m('.pf-track__title', 'com.example.service_0 (1000)'),
              m(Chip, {label: 'foreground', rounded: true}),
            ),
          ),
          rowBox(
            width,
            m(
              TrackShell,
              {
                trailing: [
                  m(Button, {
                    icon: Icons.Pin,
                    title: 'Pin track',
                    onclick: () => record({type: 'pin-long'}),
                  }),
                  m(TrackCrashButton, {
                    error: new Error('Track failed to render'),
                    pluginId: 'com.example.Demo',
                  }),
                ],
              },
              m(
                '.pf-track__title',
                'VeryLongTrackTitleThatShouldTruncateWithEllipsisBeforeChips',
              ),
              m(Chip, {label: 'main', rounded: true}),
            ),
          ),
          rowBox(
            width,
            m(
              TrackShell,
              {
                className: 'pf-track__shell--drag-before',
                body: m(
                  '',
                  {
                    style: {
                      fontSize: '11px',
                      padding: '2px 4px',
                      color: 'var(--pf-color-text-muted)',
                    },
                  },
                  'Optional body slot below menubar',
                ),
              },
              m('.pf-track__title', 'Tall shell with body & drag indicator'),
            ),
          ),
        ),
    };
  },
} satisfies FixtureModule;
