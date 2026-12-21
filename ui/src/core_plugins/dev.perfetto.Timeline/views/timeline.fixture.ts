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

// Component harness fixtures for Timeline. Only bundled into the component
// harness (ui/build --enable-component-harness), never shipped.

import m from 'mithril';
import {HighPrecisionTime} from '../../../base/high_precision_time';
import {HighPrecisionTimeSpan} from '../../../base/high_precision_time_span';
import {Icons} from '../../../base/semantic_icons';
import {type duration, Time, type time, TimeSpan} from '../../../base/time';
import type {TimeScale} from '../../../base/time_scale';
import {
  type FixtureArgs,
  type FixtureModule,
  record,
} from '../../../component_harness/registry';
import {Button} from '../../../widgets/button';
import {Chip} from '../../../widgets/chip';
import {EmptyState} from '../../../widgets/empty_state';
import {Select} from '../../../widgets/select';
import {Timeline} from './timeline';
import {TimelineController} from './timeline_controller';
import {
  createNotesStrip,
  createTickmarkStrip,
  createTimeAxisStrip,
  createTimeSelectionStrip,
  defaultFormatDuration,
  defaultFormatHoverTimestamp,
  TimelineHeader,
  type TimelineNote,
  type TimelineSpan,
} from './timeline_header';
import {TrackCrashButton} from './track_crash_button';
import {TrackSearchController} from './track_search_box';
import {TrackShell} from './track_shell';
import {
  TrackTree,
  type TrackTreeItem,
  type TrackTreeRowProps,
  type TrackTreeRowState,
  type TrackTreeVirtualization,
} from './track_tree';

const MS = 1_000_000n;
const PALETTE = [
  '#4e79a7',
  '#f28e2b',
  '#e15759',
  '#76b7b2',
  '#59a14f',
  '#b07aa1',
];
const NOTE_COLORS = ['#e15759', '#f28e2b', '#59a14f', '#4e79a7', '#b07aa1'];

interface SyntheticSlice {
  readonly start: time;
  readonly dur: duration;
  readonly label: string;
  readonly color: string;
}

interface DemoTrackMeta {
  readonly title: string;
  readonly subtitle?: string;
  readonly summary?: boolean;
  readonly chips?: ReadonlyArray<string>;
  readonly selected?: boolean;
  readonly error?: Error;
  readonly renderTrailing?: () => m.Children;
}

function renderDemoShell(
  meta: DemoTrackMeta | undefined,
  state: TrackTreeRowState,
): m.Children {
  if (!meta) return null;
  const subtitleInContent = Boolean(meta.summary) && !state.collapsed;
  const clickable = state.hasChildren && state.shellAttrs.onclick !== undefined;
  return m(
    TrackShell,
    {
      ...state.shellAttrs,
      onclick: clickable ? state.shellAttrs.onclick : undefined,
      clickable,
      selected: meta.selected,
      leading: state.hasChildren
        ? m(Button, {
            className: 'pf-track__collapse-button',
            icon: state.collapsed ? Icons.ExpandDown : Icons.ExpandUp,
          })
        : undefined,
      subtitle: subtitleInContent ? undefined : meta.subtitle,
      trailing: [
        meta.renderTrailing?.(),
        meta.error && m(TrackCrashButton, {error: meta.error}),
      ],
    },
    m('.pf-track__title', meta.title),
    meta.chips?.map((chip) => m(Chip, {label: chip, rounded: true})),
  );
}

function renderDemoContent(
  meta: DemoTrackMeta | undefined,
  state: TrackTreeRowState,
): m.Children {
  if (
    meta?.summary &&
    !state.collapsed &&
    meta.subtitle !== undefined &&
    meta.subtitle !== ''
  ) {
    return m('.pf-track__subtitle', {title: meta.subtitle}, meta.subtitle);
  }
  return null;
}

function getDemoRowProps(
  meta: DemoTrackMeta | undefined,
): TrackTreeRowProps | undefined {
  if (!meta) return undefined;
  return {
    summary: meta.summary,
    error: meta.error !== undefined,
  };
}

function makeSlices(seed: number, count: number): SyntheticSlice[] {
  const labels = ['doFrame', 'draw', 'binder', 'layout', 'measure', 'swap'];
  let a = seed >>> 0;
  const rand = () => {
    a = (a + 0x6d2b79f5) >>> 0;
    let t = Math.imul(a ^ (a >>> 15), 1 | a);
    t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
    return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
  };
  const slices: SyntheticSlice[] = [];
  let cursor = BigInt(Math.floor(rand() * 40)) * MS;
  for (let i = 0; i < count; i++) {
    const dur = BigInt(Math.floor(15 + rand() * 90)) * MS;
    slices.push({
      start: Time.fromRaw(cursor),
      dur,
      label: labels[i % labels.length]!,
      color: PALETTE[(seed + i) % PALETTE.length]!,
    });
    cursor += dur + BigInt(Math.floor(5 + rand() * 45)) * MS;
    if (cursor > 1_900n * MS) break;
  }
  return slices;
}

function drawSlices(
  ctx: CanvasRenderingContext2D,
  width: number,
  height: number,
  timescale: TimeScale,
  slices: ReadonlyArray<SyntheticSlice>,
): void {
  const y = 3;
  const h = Math.max(8, height - 6);
  ctx.font = '10px sans-serif';
  ctx.textBaseline = 'middle';
  for (const s of slices) {
    const x1 = timescale.timeToPx(s.start);
    const x2 = timescale.timeToPx(Time.add(s.start, s.dur));
    if (x2 < 0 || x1 > width) continue;
    const left = Math.max(0, x1);
    const w = Math.min(width, x2) - left - 1;
    if (w <= 1) continue;
    ctx.fillStyle = s.color;
    ctx.fillRect(left, y, w, h);
    if (w >= 32) {
      ctx.save();
      ctx.beginPath();
      ctx.rect(left + 3, y, w - 6, h);
      ctx.clip();
      ctx.fillStyle = '#ffffff';
      ctx.fillText(s.label, left + 3, y + h / 2 + 0.5);
      ctx.restore();
    }
  }
}

function drawCounter(
  ctx: CanvasRenderingContext2D,
  width: number,
  height: number,
  timescale: TimeScale,
  color: string,
): void {
  const baseline = height - 2;
  const maxH = Math.max(4, height - 5);
  ctx.save();
  ctx.beginPath();
  ctx.moveTo(0, baseline);
  for (let ms = 0n; ms <= 2000n; ms += 25n) {
    const x = timescale.timeToPx(Time.fromRaw(ms * MS));
    const v = 0.25 + 0.65 * Math.abs(Math.sin(Number(ms) / 190));
    ctx.lineTo(x, baseline - v * maxH);
  }
  ctx.lineTo(width, baseline);
  ctx.closePath();
  ctx.fillStyle = color;
  ctx.globalAlpha = 0.3;
  ctx.fill();
  ctx.globalAlpha = 0.9;
  ctx.strokeStyle = color;
  ctx.lineWidth = 1;
  ctx.stroke();
  ctx.restore();
}

function hashString(s: string): number {
  let h = 2166136261;
  for (let i = 0; i < s.length; i++) {
    h ^= s.charCodeAt(i);
    h = Math.imul(h, 16777619);
  }
  return h >>> 0;
}

function drawThreadStates(
  ctx: CanvasRenderingContext2D,
  width: number,
  height: number,
  timescale: TimeScale,
  seed: number,
): void {
  const states = ['#389e0d', '#99ba36', '#fa8c16', '#cf1322', '#bfbfbf'];
  const y = 3;
  const h = Math.max(4, height - 6);
  let a = seed >>> 0;
  const rand = () => {
    a = (a + 0x6d2b79f5) >>> 0;
    let t = Math.imul(a ^ (a >>> 15), 1 | a);
    t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
    return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
  };
  let cursor = 0n;
  while (cursor < 2_000n * MS) {
    const dur = BigInt(Math.floor(10 + rand() * 80)) * MS;
    const x1 = timescale.timeToPx(Time.fromRaw(cursor));
    const x2 = timescale.timeToPx(Time.fromRaw(cursor + dur));
    const color = states[Math.floor(rand() * states.length)]!;
    if (x2 >= 0 && x1 <= width) {
      const left = Math.max(0, x1);
      ctx.fillStyle = color;
      ctx.fillRect(left, y, Math.min(width, x2) - left, h);
    }
    cursor += dur;
  }
}

function snapToSlices(
  slices: ReadonlyArray<SyntheticSlice>,
  targetTime: time,
  thresholdPx: number,
  timescale: TimeScale,
): {readonly time: time} | undefined {
  const targetPx = timescale.timeToPx(targetTime);
  let best: time | undefined;
  let bestDist = thresholdPx;
  for (const s of slices) {
    for (const edge of [s.start, Time.add(s.start, s.dur)]) {
      const dist = Math.abs(timescale.timeToPx(edge) - targetPx);
      if (dist < bestDist) {
        bestDist = dist;
        best = edge;
      }
    }
  }
  return best !== undefined ? {time: best} : undefined;
}

function panWindow(
  window: HighPrecisionTimeSpan,
  bounds: TimeSpan,
  delta: number,
): HighPrecisionTimeSpan {
  const nextStart = Math.max(
    0,
    Math.min(
      Number(bounds.duration) - window.duration,
      window.start.toNumber() + delta,
    ),
  );
  return new HighPrecisionTimeSpan(
    new HighPrecisionTime(Time.fromRaw(BigInt(Math.round(nextStart)))),
    window.duration,
  );
}

function zoomWindow(
  window: HighPrecisionTimeSpan,
  bounds: TimeSpan,
  ratio: number,
  centerPoint: number,
): HighPrecisionTimeSpan {
  const nextDur = Math.max(
    1_000_000,
    Math.min(Number(bounds.duration), window.duration * ratio),
  );
  const center = window.start.toNumber() + window.duration * centerPoint;
  const nextStart = Math.max(
    0,
    Math.min(Number(bounds.duration) - nextDur, center - nextDur * centerPoint),
  );
  return new HighPrecisionTimeSpan(
    new HighPrecisionTime(Time.fromRaw(BigInt(Math.round(nextStart)))),
    nextDur,
  );
}

function parsePositiveInt(
  value: string | undefined,
  fallback: number,
  min = 1,
  max = 10000,
): number {
  if (value === undefined) return fallback;
  const parsed = Number.parseInt(value, 10);
  if (!Number.isFinite(parsed)) return fallback;
  return Math.max(min, Math.min(max, parsed));
}

function collectSubtreeIds(track: TrackTreeItem, out: string[]): void {
  out.push(track.id);
  if (track.children) {
    for (const child of track.children) collectSubtreeIds(child, out);
  }
}

function applyCollapsed(
  items: ReadonlyArray<TrackTreeItem>,
  collapsedIds: ReadonlySet<string>,
): TrackTreeItem[] {
  return items.map((item) => {
    const hasChildren = item.children !== undefined && item.children.length > 0;
    const isCollapsed = hasChildren && collapsedIds.has(item.id);
    return {
      ...item,
      collapsed: isCollapsed,
      children: hasChildren
        ? applyCollapsed(item.children!, collapsedIds)
        : undefined,
    };
  });
}

function buildHugeTimelineSpec(processCount: number) {
  const tracks: TrackTreeItem[] = [];
  const metaById = new Map<string, DemoTrackMeta>();
  const initialCollapsed = new Set<string>();
  const allGroupIds: string[] = [];
  const rawById = new Map<string, TrackTreeItem>();
  let totalTracks = 0;

  const reg = (item: TrackTreeItem, meta: DemoTrackMeta): TrackTreeItem => {
    totalTracks++;
    const full: TrackTreeItem = {
      ...item,
      liteLabel: meta.title,
      sticky: meta.summary,
    };
    rawById.set(item.id, full);
    metaById.set(item.id, meta);
    if (full.children && full.children.length > 0) {
      allGroupIds.push(item.id);
    }
    return full;
  };

  for (let cpu = 0; cpu < 8; cpu++) {
    tracks.push(
      reg(
        {id: `cpu-${cpu}`, heightPx: 24},
        {title: `CPU ${cpu}`, chips: cpu >= 6 ? ['big'] : undefined},
      ),
    );
  }

  tracks.push(
    reg(
      {
        id: 'headless-global',
        headless: true,
        children: ['MemAvailable', 'SwapCached', 'IonHeap', 'GpuMemory'].map(
          (name) =>
            reg(
              {id: `counter-global-${name}`, heightPx: 30},
              {title: name, subtitle: 'Global counter'},
            ),
        ),
      },
      {title: 'Global Counters (headless)', summary: true},
    ),
  );

  for (let p = 0; p < processCount; p++) {
    const pid = 1000 + p * 7;
    const procId = `proc-${p}`;
    const variant = p % 5;
    const children: TrackTreeItem[] = [];

    if (variant === 0) {
      children.push(
        reg(
          {
            id: `${procId}-sub-summary`,
            heightPx: 20,
            children: [
              reg(
                {
                  id: `${procId}-deep-3`,
                  heightPx: 22,
                  children: [
                    reg(
                      {
                        id: `${procId}-deep-4`,
                        heightPx: 22,
                        children: [
                          reg(
                            {id: `${procId}-deep-5`, heightPx: 20},
                            {title: 'Level 5 leaf'},
                          ),
                        ],
                      },
                      {title: 'Level 4 parent track'},
                    ),
                  ],
                },
                {title: 'Level 3 parent track'},
              ),
            ],
          },
          {
            title: 'Nested summary group',
            subtitle: 'Stacked sticky header',
            summary: true,
          },
        ),
      );
    } else if (variant === 1) {
      children.push(
        reg(
          {
            id: `counter-${procId}-mixed-parent`,
            heightPx: 28,
            children: [
              reg(
                {
                  id: `${procId}-mixed-summary`,
                  heightPx: 20,
                  children: [0, 1, 2].map((k) =>
                    reg(
                      {
                        id: `${procId}-mixed-leaf-${k}`,
                        heightPx: 18 + (k % 2) * 10,
                      },
                      {title: `Worker slice ${k}`},
                    ),
                  ),
                },
                {title: 'Sub-summary inside track', summary: true},
              ),
            ],
          },
          {title: 'Non-summary parent track'},
        ),
      );
    } else if (variant === 2) {
      children.push(
        reg(
          {id: `${procId}-empty-sub`, heightPx: 20, children: []},
          {title: 'Empty subgroup', summary: true},
        ),
      );
    }

    children.push(
      reg({id: `counter-${procId}-rss`, heightPx: 30}, {title: 'mem.rss'}),
    );

    const threadCount = 18;
    for (let t = 0; t < threadCount; t++) {
      const tid = pid + t + 1;
      const isMain = t === 0;
      const isErrored = p === 1 && t === 3;
      const sliceId = `${procId}-t${t}-slices`;
      const stateId = `state-${procId}-t${t}`;

      const stateTrack = reg(
        {id: stateId, heightPx: 18},
        {title: `Thread state ${tid}`},
      );
      const sliceTrack = reg(
        {id: sliceId, heightPx: isMain ? 44 : 20 + (t % 3) * 8},
        {
          title: isMain ? `main ${tid}` : `Thread-${t} ${tid}`,
          chips: isMain ? ['main thread'] : undefined,
          selected: p === 0 && (t === 1 || t === 2),
          error: isErrored ? new Error('Simulated track crash') : undefined,
          renderTrailing: () =>
            m(Button, {
              className: 'pf-visible-on-hover',
              icon: Icons.Pin,
              title: 'Pin track',
              onclick: () => record({type: 'pin', id: sliceId}),
            }),
        },
      );

      if (t % 6 === 0) {
        children.push(
          reg(
            {
              id: `${procId}-tg-${t}`,
              heightPx: 18,
              children: [stateTrack, sliceTrack],
            },
            {
              title: isMain ? `Main thread (${tid})` : `Thread group ${t}`,
              summary: true,
            },
          ),
        );
      } else {
        children.push(stateTrack, sliceTrack);
      }
    }

    if (p % 4 === 3) {
      initialCollapsed.add(procId);
    }

    tracks.push(
      reg(
        {id: procId, heightPx: 24, children},
        {
          title: `com.example.service_${p} (${pid})`,
          subtitle: `${threadCount} threads`,
          summary: true,
          chips:
            p === 0 ? ['foreground'] : p % 10 === 0 ? ['browser'] : undefined,
        },
      ),
    );
  }

  return {
    tracks,
    metaById,
    initialCollapsed,
    allGroupIds,
    rawById,
    totalTracks,
  };
}

function frameStyle(
  args: FixtureArgs,
  width = '980px',
  height = '560px',
): Record<string, string> {
  return {
    width: args.width ?? width,
    height: args.height ?? height,
    border: '1px solid var(--pf-color-border)',
    background: 'var(--pf-color-background)',
  };
}

function makeToolbar(label: string, onResetZoom: () => void): m.Children {
  return m(
    '',
    {
      style: {
        width: 'var(--track-shell-width)',
        display: 'flex',
        alignItems: 'center',
        paddingInline: '4px',
        gap: '4px',
      },
    },
    m(Button, {
      icon: 'refresh',
      title: 'Reset zoom',
      onclick: onResetZoom,
    }),
    m(
      'span',
      {
        style: {
          fontSize: '11px',
          color: 'var(--pf-color-text-muted)',
        },
      },
      label,
    ),
  );
}

function makeStandardHeader(
  controller: TimelineController,
  bounds: TimeSpan,
  opts: {
    readonly toolbar?: m.Children;
    readonly getNotes: () => Iterable<TimelineNote>;
    readonly getSelectedNoteId?: () => string | undefined;
    readonly onSelectNote?: (id: string) => void;
    readonly onAddNote?: (ts: time) => void;
    readonly onRenderTickmarks?: (
      ctx: CanvasRenderingContext2D,
      size: {readonly width: number; readonly height: number},
    ) => void;
  },
): m.Children {
  return m(TimelineHeader, {
    ...controller.headerBindings(),
    strips: [
      createTimeAxisStrip({
        timeAxisOrigin: bounds.start,
        startLabel: defaultFormatHoverTimestamp(bounds.start),
        durationLabel: defaultFormatDuration(bounds.duration),
      }),
      createTimeSelectionStrip({
        timeAxisOrigin: bounds.start,
        getSelectedSpan: controller.getSelectedSpan,
        getHeaderHighlight: controller.getHeaderHighlight,
      }),
      createNotesStrip({
        timeAxisOrigin: bounds.start,
        state: controller.notesStripState,
        toolbar: opts.toolbar,
        getNotes: opts.getNotes,
        getSelectedNoteId: opts.getSelectedNoteId,
        onScheduleCanvasRedraw: controller.scheduleRedraw,
        onHoveredNoteTimestampChange: controller.setHoveredNoteTimestamp,
        onSelectNote: opts.onSelectNote,
        onAddNote: opts.onAddNote,
      }),
      createTickmarkStrip({
        timeAxisOrigin: bounds.start,
        onRenderTickmarks: opts.onRenderTickmarks,
      }),
    ],
  });
}

function makeLargeTimelineFixture(
  args: FixtureArgs,
  defaultProcesses: number,
  label: string,
): m.Component {
  const processCount = parsePositiveInt(
    args.processes,
    defaultProcesses,
    1,
    10000,
  );
  const bounds = new TimeSpan(Time.ZERO, Time.fromRaw(2_000n * MS));
  const slicePool = Array.from({length: 16}, (_, i) => makeSlices(i + 1, 24));
  const spec = buildHugeTimelineSpec(processCount);
  const collapsedIds = new Set<string>(spec.initialCollapsed);
  const controller = new TimelineController();
  const search = new TrackSearchController();
  let rootDom: Element | undefined;
  let showHeadless = args.showHeadless === 'true';
  let virtualization: TrackTreeVirtualization =
    args.virtualization === 'lite' || args.virtualization === 'none'
      ? args.virtualization
      : 'full';
  let cachedTracks = applyCollapsed(spec.tracks, collapsedIds);
  let visibleWindow = new HighPrecisionTimeSpan(
    HighPrecisionTime.ZERO,
    1_000_000_000,
  );
  let areaSelection: TimelineSpan | undefined;
  let selectedNoteId: string | undefined;
  let nextNoteNum = 3;
  const notes: TimelineNote[] = [
    {
      id: 'note-1',
      kind: 'point',
      timestamp: Time.fromRaw(180n * MS),
      color: '#e15759',
      text: 'Cold start',
    },
    {
      id: 'note-2',
      kind: 'span',
      start: Time.fromRaw(520n * MS),
      end: Time.fromRaw(760n * MS),
      color: '#59a14f',
      text: 'Heavy GC',
    },
  ];
  const pinnedMetaById = new Map<string, DemoTrackMeta>([
    ['pin-cpu-0', {title: 'CPU 0 (pinned)'}],
    ['pin-main', {title: 'main 1001 (pinned)'}],
  ]);
  const pinnedTracks: ReadonlyArray<TrackTreeItem> = [
    {id: 'pin-cpu-0', liteLabel: 'CPU 0 (pinned)', heightPx: 24},
    {id: 'pin-main', liteLabel: 'main 1001 (pinned)', heightPx: 28},
  ];

  const rebuild = () => {
    cachedTracks = applyCollapsed(spec.tracks, collapsedIds);
  };

  const getSlicesForTrack = (id: string): SyntheticSlice[] | undefined => {
    if (id.startsWith('counter-') || id.startsWith('state-')) {
      return undefined;
    }
    return slicePool[hashString(id) % slicePool.length];
  };

  const renderTrack = ({
    ctx,
    size,
    timescale,
    track,
  }: {
    ctx: CanvasRenderingContext2D;
    size: {width: number; height: number};
    timescale: TimeScale;
    track: TrackTreeItem;
  }) => {
    const seed = hashString(track.id);
    if (track.id.startsWith('counter-')) {
      drawCounter(
        ctx,
        size.width,
        size.height,
        timescale,
        PALETTE[seed % PALETTE.length]!,
      );
    } else if (track.id.startsWith('state-')) {
      drawThreadStates(ctx, size.width, size.height, timescale, seed);
    } else {
      const slices = getSlicesForTrack(track.id);
      if (slices) {
        drawSlices(ctx, size.width, size.height, timescale, slices);
      }
    }
  };

  return {
    view: () => {
      controller.update({
        bounds,
        getVisibleWindow: () => visibleWindow,
        getAreaSelection: () => areaSelection,
        getNotes: () => notes,
        getSelectedNoteId: () => selectedNoteId,
        onPan: (delta) => {
          visibleWindow = panWindow(visibleWindow, bounds, delta);
        },
        onZoom: (ratio, center) => {
          visibleWindow = zoomWindow(visibleWindow, bounds, ratio, center);
        },
        onSelectArea: (ev) => {
          areaSelection = {start: ev.start, end: ev.end};
          record({
            type: 'selectArea',
            pane: ev.pane,
            count: ev.trackIds.length,
          });
        },
        onResizeArea: (start, end) => {
          areaSelection = {start, end};
        },
        onClearSelection: () => {
          areaSelection = undefined;
          selectedNoteId = undefined;
        },
        getSnapPoint: (_pane, track, targetTime, thresholdPx, timescale) => {
          const slices = getSlicesForTrack(track.id);
          return slices
            ? snapToSlices(slices, targetTime, thresholdPx, timescale)
            : undefined;
        },
      });

      search.update({
        panes: [
          {pane: 'pinned', tracks: pinnedTracks},
          {pane: 'main', tracks: cachedTracks},
        ],
        showHeadless,
        matchesQuery: (pane, item, needle) => {
          const meta =
            pane === 'pinned'
              ? pinnedMetaById.get(item.id)
              : spec.metaById.get(item.id);
          if (!meta) return false;
          return (
            meta.title.toLowerCase().includes(needle) ||
            (meta.subtitle !== undefined &&
              meta.subtitle.toLowerCase().includes(needle))
          );
        },
        onExpand: (_pane, item) => {
          collapsedIds.delete(item.id);
          rebuild();
        },
        getRootElement: () => rootDom,
      });

      return m(
        '',
        {
          style: {
            ...frameStyle(args, '1040px', '640px'),
            display: 'flex',
            flexDirection: 'column',
          },
        },
        m(
          '',
          {
            style: {
              display: 'flex',
              alignItems: 'center',
              gap: '8px',
              padding: '4px 8px',
              borderBottom: '1px solid var(--pf-color-border)',
              fontSize: 'var(--pf-font-size-s)',
              flexShrink: '0',
              flexWrap: 'wrap',
            },
          },
          m(
            'span',
            `${spec.totalTracks.toLocaleString()} total tracks ` +
              `(${processCount} processes, ${collapsedIds.size} collapsed groups)`,
          ),
          m(Button, {
            label: 'Expand all',
            onclick: () => {
              collapsedIds.clear();
              rebuild();
            },
          }),
          m(Button, {
            label: 'Collapse all',
            onclick: () => {
              for (const id of spec.allGroupIds) collapsedIds.add(id);
              rebuild();
            },
          }),
          m(Button, {
            label: showHeadless ? 'Hide headless' : 'Show headless',
            onclick: () => {
              showHeadless = !showHeadless;
            },
          }),
          m(
            'label',
            {style: {display: 'inline-flex', alignItems: 'center', gap: '4px'}},
            'Virtualization:',
            m(
              Select,
              {
                value: virtualization,
                onchange: (e: Event) => {
                  virtualization = (e.target as HTMLSelectElement)
                    .value as TrackTreeVirtualization;
                },
              },
              m('option', {value: 'full'}, 'full'),
              m('option', {value: 'lite'}, 'lite'),
              m('option', {value: 'none'}, 'none'),
            ),
          ),
          m(
            'span',
            {
              style: {
                marginLeft: 'auto',
                color: 'var(--pf-color-text-muted)',
              },
            },
            'Click timeline & press Mod+F to search tracks',
          ),
        ),
        m(
          '',
          {style: {flex: '1 1 auto', minHeight: '0'}},
          m(
            Timeline,
            {
              hotkeys: search.hotkeys(),
              overlay: search.renderOverlay(),
              header: makeStandardHeader(controller, bounds, {
                toolbar: makeToolbar(label, () => {
                  visibleWindow = new HighPrecisionTimeSpan(
                    HighPrecisionTime.ZERO,
                    1_000_000_000,
                  );
                }),
                getNotes: () => notes,
                getSelectedNoteId: () => selectedNoteId,
                onSelectNote: (id) => {
                  selectedNoteId = id;
                },
                onAddNote: (timestamp) => {
                  const id = `note-${nextNoteNum++}`;
                  notes.push({
                    id,
                    kind: 'point',
                    timestamp,
                    color: NOTE_COLORS[notes.length % NOTE_COLORS.length]!,
                  });
                  selectedNoteId = id;
                },
                onRenderTickmarks: (ctx, size) => {
                  ctx.fillStyle = '#fadb14';
                  for (let i = 1; i <= 12; i++) {
                    const frac = ((i * 37) % 100) / 100;
                    ctx.fillRect(size.width * frac, 0, 2, size.height);
                  }
                },
              }),
              pinned: m(TrackTree, {
                ...controller.paneBindings('pinned', {
                  onRenderTrack: renderTrack,
                }),
                tracks: pinnedTracks,
                scrollToTrackId: search.scrollToTrackId,
                onScrolledToTrack: search.onScrolledToTrack,
                highlightedTrackId: search.activeMatchId,
                renderShell: (item, state) =>
                  renderDemoShell(pinnedMetaById.get(item.id), state),
              }),
            },
            m(TrackTree, {
              ...controller.paneBindings('main', {
                onRenderTrack: renderTrack,
              }),
              className: 'pf-timeline__scrolling',
              tracks: cachedTracks,
              showHeadless,
              virtualization,
              scrollToTrackId: search.scrollToTrackId,
              onScrolledToTrack: search.onScrolledToTrack,
              highlightedTrackId: search.activeMatchId,
              getRowProps: (item) =>
                getDemoRowProps(spec.metaById.get(item.id)),
              renderShell: (item, state) =>
                renderDemoShell(spec.metaById.get(item.id), state),
              renderContent: (item, state) =>
                renderDemoContent(spec.metaById.get(item.id), state),
              onShellClick: (track, state, e) => {
                const nextCollapsed = !state.collapsed;
                const raw = spec.rawById.get(track.id) ?? track;
                const ids: string[] = [];
                if (e.shiftKey) {
                  collectSubtreeIds(raw, ids);
                } else {
                  ids.push(track.id);
                }
                for (const id of ids) {
                  if (nextCollapsed) {
                    collapsedIds.add(id);
                  } else {
                    collapsedIds.delete(id);
                  }
                }
                rebuild();
              },
            }),
          ),
        ),
      );
    },
    oncreate: ({dom}) => {
      rootDom = dom;
      controller.syncInteractions(dom);
    },
    onupdate: ({dom}) => {
      rootDom = dom;
      controller.syncInteractions(dom);
    },
    onremove: () => controller[Symbol.dispose](),
  };
}

export default {
  empty: (args) => {
    const bounds = new TimeSpan(Time.ZERO, Time.fromRaw(1_000n * MS));
    const visibleWindow = new HighPrecisionTimeSpan(
      HighPrecisionTime.ZERO,
      1_000_000_000,
    );
    const controller = new TimelineController();
    return {
      view: () => {
        controller.update({bounds, getVisibleWindow: () => visibleWindow});
        return m(
          '',
          {style: frameStyle(args, '860px', '320px')},
          m(
            Timeline,
            {
              header: makeStandardHeader(controller, bounds, {
                getNotes: () => [],
              }),
            },
            m(TrackTree, {
              ...controller.paneBindings('main'),
              className: 'pf-timeline__scrolling',
              tracks: [],
              renderShell: () => null,
              emptyState: m(EmptyState, {
                icon: 'inbox',
                title: 'Empty timeline',
              }),
            }),
          ),
        );
      },
      oncreate: ({dom}) => controller.syncInteractions(dom),
      onupdate: ({dom}) => controller.syncInteractions(dom),
      onremove: () => controller[Symbol.dispose](),
    };
  },

  interactive: (args) => {
    const bounds = new TimeSpan(Time.ZERO, Time.fromRaw(2_000n * MS));
    const controller = new TimelineController();
    const search = new TrackSearchController();
    let rootDom: Element | undefined;
    let visibleWindow = new HighPrecisionTimeSpan(
      HighPrecisionTime.ZERO,
      1_000_000_000,
    );
    let areaSelection: TimelineSpan | undefined = {
      start: Time.fromRaw(220n * MS),
      end: Time.fromRaw(520n * MS),
    };
    let selectedNoteId: string | undefined;
    let nextNoteNum = 3;
    const notes: TimelineNote[] = [
      {
        id: 'note-1',
        kind: 'point',
        timestamp: Time.fromRaw(150n * MS),
        color: '#e15759',
        text: 'Frame start',
      },
      {
        id: 'note-2',
        kind: 'span',
        start: Time.fromRaw(600n * MS),
        end: Time.fromRaw(780n * MS),
        color: '#59a14f',
        text: 'Jank window',
      },
    ];
    const collapsed = new Set<string>(['gpu']);
    const slicesByTrack = new Map<string, SyntheticSlice[]>([
      ['pin-cpu-0', makeSlices(1, 20)],
      ['cpu-0', makeSlices(1, 20)],
      ['cpu-1', makeSlices(2, 20)],
      ['main-thread', makeSlices(3, 25)],
      ['render-thread', makeSlices(4, 22)],
      ['gpu-q0', makeSlices(5, 18)],
      ['worker-0', makeSlices(6, 18)],
    ]);
    const metaById = new Map<string, DemoTrackMeta>([
      ['pin-cpu-0', {title: 'CPU 0 (pinned)'}],
      ['cpu-0', {title: 'CPU 0', chips: ['big']}],
      ['cpu-1', {title: 'CPU 1'}],
      [
        'app',
        {title: 'com.example.app (2048)', subtitle: '3 tracks', summary: true},
      ],
      ['main-thread', {title: 'main (2048)', chips: ['main thread']}],
      ['render-thread', {title: 'RenderThread (2061)'}],
      ['mem-rss', {title: 'mem.rss'}],
      ['gpu', {title: 'GPU', summary: true}],
      ['gpu-q0', {title: 'Queue 0'}],
      ['worker-0', {title: 'Async worker'}],
    ]);

    const buildTracks = (): TrackTreeItem[] => [
      {id: 'cpu-0', liteLabel: 'CPU 0', heightPx: 24},
      {id: 'cpu-1', liteLabel: 'CPU 1', heightPx: 24},
      {
        id: 'app',
        liteLabel: 'com.example.app (2048)',
        sticky: true,
        heightPx: collapsed.has('app') ? 26 : 18,
        collapsed: collapsed.has('app'),
        children: [
          {id: 'main-thread', liteLabel: 'main (2048)', heightPx: 32},
          {id: 'render-thread', liteLabel: 'RenderThread (2061)', heightPx: 28},
          {id: 'mem-rss', liteLabel: 'mem.rss', heightPx: 34},
        ],
      },
      {
        id: 'gpu',
        liteLabel: 'GPU',
        sticky: true,
        heightPx: 24,
        collapsed: collapsed.has('gpu'),
        children: [{id: 'gpu-q0', liteLabel: 'Queue 0', heightPx: 24}],
      },
      {id: 'worker-0', liteLabel: 'Async worker', heightPx: 24},
    ];

    const renderTrack = ({
      ctx,
      size,
      timescale,
      track,
    }: {
      ctx: CanvasRenderingContext2D;
      size: {width: number; height: number};
      timescale: TimeScale;
      track: TrackTreeItem;
    }) => {
      if (track.id === 'mem-rss') {
        drawCounter(ctx, size.width, size.height, timescale, '#59a14f');
        return;
      }
      const slices = slicesByTrack.get(track.id);
      if (slices) {
        drawSlices(ctx, size.width, size.height, timescale, slices);
      }
    };

    return {
      view: () => {
        controller.update({
          bounds,
          getVisibleWindow: () => visibleWindow,
          getAreaSelection: () => areaSelection,
          getNotes: () => notes,
          getSelectedNoteId: () => selectedNoteId,
          onPan: (delta) => {
            visibleWindow = panWindow(visibleWindow, bounds, delta);
          },
          onZoom: (ratio, center) => {
            visibleWindow = zoomWindow(visibleWindow, bounds, ratio, center);
          },
          onSelectArea: (ev) => {
            areaSelection = {start: ev.start, end: ev.end};
            record({type: 'selectArea', pane: ev.pane, ids: ev.trackIds});
          },
          onResizeArea: (start, end) => {
            areaSelection = {start, end};
          },
          onClearSelection: () => {
            areaSelection = undefined;
            selectedNoteId = undefined;
          },
          getSnapPoint: (_pane, track, targetTime, thresholdPx, timescale) => {
            const slices = slicesByTrack.get(track.id);
            return slices
              ? snapToSlices(slices, targetTime, thresholdPx, timescale)
              : undefined;
          },
        });

        const pinnedTracks: ReadonlyArray<TrackTreeItem> = [
          {id: 'pin-cpu-0', liteLabel: 'CPU 0 (pinned)', heightPx: 24},
        ];
        const tracks = buildTracks();
        search.update({
          panes: [
            {pane: 'pinned', tracks: pinnedTracks},
            {pane: 'main', tracks},
          ],
          matchesQuery: (_pane, item, needle) => {
            const meta = metaById.get(item.id);
            if (!meta) return false;
            return (
              meta.title.toLowerCase().includes(needle) ||
              (meta.subtitle !== undefined &&
                meta.subtitle.toLowerCase().includes(needle))
            );
          },
          onExpand: (_pane, item) => {
            collapsed.delete(item.id);
          },
          getRootElement: () => rootDom,
        });

        return m(
          '',
          {style: frameStyle(args)},
          m(
            Timeline,
            {
              hotkeys: search.hotkeys(),
              overlay: search.renderOverlay(),
              header: makeStandardHeader(controller, bounds, {
                toolbar: makeToolbar('Pure Timeline', () => {
                  visibleWindow = new HighPrecisionTimeSpan(
                    HighPrecisionTime.ZERO,
                    1_000_000_000,
                  );
                }),
                getNotes: () => notes,
                getSelectedNoteId: () => selectedNoteId,
                onSelectNote: (id) => {
                  selectedNoteId = id;
                  record({type: 'selectNote', id});
                },
                onAddNote: (timestamp) => {
                  const id = `note-${nextNoteNum++}`;
                  notes.push({
                    id,
                    kind: 'point',
                    timestamp,
                    color: NOTE_COLORS[notes.length % NOTE_COLORS.length]!,
                  });
                  selectedNoteId = id;
                  record({type: 'addNote', id});
                },
                onRenderTickmarks: (ctx, size) => {
                  ctx.fillStyle = '#fadb14';
                  ctx.fillRect(size.width * 0.25, 0, 3, size.height);
                  ctx.fillRect(size.width * 0.68, 0, 3, size.height);
                },
              }),
              pinned: m(TrackTree, {
                ...controller.paneBindings('pinned', {
                  onRenderTrack: renderTrack,
                }),
                tracks: pinnedTracks,
                scrollToTrackId: search.scrollToTrackId,
                onScrolledToTrack: search.onScrolledToTrack,
                highlightedTrackId: search.activeMatchId,
                renderShell: (item, state) =>
                  renderDemoShell(metaById.get(item.id), state),
              }),
            },
            m(TrackTree, {
              ...controller.paneBindings('main', {
                onRenderTrack: renderTrack,
              }),
              className: 'pf-timeline__scrolling',
              tracks,
              scrollToTrackId: search.scrollToTrackId,
              onScrolledToTrack: search.onScrolledToTrack,
              highlightedTrackId: search.activeMatchId,
              getRowProps: (item) => getDemoRowProps(metaById.get(item.id)),
              renderShell: (item, state) =>
                renderDemoShell(metaById.get(item.id), state),
              renderContent: (item, state) =>
                renderDemoContent(metaById.get(item.id), state),
              onShellClick: (track, state) => {
                if (!state.collapsed) {
                  collapsed.add(track.id);
                } else {
                  collapsed.delete(track.id);
                }
              },
            }),
          ),
        );
      },
      oncreate: ({dom}) => {
        rootDom = dom;
        controller.syncInteractions(dom);
      },
      onupdate: ({dom}) => {
        rootDom = dom;
        controller.syncInteractions(dom);
      },
      onremove: () => controller[Symbol.dispose](),
    };
  },

  // Massive interactive timeline (~5,173 tracks by default via ?processes=120)
  // with pinned tracks, notes, stacked sticky summary groups, 6-level nesting,
  // mixed summary/non-summary nesting, headless wrappers, empty groups, full
  // virtualization toggle, pan/zoom, area selection, snapping, and Mod+F track
  // search.
  huge_nested: (args) => makeLargeTimelineFixture(args, 120, 'Huge Timeline'),

  massive_100k: (args) => makeLargeTimelineFixture(args, 2326, '100k Timeline'),
} satisfies FixtureModule;
