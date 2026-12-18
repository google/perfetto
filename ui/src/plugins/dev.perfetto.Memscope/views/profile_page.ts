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

import './profile_page.scss';
import m from 'mithril';
import {classNames} from '../../../base/classnames';
import {
  LineChartSvg,
  type LineChartData,
} from '../../../components/widgets/charts_svg/line_chart_svg';
import {Anchor} from '../../../widgets/anchor';
import {Button, ButtonVariant} from '../../../widgets/button';
import {Intent} from '../../../widgets/common';
import {CopyToClipboardButton} from '../../../widgets/copy_to_clipboard_button';
import {Icon} from '../../../widgets/icon';
import {Billboard} from '../components/billboard';
import {Callout} from '../../../widgets/callout';
import {ProgressBar} from '../components/progress_bar';
import {
  billboardBytes,
  chartXWindow,
  formatRelativeXValue,
  maxSeriesKb,
  niceKbInterval,
} from '../utils';
import {formatBytesIec} from '../../../base/bytes_format';
import {Icons} from '../../../base/semantic_icons';
import {Stack} from '../../../widgets/stack';
import type {ProfileState} from '../sessions/profile_session';

export interface ProfilePageAttrs {
  readonly state: ProfileState;
  readonly error?: string;
  readonly bufferUsagePct?: number;
  readonly processName: string;
  readonly pid: number;
  readonly startMs: number;
  readonly recordVideo: boolean;
  readonly isUserDebug: boolean;
  readonly chartData?: LineChartData;
  readonly baseline?: {anonSwap: number; file: number; dmabuf: number};
  readonly onStop: () => void;
  readonly onStopAndDownload: () => void;
  readonly onCancel: () => void;
}

const DISPLAY_VIDEO_UNLOCK_CMD =
  'adb shell setprop debug.tracing_video_allowed true';
const DISPLAY_VIDEO_DOCS_URL =
  'https://perfetto.dev/docs/data-sources/video-frames';

function formatElapsed(startMs: number): string {
  const sec = Math.floor((Date.now() - startMs) / 1000);
  const mins = Math.floor(sec / 60);
  const secs = sec % 60;
  return mins > 0 ? `${mins}m ${secs}s` : `${secs}s`;
}

export class ProfilePage implements m.ClassComponent<ProfilePageAttrs> {
  view({attrs}: m.Vnode<ProfilePageAttrs>): m.Children {
    const {state, bufferUsagePct} = attrs;
    const isError = state === 'error';
    const stopped = state === 'stopping' || state === 'finished' || isError;
    return m(Stack, {spacing: 'large'}, [
      m(
        '.pf-memscope-profile-bar',
        {
          className: classNames(
            isError && 'pf-memscope-profile-bar--error',
            !isError && stopped && 'pf-memscope-profile-bar--stopping',
          ),
        },
        [
          m(
            '.pf-memscope-profile-bar__zone.pf-memscope-profile-bar__zone--subject',
            [
              m(
                '.pf-memscope-profile-bar__label',
                isError
                  ? m('.pf-memscope-profile-bar__error', 'Profiling failed')
                  : stopped
                    ? m(
                        '.pf-memscope-profile-bar__stopping',
                        state === 'finished' ? 'Finalizing…' : 'Stopping…',
                      )
                    : m('.pf-memscope-profile-bar__rec-badge', 'Recording'),
              ),
              m(
                '.pf-memscope-profile-bar__field',
                m('.pf-memscope-profile-bar__process', attrs.processName),
                m('.pf-memscope-profile-bar__pid-chip', `PID ${attrs.pid}`),
                !stopped &&
                  m(
                    '.pf-memscope-profile-bar__duration',
                    formatElapsed(attrs.startMs),
                  ),
              ),
              !stopped &&
                m(ProgressBar, {
                  pct: bufferUsagePct ?? 0,
                  label: 'Ring buffer',
                  suffix: ' / 388 MB',
                }),
            ],
          ),

          !stopped &&
            m(
              '.pf-memscope-profile-bar__zone.pf-memscope-profile-bar__zone--sources',
              m('.pf-memscope-profile-bar__label', 'Recording config'),
              m(
                '.pf-memscope-profile-bar__field',
                m(
                  '.pf-memscope-source-chip',
                  m(
                    '.pf-memscope-source-chip__name',
                    m(Icon, {icon: 'memory'}),
                    'heapprofd',
                  ),
                ),
                m(
                  '.pf-memscope-source-chip',
                  m(
                    '.pf-memscope-source-chip__name',
                    m(Icon, {icon: 'local_cafe'}),
                    'java_hprof',
                    m('span.pf-memscope-source-chip__meta', 'every 10 s'),
                  ),
                ),
                attrs.recordVideo &&
                  m(
                    '.pf-memscope-source-chip',
                    m(
                      '.pf-memscope-source-chip__name',
                      m(Icon, {icon: 'videocam'}),
                      'display.video',
                    ),
                  ),
              ),
            ),

          !stopped &&
            m(
              '.pf-memscope-profile-bar__zone.pf-memscope-profile-bar__zone--actions',
              m(Button, {
                variant: ButtonVariant.Filled,
                label: 'Cancel',
                icon: 'close',
                onclick: () => attrs.onCancel(),
              }),
              m(Button, {
                label: 'Stop & Download',
                icon: 'download',
                variant: ButtonVariant.Filled,
                intent: Intent.Primary,
                onclick: () => attrs.onStopAndDownload(),
              }),
              m(Button, {
                label: 'Stop & Open Trace',
                icon: Icons.ExternalLink,
                variant: ButtonVariant.Filled,
                intent: Intent.Primary,
                onclick: () => attrs.onStop(),
              }),
            ),
          isError &&
            m(
              '.pf-memscope-profile-bar__zone.pf-memscope-profile-bar__zone--actions',
              m(Button, {
                variant: ButtonVariant.Filled,
                label: 'Back to Dashboard',
                icon: 'arrow_back',
                onclick: () => attrs.onCancel(),
              }),
            ),
        ],
      ),

      isError &&
        m(
          Callout,
          {
            icon: 'error',
            intent: Intent.Danger,
            title: 'Process profiling failed',
          },
          attrs.error ?? 'The profiling session ended with an error.',
        ),

      !stopped &&
        attrs.recordVideo &&
        !attrs.isUserDebug &&
        m(
          Callout,
          {icon: 'info', intent: Intent.Warning},
          m('.pf-memscope-video-callout', [
            m('span', [
              'On user builds, display video requires running ',
              m('code', DISPLAY_VIDEO_UNLOCK_CMD),
              ' before profiling (resets on reboot).',
            ]),
            m('.pf-memscope-video-callout__actions', [
              m(CopyToClipboardButton, {
                textToCopy: DISPLAY_VIDEO_UNLOCK_CMD,
                label: 'Copy command',
                variant: ButtonVariant.Outlined,
                compact: true,
              }),
              m(
                Anchor,
                {
                  href: DISPLAY_VIDEO_DOCS_URL,
                  target: '_blank',
                  icon: Icons.ExternalLink,
                },
                'Docs',
              ),
            ]),
          ]),
        ),

      renderBillboards(attrs.chartData, attrs.baseline),
      renderBreakdownChart(attrs),
    ]);
  }
}

function renderBillboards(
  chartData?: LineChartData,
  baseline?: {anonSwap: number; file: number; dmabuf: number},
): m.Children {
  if (chartData === undefined || chartData.series.length === 0) return null;

  const seriesColor = (name: string): string | undefined =>
    chartData.series.find((sr) => sr.name === name)?.color;

  const latest = (name: string): number => {
    const s = chartData.series.find((sr) => sr.name === name);
    if (s === undefined || s.points.length === 0) return 0;
    return s.points[s.points.length - 1]!.y;
  };

  const card = (
    current: number,
    baselineVal: number | undefined,
    label: string,
    desc: string,
  ) => {
    const delta = baselineVal !== undefined ? current - baselineVal : undefined;
    const deltaStr =
      delta !== undefined
        ? `${delta >= 0 ? '+' : ''}${formatBytesIec(delta * 1024)}`
        : undefined;
    return m(Billboard, {
      ...billboardBytes(current * 1024),
      label,
      desc,
      delta: deltaStr,
      color: seriesColor(label),
    });
  };

  return m(Stack, {orientation: 'horizontal', spacing: 'large'}, [
    card(
      latest('RSS Anon + Swap'),
      baseline?.anonSwap,
      'RSS Anon + Swap',
      'Anonymous resident + swapped pages',
    ),
    card(latest('File'), baseline?.file, 'File', 'File-backed resident pages'),
    card(latest('DMA-BUF'), baseline?.dmabuf, 'DMA-BUF', 'GPU/DMA buffer RSS'),
  ]);
}

function xRange(data: LineChartData): {
  xMin: number | undefined;
  xMax: number | undefined;
} {
  let xMin: number | undefined;
  let xMax: number | undefined;
  for (const s of data.series) {
    for (const p of s.points) {
      if (xMin === undefined || p.x < xMin) xMin = p.x;
      if (xMax === undefined || p.x > xMax) xMax = p.x;
    }
  }
  return {xMin, xMax};
}

function renderBreakdownChart(attrs: ProfilePageAttrs): m.Children {
  const {chartData} = attrs;
  const body = chartData
    ? (() => {
        const {xMax} = xRange(chartData);
        // Same fixed-width window as the dashboard charts: 60s ending at the
        // latest sample, labels relative to it (0s on the right, -60s on the
        // left).
        const xWindow = chartXWindow(xMax ?? 0);
        return m(LineChartSvg, {
          data: {series: chartData.series},
          height: 350,
          showLegend: true,
          showPoints: false,
          stacked: true,
          gridLines: 'both',
          xAxisMin: xWindow.min,
          xAxisMax: xWindow.max,
          formatXValue: formatRelativeXValue(xMax ?? 0),
          formatYValue: (v: number) => formatBytesIec(v * 1024),
          yAxisMinInterval: niceKbInterval(maxSeriesKb(chartData.series)),
        });
      })()
    : m('.pf-memscope-placeholder', 'Waiting for data…');

  return m(
    '.pf-memscope-panel',
    m(
      '.pf-memscope-panel__header',
      m('h2', 'Process Memory Breakdown'),
      m(
        'p',
        attrs.state === 'recording'
          ? `Recording native (heapprofd) and Java (java_hprof) allocations for ${attrs.processName}. ` +
              'Reproduce the issue on the device, then click Stop & Open Trace.'
          : `Stacked area chart of memory usage for ${attrs.processName}. ` +
              'Anon + Swap = anonymous resident + swapped pages. ' +
              'File = file-backed resident pages. DMA-BUF = GPU/DMA buffer RSS.',
      ),
    ),
    m('.pf-memscope-panel__body', body),
  );
}
