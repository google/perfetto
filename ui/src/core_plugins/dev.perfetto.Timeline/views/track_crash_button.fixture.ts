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

// Component harness fixtures for TrackCrashButton. Only bundled into the
// component harness (ui/build --enable-component-harness), never shipped.

import m from 'mithril';
import type {FixtureModule} from '../../../component_harness/registry';
import {TrackCrashButton} from './track_crash_button';

const SAMPLE_ERROR = new Error('SQL error: no such table: missing_table');

export default {
  basic: () => ({
    view: () =>
      m(
        '',
        {style: {padding: '16px', display: 'flex', gap: '12px'}},
        m(TrackCrashButton, {error: SAMPLE_ERROR}),
      ),
  }),

  with_plugin: () => ({
    view: () =>
      m(
        '',
        {style: {padding: '16px', display: 'flex', gap: '12px'}},
        m(TrackCrashButton, {
          error: SAMPLE_ERROR,
          pluginId: 'com.example.BrokenTrackPlugin',
        }),
      ),
  }),
} satisfies FixtureModule;
