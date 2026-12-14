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

// Component harness fixtures for SnapshotSelector. Only bundled into the
// component harness (ui/build --enable-component-harness), never shipped.

import m from 'mithril';
import {Duration, Time} from '../../../../base/time';
import {
  type FixtureModule,
  record,
} from '../../../../component_harness/registry';
import type {SnapshotCluster, SnapshotSelection} from './snapshot_clusters';
import {SnapshotSelector} from './snapshot_selector';

const TRACE_START = Time.fromRaw(1_000_000_000n);

function smapsCluster(id: number, secs: number): SnapshotCluster {
  const ts = Time.fromRaw(TRACE_START + BigInt(Math.round(secs * 1e9)));
  return {
    id,
    upid: 10,
    ts,
    smapsTs: ts,
    javaDump: undefined,
  };
}

function javaCluster(id: number, secs: number): SnapshotCluster {
  const ts = Time.fromRaw(TRACE_START + BigInt(Math.round(secs * 1e9)));
  return {
    id,
    upid: 10,
    ts,
    smapsTs: undefined,
    javaDump: {
      upid: 10,
      ts,
      pid: 4120,
      processName: 'com.google.android.apps.photos',
    },
  };
}

const SMAPS_CLUSTERS: ReadonlyArray<SnapshotCluster> = [
  smapsCluster(1, 0.4),
  smapsCluster(2, 10.5),
  smapsCluster(3, 25.0),
  smapsCluster(4, 42.3),
  smapsCluster(5, 68.7),
];

const JAVA_CLUSTERS: ReadonlyArray<SnapshotCluster> = [
  javaCluster(1, 2.0),
  javaCluster(2, 35.5),
  javaCluster(3, 78.2),
];

function selectorFixture(
  clusters: ReadonlyArray<SnapshotCluster>,
  initial?: SnapshotSelection,
): m.Component {
  let selection = initial;
  return {
    view: () => {
      const activeCluster =
        selection !== undefined
          ? clusters.find((c) => c.id === selection?.id)
          : undefined;
      const baseCluster =
        selection?.baseId !== undefined
          ? clusters.find((c) => c.id === selection?.baseId)
          : undefined;
      return m(SnapshotSelector, {
        clusters,
        activeCluster,
        baseCluster,
        formatTimestamp: (ts) => Duration.humanise(Time.diff(ts, TRACE_START)),
        onSelect: (next) => {
          selection = next;
          record(next);
        },
      });
    },
  };
}

export default {
  // Single-snapshot mode with smaps clusters.
  single_mode: () => selectorFixture(SMAPS_CLUSTERS, {id: 4}),

  // Diff mode comparing baseline #1 against snapshot #4.
  diff_mode: () => selectorFixture(SMAPS_CLUSTERS, {id: 4, baseId: 1}),

  // Java-only trace without smaps snapshots.
  java_only: () => selectorFixture(JAVA_CLUSTERS, {id: 3, baseId: 1}),

  // No active cluster selected yet.
  unselected: () => selectorFixture(SMAPS_CLUSTERS, undefined),
} satisfies FixtureModule;
