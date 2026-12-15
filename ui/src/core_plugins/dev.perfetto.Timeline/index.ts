// Copyright (C) 2018 The Android Open Source Project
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
import z from 'zod';
import type {AppImpl} from '../../core/app_impl';
import type {TraceImpl} from '../../core/trace_impl';
import type {Flag} from '../../public/feature_flag';
import type {PerfettoPlugin} from '../../public/plugin';
import type {Setting} from '../../public/settings';
import {
  DEFAULT_VIRTUAL_SCROLL_TRACK_THRESHOLD,
  TimelinePage,
  VIRTUAL_TRACK_SCROLLING_SETTING,
  type VirtualTrackScrollingMode,
} from './timeline_page';
import {
  DEFAULT_TRACK_MIN_HEIGHT_PX,
  MINIMUM_TRACK_MIN_HEIGHT_PX,
  TRACK_MIN_HEIGHT_SETTING,
} from './track_view';

export default class TimelinePlugin implements PerfettoPlugin {
  static readonly id = 'dev.perfetto.Timeline';
  static readonly description = 'The main timeline view';
  private static minimapFlag: Flag;
  private static virtualTrackScrolling: Setting<VirtualTrackScrollingMode>;
  private static virtualTrackScrollingThreshold: Setting<number>;
  private static hideVirtualScrollingCallout: Setting<boolean>;

  static onActivate(app: AppImpl): void {
    // This setting is referenced in the track view by name
    app.settings.register({
      id: TRACK_MIN_HEIGHT_SETTING,
      name: 'Track Height',
      description:
        'Minimum height of tracks in the trace viewer page, in pixels.',
      schema: z.number().int().min(MINIMUM_TRACK_MIN_HEIGHT_PX),
      defaultValue: DEFAULT_TRACK_MIN_HEIGHT_PX,
    });

    TimelinePlugin.virtualTrackScrolling = app.settings.register({
      id: VIRTUAL_TRACK_SCROLLING_SETTING,
      name: 'Virtual track scrolling',
      description: `Use virtual scrolling in the timeline view to improve performance on large traces.
        In 'auto' mode, virtual scrolling is enabled when the number of visible tracks exceeds the configured threshold.
        WARNING: Setting this to 'never' can severely degrade performance on large traces.`,
      defaultValue: 'auto',
      schema: z.enum(['never', 'auto', 'always']),
    });

    TimelinePlugin.virtualTrackScrollingThreshold = app.settings.register({
      id: 'dev.perfetto.Timeline#virtualTrackScrollingThreshold',
      name: 'Virtual track scrolling threshold',
      description:
        'Maximum number of visible tracks before virtual scrolling automatically activates in "auto" mode.',
      schema: z.number().int().min(0),
      defaultValue: DEFAULT_VIRTUAL_SCROLL_TRACK_THRESHOLD,
    });

    TimelinePlugin.hideVirtualScrollingCallout = app.settings.register({
      id: 'dev.perfetto.Timeline#hideVirtualScrollingCallout',
      name: 'Hide virtual track scrolling callout',
      description:
        'Do not show the callout when virtual track scrolling is automatically enabled.',
      defaultValue: false,
      schema: z.boolean(),
    });

    TimelinePlugin.minimapFlag = app.featureFlags.register({
      id: 'overviewVisible',
      name: 'Overview Panel',
      description: 'Show the panel providing an overview of the trace',
      defaultValue: true,
    });
  }

  async onTraceLoad(trace: TraceImpl): Promise<void> {
    trace.pages.registerPage({
      route: '/viewer',
      render: () => {
        return m(TimelinePage, {
          trace,
          showMinimap: TimelinePlugin.minimapFlag.get(),
          virtualScrollingMode: TimelinePlugin.virtualTrackScrolling.get(),
          virtualScrollingThreshold:
            TimelinePlugin.virtualTrackScrollingThreshold.get(),
          virtualScrollCalloutDismissed:
            TimelinePlugin.hideVirtualScrollingCallout.get(),
          onDismissVirtualScrollCallout: () => {
            TimelinePlugin.hideVirtualScrollingCallout.set(true);
          },
        });
      },
    });

    trace.sidebar.addMenuItem({
      section: 'current_trace',
      sortOrder: 10,
      text: 'Timeline',
      href: '#!/viewer',
      icon: 'line_style',
    });
  }
}
