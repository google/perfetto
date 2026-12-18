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
import {classNames} from '../../../base/classnames';
import {GateDetector} from '../../../base/mithril_utils';
import type {LineChartSeries} from '../../../components/widgets/charts/line_chart';
import type {App} from '../../../public/app';
import type {Setting} from '../../../public/settings';
import {Button, ButtonVariant} from '../../../widgets/button';
import {Callout} from '../../../widgets/callout';
import {Chip} from '../../../widgets/chip';
import {Intent} from '../../../widgets/common';
import {EmptyState} from '../../../widgets/empty_state';
import {MenuDivider, MenuItem, PopupMenu} from '../../../widgets/menu';
import {PopupPosition} from '../../../widgets/popup';
import {RadioGroup} from '../../../widgets/radio_group';
import {Page} from '../components/page';
import {PreviewBanner} from '../components/preview_banner';
import {buildProcessMemoryBreakdown} from '../process_data';
import type {LiveSession, ProfileView} from '../sessions/live_session';
import './dashboard.scss';
import {ProfilePage} from './profile_page';
import {renderPageCacheTab} from './tabs/page_cache';
import {renderPressureSwapTab} from './tabs/pressure_swap';
import {ProcessesTab} from './tabs/processes';
import {renderSystemTab} from './tabs/system';
import {Stack} from '../../../widgets/stack';

type Tab = 'processes' | 'system' | 'file_cache' | 'pressure_swap';

interface DashboardAttrs {
  readonly app: App;
  readonly session: LiveSession;
  readonly profileDisplayVideo: Setting<boolean>;
  readonly onStopped: () => void;
}

export class Dashboard implements m.ClassComponent<DashboardAttrs> {
  private activeTab: Tab = 'processes';
  private profileBaseline?: {anonSwap: number; file: number; dmabuf: number};

  view({attrs}: m.CVnode<DashboardAttrs>) {
    const {session} = attrs;
    return m(
      GateDetector,
      {
        onVisibilityChanged: (visible) =>
          visible ? session.resume() : session.pause(),
      },
      m(
        Page,

        // Title bar with status and actions (always shown).
        this.renderTitleBar(attrs),
        m(PreviewBanner, {app: attrs.app}),

        // Profile page or dashboard content.
        session.profile !== undefined
          ? this.renderProfilePage(attrs, session.profile)
          : this.renderDashboard(attrs),
      ),
    );
  }

  private renderTitleBar(attrs: DashboardAttrs): m.Children {
    return m(
      '.pf-memscope-title-bar',
      // Left: title + session pill (device + snapshot counter + pause/play).
      m(
        '.pf-memscope-title-bar__left',
        m('h1', 'Memscope'),
        attrs.session.profile === undefined && this.renderTabStrip(),
      ),
      this.renderSessionPill(attrs),
    );
  }

  private renderTabStrip(): m.Children {
    return m(
      RadioGroup,
      {
        intent: Intent.Primary,
        selectedValue: this.activeTab,
        onValueChange: (value) => {
          this.activeTab = value as Tab;
        },
      },
      m(RadioGroup.Button, {value: 'processes', icon: 'apps'}, 'Processes'),
      m(RadioGroup.Button, {value: 'system', icon: 'monitoring'}, 'System'),
      m(
        RadioGroup.Button,
        {value: 'file_cache', icon: 'file_copy'},
        'Page Cache',
      ),

      // Right: action buttons.
      m(
        RadioGroup.Button,
        {value: 'pressure_swap', icon: 'speed'},
        'Pressure, Faults & Swap',
      ),
    );
  }

  private renderSessionPill(attrs: DashboardAttrs): m.Children {
    const {session} = attrs;
    return m(
      '.pf-memscope-session-pill',
      // Device identity sits to the left of the button group.
      m(
        '.pf-memscope-session-pill__device',
        m('span', session.deviceName),
        session.data?.isUserDebug &&
          m(Chip, {label: 'userdebug', intent: Intent.Warning}),
      ),
      m(
        Stack,
        {
          orientation: 'horizontal',
        },
        m(Button, {
          variant: ButtonVariant.Filled,
          label: 'Disconnect',
          icon: 'usb_off',
          intent: Intent.Danger,
          onclick: () => attrs.onStopped(),
        }),
        // Overflow menu for session actions.
        m(
          PopupMenu,
          {
            trigger: m(Button, {
              icon: 'more_vert',
            }),
            position: PopupPosition.BottomEnd,
          },

          m(MenuItem, {
            label: 'Stop & open trace',
            icon: 'open_in_new',
            disabled: session.lastTraceBuffer === undefined,
            onclick: () => this.stopAndOpenTrace(attrs),
          }),
          m(MenuDivider),
          m(
            MenuItem,
            {
              label: 'Stats for nerds',
              icon: 'photo_camera',
            },
            this.renderSnapshotStats(session),
          ),
        ),
      ),
    );
  }

  private renderDashboard(attrs: DashboardAttrs): m.Children {
    const {session} = attrs;
    if (session.error !== undefined && session.data === undefined) {
      return m(
        '.pf-memscope-panel',
        m(
          EmptyState,
          {
            icon: 'error',
            title: 'Unable to start live session',
          },
          m('p.pf-memscope-error-detail', session.error),
          m(Button, {
            label: 'Back to connection',
            icon: 'arrow_back',
            variant: ButtonVariant.Filled,
            intent: Intent.Primary,
            onclick: () => attrs.onStopped(),
          }),
        ),
      );
    }

    return [
      session.error !== undefined &&
        m(
          Callout,
          {
            icon: 'error',
            intent: Intent.Danger,
            title: 'Live session stopped',
          },
          m('.pf-memscope-error-banner', [
            m('span', session.error),
            m(Button, {
              label: 'Disconnect',
              icon: 'usb_off',
              variant: ButtonVariant.Outlined,
              intent: Intent.Danger,
              compact: true,
              onclick: () => attrs.onStopped(),
            }),
          ]),
        ),
      session.error === undefined &&
        session.lastError !== undefined &&
        m(
          Callout,
          {
            icon: 'warning',
            intent: Intent.Warning,
            title: 'Snapshot failed (retrying\u2026)',
          },
          session.lastError,
        ),
      session.error === undefined &&
        session.data !== undefined &&
        this.renderMonitorBar(session),
      this.activeTab === 'processes' &&
        m(ProcessesTab, {
          session,
          profileDisplayVideo: attrs.profileDisplayVideo,
        }),
      this.activeTab === 'system' && renderSystemTab(session),
      this.activeTab === 'file_cache' && renderPageCacheTab(session),
      this.activeTab === 'pressure_swap' && renderPressureSwapTab(session),
      !session.data &&
        session.lastError === undefined &&
        m('.pf-memscope-placeholder', 'Waiting for data\u2026'),
    ];
  }

  private renderMonitorBar(session: LiveSession): m.Children {
    return m(
      '.pf-memscope-monitor-bar',
      m(
        '.pf-memscope-monitor-bar__badge',
        {
          className: classNames(
            session.isPaused && 'pf-memscope-monitor-bar__badge--paused',
          ),
        },
        session.isPaused ? 'Paused' : 'Live monitor',
      ),
      m(
        '.pf-memscope-monitor-bar__text',
        'Showing live memory counters only \u2014 not recording a heap profile. ',
        'Click ',
        m('span.pf-memscope-monitor-bar__emphasis', 'Profile'),
        ' on a process before reproducing an issue to capture native and Java allocations.',
      ),
      this.activeTab !== 'processes' &&
        m(Button, {
          label: 'Choose process',
          icon: 'apps',
          variant: ButtonVariant.Outlined,
          compact: true,
          onclick: () => {
            this.activeTab = 'processes';
          },
        }),
    );
  }

  private renderSnapshotStats(session: LiveSession): m.Children {
    if (session.lastSnapshotMs <= 0) {
      return m(
        '.pf-memscope-snapshot-info',
        m('.pf-memscope-snapshot-info__empty', 'Waiting for snapshot…'),
      );
    }
    return m(
      '.pf-memscope-snapshot-info',
      m('.pf-memscope-snapshot-info__heading', 'Snapshot'),
      m(
        '.pf-memscope-snapshot-info__row',
        m('span', 'Count'),
        m('span', `#${session.snapshotCount}`),
      ),
      m(
        '.pf-memscope-snapshot-info__row',
        m('span', 'Size'),
        m('span', `${session.lastSnapshotSizeKb.toFixed(0)}kB`),
      ),
      session.lastBufferUsagePct !== undefined &&
        m(
          '.pf-memscope-snapshot-info__row',
          m('span', 'Buffer usage'),
          m('span', `${session.lastBufferUsagePct.toFixed(1)}%`),
        ),
      session.data !== undefined && [
        m('.pf-memscope-snapshot-info__heading', 'Counter range'),
        m(
          '.pf-memscope-snapshot-info__row',
          m('span', 'First sample'),
          m('span', `${session.data.xMin.toFixed(1)}s`),
        ),
        m(
          '.pf-memscope-snapshot-info__row',
          m('span', 'Last sample'),
          m('span', `${session.data.xMax.toFixed(1)}s`),
        ),
      ],
      m('.pf-memscope-snapshot-info__heading', 'Timings'),
      m(
        '.pf-memscope-snapshot-info__row',
        m('span', 'Clone'),
        m('span', `${session.lastCloneMs}ms`),
      ),
      m(
        '.pf-memscope-snapshot-info__row',
        m('span', 'Parse'),
        m('span', `${session.lastParseMs}ms`),
      ),
      m(
        '.pf-memscope-snapshot-info__row',
        m('span', 'Query'),
        m('span', `${session.lastQueryMs}ms`),
      ),
      m(
        '.pf-memscope-snapshot-info__row',
        m('span', 'Extract'),
        m('span', `${session.lastExtractMs}ms`),
      ),
      m(
        '.pf-memscope-snapshot-info__row.pf-memscope-snapshot-info__sum',
        m('span', 'Total'),
        m('span', `${session.lastSnapshotMs}ms`),
      ),
      session.snapshotOverrun &&
        m(
          '.pf-memscope-snapshot-info__overrun',
          m('span.material-icons', 'warning'),
          'Exceeds interval — increase snapshot rate',
        ),
    );
  }

  private renderProfilePage(
    attrs: DashboardAttrs,
    profile: ProfileView,
  ): m.Children {
    const {session} = attrs;
    const data = session.data;
    const t0 = data?.ts0 ?? 0;
    const chartData = data
      ? buildProcessMemoryBreakdown(data, profile.pid, t0)
      : undefined;

    // Capture baseline from first chart data.
    if (this.profileBaseline === undefined && chartData !== undefined) {
      const first = (name: string): number => {
        const s = chartData.series.find(
          (sr: LineChartSeries) => sr.name === name,
        );
        return s !== undefined && s.points.length > 0 ? s.points[0]!.y : 0;
      };
      this.profileBaseline = {
        anonSwap: first('RSS Anon + Swap'),
        file: first('File'),
        dmabuf: first('DMA-BUF'),
      };
    }

    return m(ProfilePage, {
      state: profile.state,
      error: profile.error,
      bufferUsagePct: profile.bufferUsagePct,
      processName: profile.processName,
      pid: profile.pid,
      startMs: profile.startMs,
      recordVideo: profile.recordVideo,
      isUserDebug: data?.isUserDebug ?? false,
      chartData,
      baseline: this.profileBaseline,
      onStop: () => {
        session.stopAndOpenProfile().then(() => {
          this.profileBaseline = undefined;
          m.redraw();
        });
      },
      onStopAndDownload: () => {
        session.stopAndDownloadProfile().then(() => {
          this.profileBaseline = undefined;
          m.redraw();
        });
      },
      onCancel: () => {
        session.cancelProfile().then(() => {
          this.profileBaseline = undefined;
          m.redraw();
        });
      },
    });
  }

  private stopAndOpenTrace(attrs: DashboardAttrs) {
    const buffer = attrs.session.lastTraceBuffer;
    if (buffer === undefined) return;
    const fileName = `live-memory-${Date.now()}.perfetto-trace`;
    attrs.onStopped();
    attrs.app.openTraceFromBuffer({buffer, title: fileName, fileName});
  }
}
