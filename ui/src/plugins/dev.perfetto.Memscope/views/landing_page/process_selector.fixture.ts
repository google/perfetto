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

// Component harness fixtures for ProcessSelector. Only bundled into the
// component harness (ui/build --enable-component-harness), never shipped.

import m from 'mithril';
import {
  type FixtureModule,
  record,
} from '../../../../component_harness/registry';
import type {ProcMemStat, ProcWithMem} from './proc_mem_stats';
import {ProcessSelector} from './process_selector';

const SINGLE_PROC: ProcMemStat = {
  upid: 10,
  pid: 4120,
  procName: 'com.google.android.apps.photos',
  heapDumps: 2,
  smapsSnapshots: 9,
  nativeDumps: 1,
};

const SINGLE_UNKNOWN_PROC: ProcMemStat = {
  upid: 10,
  pid: 4120,
  procName: undefined,
  heapDumps: 2,
  smapsSnapshots: 9,
  nativeDumps: 1,
};

const MULTI_PROCS: ProcWithMem = [
  SINGLE_PROC,
  {
    upid: 20,
    pid: 1842,
    procName: 'com.android.systemui',
    heapDumps: 1,
    smapsSnapshots: 9,
    nativeDumps: 0,
  },
  {
    upid: 30,
    pid: 5301,
    procName: 'com.google.android.gms.persistent',
    heapDumps: 0,
    smapsSnapshots: 5,
    nativeDumps: 3,
  },
  {
    upid: 40,
    pid: 6789,
    procName: 'com.example.background.worker',
    heapDumps: 1,
    smapsSnapshots: 3,
    nativeDumps: 0,
  },
  {
    upid: 50,
    pid: 7001,
    procName: '/system/bin/surfaceflinger',
    heapDumps: 0,
    smapsSnapshots: 4,
    nativeDumps: 2,
  },
];

function selectorFixture(
  procs: ProcWithMem,
  initialUpid?: number,
): m.Component {
  let selectedUpid = initialUpid;
  return {
    view: () =>
      m(ProcessSelector, {
        procs,
        selectedUpid,
        onUpidChange: (upid) => {
          selectedUpid = upid;
          record({upid});
        },
      }),
  };
}

export default {
  // Single process: renders as a static non-interactive indicator.
  single_process: () => selectorFixture([SINGLE_PROC], SINGLE_PROC.upid),

  // Multiple processes: renders as a dropdown selector.
  multiple_processes: () => selectorFixture(MULTI_PROCS, SINGLE_PROC.upid),

  // Multiple processes with no valid selection yet.
  unselected: () => selectorFixture(MULTI_PROCS, undefined),

  // Long process name to verify truncation inside the trigger.
  long_process_name: () =>
    selectorFixture(
      [
        {
          ...SINGLE_PROC,
          procName:
            'com.example.very.long.android.application.package.name:remote_background_service_process',
        },
      ],
      SINGLE_PROC.upid,
    ),

  unknown_proc_name: () => {
    return {
      view() {
        return m(ProcessSelector, {
          procs: [SINGLE_UNKNOWN_PROC],
          selectedUpid: 10,
        });
      },
    };
  },
} satisfies FixtureModule;
