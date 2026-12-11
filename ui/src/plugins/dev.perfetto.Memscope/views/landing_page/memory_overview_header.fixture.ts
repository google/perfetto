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

// Component harness fixtures for MemoryOverviewHeader. Only bundled into the
// component harness (ui/build --enable-component-harness), never shipped.

import m from 'mithril';
import {Duration, Time} from '../../../../base/time';
import {
  type FixtureModule,
  record,
} from '../../../../component_harness/registry';
import {MemoryOverviewHeader} from './memory_overview_header';
import type {ProcMemStat, ProcWithMem} from './proc_mem_stats';
import type {SnapshotCluster, SnapshotSelection} from './snapshot_clusters';

const TRACE_START = Time.fromRaw(1_000_000_000n);

const SINGLE_PROC: ProcMemStat = {
  upid: 10,
  pid: 4120,
  procName: 'com.google.android.apps.photos',
  heapDumps: 2,
  smapsSnapshots: 5,
  nativeDumps: 1,
};

const MULTI_PROCS: ProcWithMem = [
  SINGLE_PROC,
  {
    upid: 20,
    pid: 1842,
    procName: 'com.android.systemui',
    heapDumps: 1,
    smapsSnapshots: 5,
    nativeDumps: 0,
  },
  {
    upid: 30,
    pid: 5301,
    procName: 'com.google.android.gms.persistent',
    heapDumps: 0,
    smapsSnapshots: 4,
    nativeDumps: 2,
  },
  {
    upid: 40,
    pid: 6789,
    procName: 'com.example.background.worker',
    heapDumps: 1,
    smapsSnapshots: 3,
    nativeDumps: 0,
  },
];

function smapsCluster(id: number, upid: number, secs: number): SnapshotCluster {
  const ts = Time.fromRaw(TRACE_START + BigInt(Math.round(secs * 1e9)));
  return {
    id,
    upid,
    ts,
    smapsTs: ts,
    javaDump: undefined,
  };
}

const SMAPS_CLUSTERS: ReadonlyArray<SnapshotCluster> = [
  smapsCluster(1, 10, 0.4),
  smapsCluster(2, 10, 10.5),
  smapsCluster(3, 10, 25.0),
  smapsCluster(4, 10, 42.3),
  smapsCluster(5, 10, 68.7),
];

function headerFixture(opts: {
  readonly procs: ProcWithMem;
  readonly initialUpid?: number;
  readonly clusters: ReadonlyArray<SnapshotCluster>;
  readonly initialSelection?: SnapshotSelection;
}): m.Component {
  let selectedUpid = opts.initialUpid;
  let selection = opts.initialSelection;
  return {
    view: () => {
      const activeCluster =
        selection !== undefined
          ? opts.clusters.find((c) => c.id === selection?.id)
          : undefined;
      const baseCluster =
        selection?.baseId !== undefined
          ? opts.clusters.find((c) => c.id === selection?.baseId)
          : undefined;
      return m(MemoryOverviewHeader, {
        procs: opts.procs,
        selectedUpid,
        onUpidChange: (upid) => {
          selectedUpid = upid;
          record({upid});
        },
        clusters: opts.clusters,
        activeCluster,
        baseCluster,
        formatTimestamp: (ts) => Duration.humanise(Time.diff(ts, TRACE_START)),
        onSnapshotSelect: (next) => {
          selection = next;
          record({selection: next});
        },
      });
    },
  };
}

export default {
  // Multi-process trace in single-snapshot mode.
  single_mode: () =>
    headerFixture({
      procs: MULTI_PROCS,
      initialUpid: SINGLE_PROC.upid,
      clusters: SMAPS_CLUSTERS,
      initialSelection: {id: 4},
    }),

  // Multi-process trace in diff mode comparing baseline #1 against snapshot #4.
  diff_mode: () =>
    headerFixture({
      procs: MULTI_PROCS,
      initialUpid: SINGLE_PROC.upid,
      clusters: SMAPS_CLUSTERS,
      initialSelection: {id: 4, baseId: 1},
    }),

  // Single process with a single snapshot (no dropdowns on either side).
  single_process_single_snapshot: () =>
    headerFixture({
      procs: [SINGLE_PROC],
      initialUpid: SINGLE_PROC.upid,
      clusters: SMAPS_CLUSTERS.slice(0, 1),
      initialSelection: {id: 1},
    }),

  // Long process name in diff mode to inspect truncation and layout balance.
  long_process_name_diff: () =>
    headerFixture({
      procs: [
        {
          ...SINGLE_PROC,
          procName:
            'com.example.very.long.android.application.package.name:remote_background_service_process',
        },
        ...MULTI_PROCS.slice(1),
      ],
      initialUpid: SINGLE_PROC.upid,
      clusters: SMAPS_CLUSTERS,
      initialSelection: {id: 4, baseId: 1},
    }),
} satisfies FixtureModule;
