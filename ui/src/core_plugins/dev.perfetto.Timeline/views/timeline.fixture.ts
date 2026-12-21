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
import {EmptyState} from '../../../widgets/empty_state';
import {
  Timeline,
  type TimelineAreaSelection,
  type TimelineNote,
} from './timeline';
import type {TrackTreeItem, TrackTreeVirtualization} from './track_tree';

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
      collapsible: hasChildren,
      collapsed: isCollapsed,
      children: hasChildren
        ? applyCollapsed(item.children!, collapsedIds)
        : undefined,
    };
  });
}

function buildHugeTimelineSpec(processCount: number) {
  const tracks: TrackTreeItem[] = [];
  const initialCollapsed = new Set<string>();
  const allGroupIds: string[] = [];
  const rawById = new Map<string, TrackTreeItem>();
  let totalTracks = 0;

  const reg = (item: TrackTreeItem): TrackTreeItem => {
    totalTracks++;
    rawById.set(item.id, item);
    if (item.children && item.children.length > 0) {
      allGroupIds.push(item.id);
    }
    return item;
  };

  for (let cpu = 0; cpu < 8; cpu++) {
    tracks.push(
      reg({
        id: `cpu-${cpu}`,
        title: `CPU ${cpu}`,
        heightPx: 24,
        chips: cpu >= 6 ? ['big'] : undefined,
      }),
    );
  }

  tracks.push(
    reg({
      id: 'headless-global',
      title: 'Global Counters (headless)',
      headless: true,
      summary: true,
      children: ['MemAvailable', 'SwapCached', 'IonHeap', 'GpuMemory'].map(
        (name) =>
          reg({
            id: `counter-global-${name}`,
            title: name,
            subtitle: 'Global counter',
            heightPx: 30,
          }),
      ),
    }),
  );

  for (let p = 0; p < processCount; p++) {
    const pid = 1000 + p * 7;
    const procId = `proc-${p}`;
    const variant = p % 5;
    const children: TrackTreeItem[] = [];

    if (variant === 0) {
      // Deep 6-level nesting: summary -> summary -> non-summary -> non-summary -> leaf.
      children.push(
        reg({
          id: `${procId}-sub-summary`,
          title: 'Nested summary group',
          subtitle: 'Stacked sticky header',
          summary: true,
          heightPx: 20,
          children: [
            reg({
              id: `${procId}-deep-3`,
              title: 'Level 3 parent track',
              heightPx: 22,
              children: [
                reg({
                  id: `${procId}-deep-4`,
                  title: 'Level 4 parent track',
                  heightPx: 22,
                  children: [
                    reg({
                      id: `${procId}-deep-5`,
                      title: 'Level 5 leaf',
                      heightPx: 20,
                    }),
                  ],
                }),
              ],
            }),
          ],
        }),
      );
    } else if (variant === 1) {
      // Mixed nesting: non-summary counter parent containing a summary subgroup.
      children.push(
        reg({
          id: `counter-${procId}-mixed-parent`,
          title: 'Non-summary parent track',
          heightPx: 28,
          children: [
            reg({
              id: `${procId}-mixed-summary`,
              title: 'Sub-summary inside track',
              summary: true,
              heightPx: 20,
              children: [0, 1, 2].map((k) =>
                reg({
                  id: `${procId}-mixed-leaf-${k}`,
                  title: `Worker slice ${k}`,
                  heightPx: 18 + (k % 2) * 10,
                }),
              ),
            }),
          ],
        }),
      );
    } else if (variant === 2) {
      children.push(
        reg({
          id: `${procId}-empty-sub`,
          title: 'Empty subgroup',
          summary: true,
          heightPx: 20,
          children: [],
        }),
      );
    }

    children.push(
      reg({
        id: `counter-${procId}-rss`,
        title: 'mem.rss',
        heightPx: 30,
      }),
    );

    const threadCount = 18;
    for (let t = 0; t < threadCount; t++) {
      const tid = pid + t + 1;
      const isMain = t === 0;
      const isErrored = p === 1 && t === 3;
      const sliceId = `${procId}-t${t}-slices`;
      const stateId = `state-${procId}-t${t}`;

      const stateTrack = reg({
        id: stateId,
        title: `Thread state ${tid}`,
        heightPx: 18,
      });
      const sliceTrack = reg({
        id: sliceId,
        title: isMain ? `main ${tid}` : `Thread-${t} ${tid}`,
        chips: isMain ? ['main thread'] : undefined,
        heightPx: isMain ? 44 : 20 + (t % 3) * 8,
        selected: p === 0 && (t === 1 || t === 2),
        error: isErrored ? new Error('Simulated track crash') : undefined,
        buttons: () => [
          m(Button, {
            className: 'pf-visible-on-hover',
            icon: Icons.Pin,
            title: 'Pin track',
            onclick: () => record({type: 'pin', id: sliceId}),
          }),
        ],
      });

      if (t % 6 === 0) {
        children.push(
          reg({
            id: `${procId}-tg-${t}`,
            title: isMain ? `Main thread (${tid})` : `Thread group ${t}`,
            summary: true,
            heightPx: 18,
            children: [stateTrack, sliceTrack],
          }),
        );
      } else {
        children.push(stateTrack, sliceTrack);
      }
    }

    if (p % 4 === 3) {
      initialCollapsed.add(procId);
    }

    tracks.push(
      reg({
        id: procId,
        title: `com.example.service_${p} (${pid})`,
        subtitle: `${threadCount} threads`,
        summary: true,
        heightPx: 24,
        chips:
          p === 0 ? ['foreground'] : p % 10 === 0 ? ['browser'] : undefined,
        children,
      }),
    );
  }

  return {tracks, initialCollapsed, allGroupIds, rawById, totalTracks};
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
  let showHeadless = args.showHeadless === 'true';
  let virtualization: TrackTreeVirtualization =
    args.virtualization === 'none' ? 'none' : 'lite';
  let cachedTracks = applyCollapsed(spec.tracks, collapsedIds);
  let visibleWindow = new HighPrecisionTimeSpan(
    HighPrecisionTime.ZERO,
    1_000_000_000,
  );
  let areaSelection: TimelineAreaSelection | undefined;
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
  const pinnedTracks: ReadonlyArray<TrackTreeItem> = [
    {id: 'pin-cpu-0', title: 'CPU 0 (pinned)', heightPx: 24},
    {id: 'pin-main', title: 'main 1001 (pinned)', heightPx: 28},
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

  return {
    view: () =>
      m(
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
          m(Button, {
            label: `Virtualization: ${virtualization}`,
            onclick: () => {
              virtualization = virtualization === 'lite' ? 'none' : 'lite';
            },
          }),
        ),
        m(
          '',
          {style: {flex: '1 1 auto', minHeight: '0'}},
          m(Timeline, {
            bounds,
            getVisibleWindow: () => visibleWindow,
            pinnedTracks,
            tracks: cachedTracks,
            showHeadless,
            virtualization,
            toolbar: m(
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
                onclick: () => {
                  visibleWindow = new HighPrecisionTimeSpan(
                    HighPrecisionTime.ZERO,
                    1_000_000_000,
                  );
                },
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
            ),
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
            getSnapPoint: (
              _pane,
              track,
              targetTime,
              thresholdPx,
              timescale,
            ) => {
              const slices = getSlicesForTrack(track.id);
              return slices
                ? snapToSlices(slices, targetTime, thresholdPx, timescale)
                : undefined;
            },
            onCollapsedChanged: (_pane, track, nextCollapsed, shiftKey) => {
              const raw = spec.rawById.get(track.id) ?? track;
              const ids: string[] = [];
              if (shiftKey) {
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
            onRenderTrack: ({ctx, size, timescale, track}) => {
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
            },
            onRenderTickmarks: (ctx, size) => {
              ctx.fillStyle = '#fadb14';
              for (let i = 1; i <= 12; i++) {
                const frac = ((i * 37) % 100) / 100;
                ctx.fillRect(size.width * frac, 0, 2, size.height);
              }
            },
          }),
        ),
      ),
  };
}

export default {
  // Empty timeline with header ruler and empty state.
  empty: (args) => {
    const bounds = new TimeSpan(Time.ZERO, Time.fromRaw(1_000n * MS));
    const visibleWindow = new HighPrecisionTimeSpan(
      HighPrecisionTime.ZERO,
      1_000_000_000,
    );
    return {
      view: () =>
        m(
          '',
          {style: frameStyle(args, '860px', '320px')},
          m(Timeline, {
            bounds,
            getVisibleWindow: () => visibleWindow,
            tracks: [],
            emptyState: m(EmptyState, {
              icon: 'inbox',
              title: 'Empty timeline',
            }),
          }),
        ),
    };
  },

  // Full interactive pure timeline with header ruler, notes, pinned tracks,
  // nested scrolling tracks, pan/zoom, drag area selection, handle resize,
  // and slice-edge snapping — no TraceImpl or WASM.
  interactive: (args) => {
    const bounds = new TimeSpan(Time.ZERO, Time.fromRaw(2_000n * MS));
    let visibleWindow = new HighPrecisionTimeSpan(
      HighPrecisionTime.ZERO,
      1_000_000_000,
    );
    let areaSelection: TimelineAreaSelection | undefined = {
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

    const pan = (delta: number) => {
      const nextStart = Math.max(
        0,
        Math.min(
          Number(bounds.duration) - visibleWindow.duration,
          visibleWindow.start.toNumber() + delta,
        ),
      );
      visibleWindow = new HighPrecisionTimeSpan(
        new HighPrecisionTime(Time.fromRaw(BigInt(Math.round(nextStart)))),
        visibleWindow.duration,
      );
    };

    const zoom = (ratio: number, centerPoint: number) => {
      const nextDur = Math.max(
        1_000_000,
        Math.min(Number(bounds.duration), visibleWindow.duration * ratio),
      );
      const center =
        visibleWindow.start.toNumber() + visibleWindow.duration * centerPoint;
      const nextStart = Math.max(
        0,
        Math.min(
          Number(bounds.duration) - nextDur,
          center - nextDur * centerPoint,
        ),
      );
      visibleWindow = new HighPrecisionTimeSpan(
        new HighPrecisionTime(Time.fromRaw(BigInt(Math.round(nextStart)))),
        nextDur,
      );
    };

    const buildTracks = (): TrackTreeItem[] => [
      {id: 'cpu-0', title: 'CPU 0', heightPx: 24, chips: ['big']},
      {id: 'cpu-1', title: 'CPU 1', heightPx: 24},
      {
        id: 'app',
        title: 'com.example.app (2048)',
        subtitle: '3 tracks',
        summary: true,
        heightPx: collapsed.has('app') ? 26 : 18,
        collapsed: collapsed.has('app'),
        children: [
          {
            id: 'main-thread',
            title: 'main (2048)',
            heightPx: 32,
            chips: ['main thread'],
          },
          {
            id: 'render-thread',
            title: 'RenderThread (2061)',
            heightPx: 28,
          },
          {id: 'mem-rss', title: 'mem.rss', heightPx: 34},
        ],
      },
      {
        id: 'gpu',
        title: 'GPU',
        summary: true,
        heightPx: 24,
        collapsed: collapsed.has('gpu'),
        children: [{id: 'gpu-q0', title: 'Queue 0', heightPx: 24}],
      },
      {id: 'worker-0', title: 'Async worker', heightPx: 24},
    ];

    return {
      view: () =>
        m(
          '',
          {style: frameStyle(args)},
          m(Timeline, {
            bounds,
            getVisibleWindow: () => visibleWindow,
            pinnedTracks: [
              {id: 'pin-cpu-0', title: 'CPU 0 (pinned)', heightPx: 24},
            ],
            tracks: buildTracks(),
            toolbar: m(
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
                onclick: () => {
                  visibleWindow = new HighPrecisionTimeSpan(
                    HighPrecisionTime.ZERO,
                    1_000_000_000,
                  );
                },
              }),
              m(
                'span',
                {
                  style: {
                    fontSize: '11px',
                    color: 'var(--pf-color-text-muted)',
                  },
                },
                'Pure Timeline',
              ),
            ),
            getAreaSelection: () => areaSelection,
            getNotes: () => notes,
            getSelectedNoteId: () => selectedNoteId,
            onPan: pan,
            onZoom: zoom,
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
            getSnapPoint: (
              _pane,
              track,
              targetTime,
              thresholdPx,
              timescale,
            ) => {
              const slices = slicesByTrack.get(track.id);
              if (!slices) return undefined;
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
            },
            onCollapsedChanged: (_pane, track, nextCollapsed) => {
              if (nextCollapsed) {
                collapsed.add(track.id);
              } else {
                collapsed.delete(track.id);
              }
            },
            onRenderTrack: ({ctx, size, timescale, track}) => {
              if (track.id === 'mem-rss') {
                drawCounter(ctx, size.width, size.height, timescale, '#59a14f');
                return;
              }
              const slices = slicesByTrack.get(track.id);
              if (slices) {
                drawSlices(ctx, size.width, size.height, timescale, slices);
              }
            },
            onRenderTickmarks: (ctx, size) => {
              ctx.fillStyle = '#fadb14';
              ctx.fillRect(size.width * 0.25, 0, 3, size.height);
              ctx.fillRect(size.width * 0.68, 0, 3, size.height);
            },
          }),
        ),
    };
  },

  // Massive interactive timeline (~5,173 tracks by default via ?processes=120)
  // with pinned tracks, notes, stacked sticky summary groups, 6-level nesting,
  // mixed summary/non-summary nesting, headless wrappers, empty groups, lite
  // virtualization toggle, pan/zoom, area selection, and snapping.
  huge_nested: (args) => makeLargeTimelineFixture(args, 120, 'Huge Timeline'),

  // Stress fixture with ~100,033 tracks by default (?processes=2326).
  massive_100k: (args) => makeLargeTimelineFixture(args, 2326, '100k Timeline'),
} satisfies FixtureModule;
