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

// Component harness fixtures for AddDebugTrackMenu. Only bundled into the
// component harness (ui/build --enable-component-harness), never shipped.

import m from 'mithril';
import {
  type FixtureArgs,
  type FixtureModule,
  record,
} from '../../component_harness/registry';
import type {Trace} from '../../public/trace';
import {Button} from '../../widgets/button';
import {Popup, PopupPosition} from '../../widgets/popup';
import {AddDebugTrackMenu} from './add_debug_track_menu';

const SLICE_COLUMNS = [
  'ts',
  'dur',
  'name',
  'category',
  'arg_set_id',
  'thread_name',
];

const SAMPLE_QUERY =
  'SELECT ts, dur, name, category, arg_set_id, thread_name FROM slice LIMIT 100';

// Minimal Trace stub: AddDebugTrackMenu only touches `trace` inside its async
// submit handler (addDebugSliceTrack / addDebugCounterTrack).
const STUB_TRACE = {
  engine: {
    query: () => new Promise(() => {}),
  },
} as unknown as Trace;

function wrapPopup(content: () => m.Children): m.Component {
  return {
    view: () =>
      m(
        '',
        {style: {padding: '16px'}},
        m(
          Popup,
          {
            trigger: m(Button, {label: 'Add debug track', icon: 'add_chart'}),
            position: PopupPosition.BottomStart,
            isOpen: true,
          },
          content(),
        ),
      ),
  };
}

function wrapInline(args: FixtureArgs, content: () => m.Children): m.Component {
  return {
    view: () =>
      m(
        '',
        {
          style: {
            width: args.width ?? '320px',
            padding: '8px',
            border: '1px solid var(--pf-color-border)',
            borderRadius: '4px',
          },
        },
        content(),
      ),
  };
}

export default {
  // Menu opened inside a Popup (its usual presentation) with standard slice columns.
  default: () =>
    wrapPopup(() =>
      m(AddDebugTrackMenu, {
        trace: STUB_TRACE,
        query: SAMPLE_QUERY,
        availableColumns: SLICE_COLUMNS,
        onAdd: () => record('add'),
      }),
    ),

  // Standalone form without a Popup wrapper.
  inline: (args) =>
    wrapInline(args, () =>
      m(AddDebugTrackMenu, {
        trace: STUB_TRACE,
        query: SAMPLE_QUERY,
        availableColumns: SLICE_COLUMNS,
        onAdd: () => record('add'),
      }),
    ),

  // Counter-oriented columns (no `dur` column; `ts` and `value` auto-selected).
  counter_columns: () =>
    wrapPopup(() =>
      m(AddDebugTrackMenu, {
        trace: STUB_TRACE,
        query: 'SELECT ts, value, track_name, unit FROM counter',
        availableColumns: ['ts', 'value', 'track_name', 'unit'],
        onAdd: () => record('add'),
      }),
    ),

  // Columns with non-standard names so required dropdowns start unset.
  no_matching_columns: () =>
    wrapPopup(() =>
      m(AddDebugTrackMenu, {
        trace: STUB_TRACE,
        query: 'SELECT col_a, col_b, col_c FROM custom_table',
        availableColumns: ['col_a', 'col_b', 'col_c'],
        onAdd: () => record('add'),
      }),
    ),

  // Internal column keys paired with human-readable display names.
  with_display_names: () =>
    wrapPopup(() =>
      m(AddDebugTrackMenu, {
        trace: STUB_TRACE,
        query: 'SELECT c0, c1, c2, c3, c4 FROM slice',
        availableColumns: ['c0', 'c1', 'c2', 'c3', 'c4'],
        columnDisplayNames: {
          c0: 'event_ts',
          c1: 'slice_dur',
          c2: 'slice_name',
          c3: 'arg_set_id',
          c4: 'Process name',
        },
        onAdd: () => record('add'),
      }),
    ),
} satisfies FixtureModule;
