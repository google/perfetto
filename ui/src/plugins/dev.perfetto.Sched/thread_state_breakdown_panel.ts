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

import m from 'mithril';
import {type duration, Time, TimeSpan} from '../../base/time';
import {
  type BreakdownByThreadState,
  BreakdownByThreadStateTreeNode,
  breakDownIntervalByThreadState,
} from '../../components/details/thread_state';
import {asUtid} from '../../components/sql_utils/core_types';
import type {TrackEventDetailsPanel} from '../../public/details_panel';
import type {TrackEventSelection} from '../../public/selection';
import type {Trace} from '../../public/trace';
import {DetailsShell} from '../../widgets/details_shell';
import {EmptyState} from '../../widgets/empty_state';
import {GridLayout, GridLayoutColumn} from '../../widgets/grid_layout';
import {Section} from '../../widgets/section';
import {Tree} from '../../widgets/tree';

export class ThreadStateBreakdownPanel implements TrackEventDetailsPanel {
  private breakdown?: BreakdownByThreadState;
  private dur: duration = 0n;

  constructor(
    private readonly trace: Trace,
    private readonly utid: number,
  ) {}

  async load(selection: TrackEventSelection): Promise<void> {
    if (selection.dur === undefined || selection.dur <= 0n) return;
    this.dur = selection.dur;
    this.breakdown = await breakDownIntervalByThreadState(
      this.trace.engine,
      new TimeSpan(selection.ts, Time.add(selection.ts, selection.dur)),
      asUtid(this.utid),
    );
  }

  render(): m.Children {
    if (this.breakdown === undefined) {
      return m(DetailsShell, {
        title: 'Thread State',
        description: 'Loading...',
      });
    }

    if (this.breakdown.root.children.size === 0) {
      return m(
        DetailsShell,
        {title: 'Thread State'},
        m(EmptyState, {title: 'No thread state data for this interval'}),
      );
    }

    return m(
      DetailsShell,
      {title: 'Thread State'},
      m(
        GridLayout,
        m(
          GridLayoutColumn,
          m(
            Section,
            {title: 'Breakdown by thread state'},
            m(
              Tree,
              m(BreakdownByThreadStateTreeNode, {
                trace: this.trace,
                data: this.breakdown,
                dur: this.dur,
              }),
            ),
          ),
        ),
      ),
    );
  }
}
