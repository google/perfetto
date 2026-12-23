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

import './memory_overview_header.scss';
import m from 'mithril';
import {classNames} from '../../../../base/classnames';
import type {time} from '../../../../base/time';
import type {ProcWithMem} from './proc_mem_stats';
import {ProcessSelector, shouldShowProcessSelector} from './process_selector';
import type {SnapshotCluster, SnapshotSelection} from './snapshot_clusters';
import {SnapshotSelector} from './snapshot_selector';

export interface MemoryOverviewHeaderAttrs {
  readonly title?: string;
  readonly procs: ProcWithMem;
  readonly selectedUpid?: number;
  readonly onUpidChange: (upid: number) => void;
  readonly clusters?: ReadonlyArray<SnapshotCluster>;
  readonly activeCluster?: SnapshotCluster;
  readonly baseCluster?: SnapshotCluster;
  readonly formatTimestamp?: (ts: time) => string;
  readonly hrefForSnapshot?: (
    selection: SnapshotSelection,
    preserveDynamicTab: boolean,
  ) => string;
  readonly onSnapshotSelect?: (
    selection: SnapshotSelection,
    preserveDynamicTab: boolean,
  ) => void;
}

export class MemoryOverviewHeader implements m.ClassComponent<MemoryOverviewHeaderAttrs> {
  view({attrs}: m.CVnode<MemoryOverviewHeaderAttrs>): m.Children {
    const {
      title = 'Memory Explorer',
      procs,
      selectedUpid,
      onUpidChange,
      clusters,
      activeCluster,
      baseCluster,
      formatTimestamp,
      hrefForSnapshot,
      onSnapshotSelect,
    } = attrs;

    const selectedProc =
      selectedUpid !== undefined
        ? procs.find((p) => p.upid === selectedUpid)
        : undefined;
    const showProcess = shouldShowProcessSelector(procs, selectedProc);
    const showSnapshots =
      selectedProc !== undefined &&
      clusters !== undefined &&
      (clusters.length > 1 ||
        (clusters.length > 0 && activeCluster === undefined));
    const isDiffMode =
      showSnapshots && activeCluster !== undefined && baseCluster !== undefined;

    return m(
      'header.pf-memscope-workspace-header',
      {
        className: classNames(
          isDiffMode && 'pf-memscope-workspace-header--diff',
        ),
      },
      [
        m('.pf-memscope-workspace-header__left', [
          m('span.pf-memscope-workspace-header__title', title),
          showProcess && [
            m('.pf-memscope-workspace-header__divider'),
            m(ProcessSelector, {
              procs,
              selectedUpid: selectedProc?.upid,
              onUpidChange,
            }),
          ],
        ]),
        showSnapshots &&
          m(SnapshotSelector, {
            clusters,
            activeCluster,
            baseCluster,
            formatTimestamp,
            hrefFor: hrefForSnapshot,
            onSelect: onSnapshotSelect,
          }),
      ],
    );
  }
}
