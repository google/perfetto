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

import './snapshot_selector.scss';
import m from 'mithril';
import {classNames} from '../../../../base/classnames';
import {Icons} from '../../../../base/semantic_icons';
import type {time} from '../../../../base/time';
import {Intent} from '../../../../widgets/common';
import {Icon} from '../../../../widgets/icon';
import {MenuItem, PopupMenu} from '../../../../widgets/menu';
import {PopupPosition} from '../../../../widgets/popup';
import {Tooltip} from '../../../../widgets/tooltip';
import {Selector} from './selector';
import type {SnapshotCluster, SnapshotSelection} from './snapshot_clusters';

export interface SnapshotSelectorAttrs {
  readonly clusters: ReadonlyArray<SnapshotCluster>;
  readonly activeCluster?: SnapshotCluster;
  readonly baseCluster?: SnapshotCluster;
  // Formats a cluster timestamp for display on snapshot/baseline dropdown
  // items (e.g. trace-relative duration via `formatDuration`).
  readonly formatTimestamp?: (ts: time) => string;
  // Optional href builder for link-based navigation (e.g. URL routing).
  // When omitted, clicking menu items invokes `onSelect` instead.
  readonly hrefFor?: (
    selection: SnapshotSelection,
    preserveDynamicTab: boolean,
  ) => string;
  // Called when the user selects a snapshot/baseline (when `hrefFor` is
  // omitted) or clicks the Remove baseline button.
  readonly onSelect?: (
    selection: SnapshotSelection,
    preserveDynamicTab: boolean,
  ) => void;
}

export class SnapshotSelector implements m.ClassComponent<SnapshotSelectorAttrs> {
  view({attrs}: m.CVnode<SnapshotSelectorAttrs>): m.Children {
    const {
      clusters,
      activeCluster,
      baseCluster,
      formatTimestamp,
      hrefFor,
      onSelect,
    } = attrs;

    const isDiffMode = baseCluster !== undefined;
    const snapshotTriggerLabel =
      activeCluster !== undefined
        ? formatClusterLabel(activeCluster)
        : 'Select snapshot';

    const formatMenuLabel = (c: SnapshotCluster): string => {
      const label = formatClusterLabel(c);
      return formatTimestamp !== undefined
        ? `${label} — ${formatTimestamp(c.ts)}`
        : label;
    };

    const menuAction = (
      selection: SnapshotSelection,
      preserveDynamicTab: boolean,
    ) =>
      hrefFor !== undefined
        ? {href: hrefFor(selection, preserveDynamicTab)}
        : {onclick: () => onSelect?.(selection, preserveDynamicTab)};

    const baselineMenuItems =
      activeCluster !== undefined
        ? clusters.map((c) =>
            m(MenuItem, {
              label: formatMenuLabel(c),
              active: baseCluster?.id === c.id,
              className: classNames(
                baseCluster?.id === c.id
                  ? 'pf-memscope-snapshot-item--baseline'
                  : c.id === activeCluster.id &&
                      'pf-memscope-snapshot-item--snapshot',
              ),
              ...menuAction({id: activeCluster.id, baseId: c.id}, true),
            }),
          )
        : [];

    const snapshotMenuItems = clusters.map((c) => {
      const nextSnap: SnapshotSelection =
        baseCluster !== undefined
          ? {id: c.id, baseId: baseCluster.id}
          : {id: c.id};
      const preserveDynamicTab =
        activeCluster !== undefined &&
        c.javaDump?.ts === activeCluster.javaDump?.ts;
      return m(MenuItem, {
        label: formatMenuLabel(c),
        active: activeCluster?.id === c.id,
        className: classNames(
          isDiffMode &&
            (activeCluster?.id === c.id
              ? 'pf-memscope-snapshot-item--snapshot'
              : baseCluster.id === c.id &&
                'pf-memscope-snapshot-item--baseline'),
        ),
        ...menuAction(nextSnap, preserveDynamicTab),
      });
    });

    const renderValue = (value: string, placeholder?: boolean) =>
      m(
        'span.pf-memscope-snapshot-value',
        {
          className: classNames(
            placeholder && 'pf-memscope-snapshot-value--placeholder',
          ),
        },
        value,
      );

    const snapshotGroup = m(
      Selector,
      {intent: isDiffMode ? Intent.Success : Intent.None},
      m(
        PopupMenu,
        {
          position: PopupPosition.BottomEnd,
          className: 'pf-popup-menu pf-memscope-snapshot-popup',
          trigger: m(
            Selector.Trigger,
            m(Selector.Label, 'Snapshot'),
            m(
              Selector.Value,
              {rightIcon: 'keyboard_arrow_down'},
              renderValue(snapshotTriggerLabel, activeCluster === undefined),
            ),
          ),
        },
        snapshotMenuItems,
      ),
    );

    if (isDiffMode && activeCluster !== undefined) {
      return m(
        '.pf-memscope-snapshot-controls.pf-memscope-snapshot-controls--diff',
        [
          m(
            Selector,
            {intent: Intent.Primary},
            m(
              PopupMenu,
              {
                position: PopupPosition.BottomEnd,
                className: 'pf-popup-menu pf-memscope-snapshot-popup',
                trigger: m(
                  Selector.Trigger,
                  m(Selector.Label, 'Baseline'),
                  m(
                    Selector.Value,
                    {rightIcon: 'keyboard_arrow_down'},
                    renderValue(formatClusterLabel(baseCluster)),
                  ),
                ),
              },
              baselineMenuItems,
            ),
            m(
              Tooltip,
              {
                position: PopupPosition.Bottom,
                trigger: m(Selector.Button, {
                  'icon': Icons.Close,
                  'aria-label': 'Remove baseline',
                  'onclick': () => onSelect?.({id: activeCluster.id}, true),
                }),
              },
              'Remove baseline',
            ),
          ),
          m(Icon, {
            icon: 'arrow_forward',
            className: 'pf-memscope-snapshot-controls__arrow',
          }),
          snapshotGroup,
        ],
      );
    }

    return m('.pf-memscope-snapshot-controls', [
      clusters.length > 1 &&
        activeCluster !== undefined &&
        m(
          PopupMenu,
          {
            position: PopupPosition.BottomEnd,
            className: 'pf-popup-menu pf-memscope-snapshot-popup',
            trigger: m(Selector.Button, {
              label: 'Compare',
              icon: 'compare_arrows',
              muted: true,
            }),
          },
          baselineMenuItems,
        ),
      snapshotGroup,
    ]);
  }
}

function formatClusterLabel(c: SnapshotCluster): string {
  return `#${c.id}`;
}
