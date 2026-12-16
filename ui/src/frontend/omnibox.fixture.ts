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

// Component harness fixtures for OmniboxWidget. Only bundled into the
// component harness (ui/build --enable-component-harness), never shipped.

import './topbar.scss';
import m from 'mithril';
import {
  type FixtureArgs,
  type FixtureModule,
  record,
} from '../component_harness/registry';
import {Button} from '../widgets/button';
import {HotkeyGlyphs} from '../widgets/hotkey_glyphs';
import {Spinner} from '../widgets/spinner';
import {type OmniboxOption, OmniboxWidget} from './omnibox';

const SAMPLE_COMMANDS: ReadonlyArray<OmniboxOption> = [
  {
    key: 'dev.perfetto.RunQuery',
    displayName: 'Run SQL query',
    tag: 'recently used',
    rightContent: m(HotkeyGlyphs, {hotkey: 'Mod+Enter'}),
  },
  {
    key: 'dev.perfetto.OpenCommandPalette',
    displayName: [
      {matching: false, value: 'Open '},
      {matching: true, value: 'comm'},
      {matching: false, value: 'and palette'},
    ],
    rightContent: m(HotkeyGlyphs, {hotkey: 'Mod+Shift+P'}),
  },
  {
    key: 'dev.perfetto.Memscope.Open',
    source: 'Memscope',
    displayName: [
      {matching: false, value: 'Show memory '},
      {matching: true, value: 'comm'},
      {matching: false, value: 'it summary'},
    ],
  },
  {
    key: 'dev.perfetto.Timeline.PinSelected',
    source: 'Timeline',
    displayName: 'Pin selected track',
    rightContent: m(HotkeyGlyphs, {hotkey: 'P'}),
  },
  {
    key: 'dev.perfetto.ExportJson',
    displayName: 'Convert trace to JSON format',
  },
];

function wrap(args: FixtureArgs, content: () => m.Children): m.Component {
  return {
    view: () =>
      m(
        '.pf-topbar',
        {
          style: {
            width: args.width ?? '720px',
            padding: '6px 16px',
          },
        },
        content(),
      ),
  };
}

export default {
  // Default idle search input without dropdown options.
  search_idle: (args) => {
    let value = args.value ?? '';
    return wrap(args, () =>
      m(OmniboxWidget, {
        value,
        placeholder: "Search or type '>' for commands, ':' for SQL",
        onInput: (next) => {
          value = next;
          record({input: next});
        },
        onSubmit: (v) => record({submit: v}),
      }),
    );
  },

  // Search input with active match count and prev/next step-through controls.
  search_results: (args) => {
    let value = args.value ?? 'Choreographer#doFrame';
    let index = 2;
    const total = 42;
    return wrap(args, () =>
      m(OmniboxWidget, {
        value,
        placeholder: 'Search...',
        onInput: (next) => (value = next),
        rightContent: m('.pf-omnibox__stepthrough', [
          m('.pf-omnibox__stepthrough-current', `${index + 1} / ${total}`),
          m(Button, {
            icon: 'keyboard_arrow_left',
            onclick: () => {
              index = (index - 1 + total) % total;
              record({step: index});
            },
          }),
          m(Button, {
            icon: 'keyboard_arrow_right',
            onclick: () => {
              index = (index + 1) % total;
              record({step: index});
            },
          }),
        ]),
      }),
    );
  },

  // Search input showing the loading spinner while a search is in flight.
  search_loading: (args) =>
    wrap(args, () =>
      m(OmniboxWidget, {
        value: 'binder_transaction',
        placeholder: 'Search...',
        rightContent: m(
          '.pf-omnibox__stepthrough',
          m('.pf-omnibox__stepthrough-current', m(Spinner)),
        ),
      }),
    ),

  // Command palette mode with highlighted row, source/tag chips, and hotkeys.
  command_mode: (args) => {
    let value = args.value ?? 'comm';
    let selectedOptionIndex = Number(args.selected ?? 1);
    return wrap(args, () =>
      m(OmniboxWidget, {
        value,
        placeholder: 'Filter commands...',
        className: 'pf-omnibox--command-mode',
        options: [...SAMPLE_COMMANDS],
        selectedOptionIndex,
        onInput: (next) => {
          value = next;
          selectedOptionIndex = 0;
          record({input: next});
        },
        onSelectedOptionChanged: (next) => {
          selectedOptionIndex = next;
          record({selected: next});
        },
        onSubmit: (key) => record({submit: key}),
        onClose: () => record('close'),
      }),
    );
  },

  // Command mode with a matching-empty dropdown showing EmptyState.
  empty_options: (args) =>
    wrap(args, () =>
      m(OmniboxWidget, {
        value: 'zzzz-no-match',
        placeholder: 'Filter commands...',
        className: 'pf-omnibox--command-mode',
        options: [],
      }),
    ),

  // Prompt mode asking the user to pick from a short list of options.
  prompt_mode: (args) => {
    let value = '';
    let selectedOptionIndex = 0;
    const options: OmniboxOption[] = [
      {key: 'cpu', displayName: 'Sort tracks by CPU time'},
      {key: 'name', displayName: 'Sort tracks by name'},
      {key: 'tid', displayName: 'Sort tracks by thread ID'},
    ];
    return wrap(args, () =>
      m(OmniboxWidget, {
        value,
        placeholder: 'Choose sort order...',
        className: 'pf-omnibox--prompt-mode',
        options,
        selectedOptionIndex,
        onInput: (next) => (value = next),
        onSelectedOptionChanged: (next) => (selectedOptionIndex = next),
        onSubmit: (key) => record({submit: key}),
      }),
    );
  },

  // Long scrollable dropdown demonstrating max-height scrolling.
  scrollable_options: (args) => {
    let selectedOptionIndex = 0;
    const options: OmniboxOption[] = Array.from({length: 30}, (_, i) => ({
      key: `cmd-${i}`,
      source: i % 3 === 0 ? 'SQL' : i % 3 === 1 ? 'Timeline' : undefined,
      displayName: `Sample command action #${i + 1}`,
      tag: i === 0 ? 'recently used' : undefined,
    }));
    return wrap(args, () =>
      m(OmniboxWidget, {
        value: '',
        placeholder: 'Filter commands...',
        className: 'pf-omnibox--command-mode',
        options,
        selectedOptionIndex,
        onSelectedOptionChanged: (next) => (selectedOptionIndex = next),
        onSubmit: (key) => record({submit: key}),
      }),
    );
  },
} satisfies FixtureModule;
