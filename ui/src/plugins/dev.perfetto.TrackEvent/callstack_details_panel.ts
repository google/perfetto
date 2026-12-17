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
import type {TrackEventDetailsPanel} from '../../public/details_panel';
import type {TrackEventSelection} from '../../public/selection';
import type {Trace} from '../../public/trace';
import {DetailsShell} from '../../widgets/details_shell';
import {EmptyState} from '../../widgets/empty_state';
import {GridLayout, GridLayoutColumn} from '../../widgets/grid_layout';
import {CallstackDetailsSection} from '../dev.perfetto.TraceProcessorTrack/callstack_details_section';

export class TrackEventCallstackDetailsPanel implements TrackEventDetailsPanel {
  private loaded = false;
  private readonly section: CallstackDetailsSection;

  constructor(trace: Trace) {
    this.section = new CallstackDetailsSection(trace);
  }

  async load(selection: TrackEventSelection): Promise<void> {
    await this.section.load(selection);
    this.loaded = true;
  }

  render(): m.Children {
    if (!this.loaded) {
      return m(DetailsShell, {title: 'Callstack', description: 'Loading...'});
    }

    const content = this.section.render();
    if (content === null || content === undefined) {
      return m(
        DetailsShell,
        {title: 'Callstack'},
        m(EmptyState, {title: 'No callstack recorded for this slice'}),
      );
    }

    return m(
      DetailsShell,
      {title: 'Callstack'},
      m(GridLayout, m(GridLayoutColumn, content)),
    );
  }
}
