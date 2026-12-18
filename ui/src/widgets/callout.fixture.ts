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

// Component harness fixtures for Callout. Only bundled into the component
// harness (ui/build --enable-component-harness), never shipped.

import m from 'mithril';
import {Icons} from '../base/semantic_icons';
import {
  type FixtureArgs,
  type FixtureModule,
  record,
} from '../component_harness/registry';
import {Button, ButtonVariant} from './button';
import {Callout} from './callout';
import {Intent} from './common';
import {HotkeyGlyphs} from './hotkey_glyphs';

const SHORT_TEXT = 'This is a single-line callout message.';

const LONG_TEXT =
  'This page has been optimized for a large number of tracks. Some browser ' +
  'features (like Find on Page) may not work as expected. Use the command ' +
  'palette or track filter to locate tracks quickly across large traces.';

function wrap(
  args: FixtureArgs,
  defaultWidth: string,
  content: m.Children,
): m.Component {
  return {
    view: () =>
      m(
        '',
        {
          style: {
            width: args.width ?? defaultWidth,
            ...(args.fontSize && {fontSize: args.fontSize}),
          },
        },
        content,
      ),
  };
}

export default {
  // Single-line callout with a leading icon and dismiss button.
  single_line: (args) =>
    wrap(
      args,
      '480px',
      m(
        Callout,
        {
          icon: args.icon ?? Icons.Info,
          dismissible: args.dismissible !== 'false',
          onDismiss: () => record('dismiss'),
        },
        SHORT_TEXT,
      ),
    ),

  // Multiline wrapping text with a leading icon and dismiss button.
  multiline: (args) =>
    wrap(
      args,
      '360px',
      m(
        Callout,
        {
          icon: args.icon ?? Icons.Info,
          dismissible: args.dismissible !== 'false',
          onDismiss: () => record('dismiss'),
        },
        LONG_TEXT,
      ),
    ),

  // Inline HotkeyGlyphs keycaps and Anchor link.
  with_hotkeys: (args) =>
    wrap(
      args,
      '420px',
      m(
        Callout,
        {
          icon: args.icon ?? Icons.Info,
          dismissible: args.dismissible !== 'false',
          onDismiss: () => record('dismiss'),
        },
        'Press ',
        m(HotkeyGlyphs, {hotkey: 'Mod+P'}),
        ' to search for tracks. ',
      ),
    ),

  // Multiple <p> block children inside a callout.
  with_paragraphs: (args) =>
    wrap(
      args,
      '420px',
      m(
        Callout,
        {
          icon: args.icon ?? Icons.Info,
          dismissible: args.dismissible !== 'false',
          onDismiss: () => record('dismiss'),
        },
        m(
          'p',
          'First paragraph inside a callout. Notice how paragraph margins ' +
            'interact with the leading icon and close button.',
        ),
        m(
          'p',
          'Second paragraph with additional details explaining what changed ' +
            'and how to configure it.',
        ),
      ),
    ),

  // Inline compact Button mixed with text.
  with_inline_button: (args) =>
    wrap(
      args,
      '420px',
      m(
        Callout,
        {
          icon: args.icon ?? Icons.Info,
          dismissible: args.dismissible !== 'false',
          onDismiss: () => record('dismiss'),
        },
        'Heapdump Explorer is default. ',
        m(Button, {
          label: 'Back to Timeline',
          icon: 'arrow_back',
          variant: ButtonVariant.Filled,
          onclick: () => record('backToTimeline'),
        }),
      ),
    ),

  // Callout without a leading icon.
  no_icon: (args) =>
    wrap(
      args,
      '360px',
      m(
        Callout,
        {
          dismissible: args.dismissible !== 'false',
          onDismiss: () => record('dismiss'),
        },
        LONG_TEXT,
      ),
    ),

  // Callout with a title above the main content.
  with_title: (args) =>
    wrap(
      args,
      '360px',
      m(
        Callout,
        {
          icon: args.icon ?? Icons.Info,
          title: args.title ?? 'Performance mode enabled',
          dismissible: args.dismissible !== 'false',
          onDismiss: () => record('dismiss'),
        },
        LONG_TEXT,
      ),
    ),

  // Primary intent callout.
  intent_primary: (args) =>
    wrap(
      args,
      '360px',
      m(
        Callout,
        {
          icon: args.icon ?? Icons.Info,
          intent: Intent.Primary,
          title: args.title,
          dismissible: args.dismissible !== 'false',
          onDismiss: () => record('dismiss'),
        },
        LONG_TEXT,
      ),
    ),

  // Success intent callout.
  intent_success: (args) =>
    wrap(
      args,
      '360px',
      m(
        Callout,
        {
          icon: args.icon ?? 'check_circle',
          intent: Intent.Success,
          title: args.title,
          dismissible: args.dismissible !== 'false',
          onDismiss: () => record('dismiss'),
        },
        LONG_TEXT,
      ),
    ),

  // Warning intent callout.
  intent_warning: (args) =>
    wrap(
      args,
      '360px',
      m(
        Callout,
        {
          icon: args.icon ?? Icons.Warning,
          intent: Intent.Warning,
          title: args.title,
          dismissible: args.dismissible !== 'false',
          onDismiss: () => record('dismiss'),
        },
        LONG_TEXT,
      ),
    ),

  // Danger intent callout.
  intent_danger: (args) =>
    wrap(
      args,
      '360px',
      m(
        Callout,
        {
          icon: args.icon ?? Icons.Error,
          intent: Intent.Danger,
          title: args.title,
          dismissible: args.dismissible !== 'false',
          onDismiss: () => record('dismiss'),
        },
        LONG_TEXT,
      ),
    ),
} satisfies FixtureModule;
