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

// Component harness fixtures for TrackTree. Only bundled into the component
// harness (ui/build --enable-component-harness), never shipped.

import m from 'mithril';
import {classNames} from '../../../base/classnames';
import {Icons} from '../../../base/semantic_icons';
import {
  type FixtureArgs,
  type FixtureModule,
  record,
} from '../../../component_harness/registry';
import {Button} from '../../../widgets/button';
import {EmptyState} from '../../../widgets/empty_state';
import {
  type TrackTreeCanvasDrawContext,
  type TrackTreeItem,
  type TrackTreeMovePosition,
  type TrackTreeOverlayDrawContext,
  TrackTree,
  type TrackTreeVirtualization,
} from './track_tree';

const SLICE_PALETTE = [
  '#4e79a7',
  '#f28e2b',
  '#e15759',
  '#76b7b2',
  '#59a14f',
  '#edc948',
  '#b07aa1',
  '#ff9da7',
];

const SLICE_LABELS = [
  'Choreographer#doFrame',
  'RenderThread::draw',
  'binder_transaction',
  'SQLite::step',
  'LayoutPass',
  'DecodeImage',
  'GC::ConcurrentMark',
  'VSync',
  'Measure',
  'SwapBuffers',
];

function mulberry32(seed: number): () => number {
  let a = seed >>> 0;
  return () => {
    a = (a + 0x6d2b79f5) >>> 0;
    let t = Math.imul(a ^ (a >>> 15), 1 | a);
    t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
    return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
  };
}

function hashString(s: string): number {
  let h = 2166136261;
  for (let i = 0; i < s.length; i++) {
    h ^= s.charCodeAt(i);
    h = Math.imul(h, 16777619);
  }
  return h >>> 0;
}

function drawGridlines({
  ctx,
  contentRect,
  canvasRect,
}: TrackTreeOverlayDrawContext): void {
  const stepPx = 100;
  ctx.save();
  ctx.fillStyle = 'rgba(128, 128, 128, 0.18)';
  for (let x = contentRect.left; x < contentRect.right; x += stepPx) {
    ctx.fillRect(Math.floor(x), canvasRect.top, 1, canvasRect.height);
  }
  ctx.restore();
}

function drawSyntheticSlices(
  {ctx, size}: TrackTreeCanvasDrawContext,
  seed: number,
  rows = 1,
): void {
  const rand = mulberry32(seed);
  const padY = 2;
  const rowGap = 1;
  const rowH = Math.max(
    6,
    Math.floor((size.height - padY * 2 - rowGap * (rows - 1)) / rows),
  );
  ctx.font = '10px sans-serif';
  ctx.textBaseline = 'middle';

  for (let r = 0; r < rows; r++) {
    const y = padY + r * (rowH + rowGap);
    let x = Math.floor(rand() * 35);
    while (x < size.width - 8) {
      const w = Math.floor(14 + rand() * 110);
      const clampedW = Math.min(w, size.width - x - 1);
      if (clampedW > 2) {
        const color = SLICE_PALETTE[Math.floor(rand() * SLICE_PALETTE.length)]!;
        ctx.fillStyle = color;
        ctx.fillRect(x, y, clampedW, rowH);
        if (clampedW >= 42 && rowH >= 12) {
          const label = SLICE_LABELS[Math.floor(rand() * SLICE_LABELS.length)]!;
          ctx.fillStyle = '#ffffff';
          ctx.save();
          ctx.beginPath();
          ctx.rect(x + 3, y, clampedW - 6, rowH);
          ctx.clip();
          ctx.fillText(label, x + 3, y + rowH / 2 + 0.5);
          ctx.restore();
        }
      }
      x += w + Math.floor(3 + rand() * 28);
    }
  }
}

function drawSyntheticCounter(
  {ctx, size}: TrackTreeCanvasDrawContext,
  seed: number,
  color = '#4e79a7',
): void {
  const rand = mulberry32(seed);
  const step = 12;
  const baseline = size.height - 2;
  const maxH = Math.max(4, size.height - 5);
  let value = 0.25 + rand() * 0.5;

  ctx.save();
  ctx.beginPath();
  ctx.moveTo(0, baseline);
  for (let x = 0; x <= size.width + step; x += step) {
    value = Math.max(0.05, Math.min(0.95, value + (rand() - 0.5) * 0.35));
    const y = baseline - value * maxH;
    ctx.lineTo(x, y);
  }
  ctx.lineTo(size.width, baseline);
  ctx.closePath();
  ctx.fillStyle = color;
  ctx.globalAlpha = 0.35;
  ctx.fill();
  ctx.globalAlpha = 0.9;
  ctx.strokeStyle = color;
  ctx.lineWidth = 1;
  ctx.stroke();
  ctx.restore();
}

function drawThreadStates(
  {ctx, size}: TrackTreeCanvasDrawContext,
  seed: number,
): void {
  const rand = mulberry32(seed);
  const states = ['#389e0d', '#99ba36', '#fa8c16', '#cf1322', '#bfbfbf'];
  const y = 3;
  const h = Math.max(4, size.height - 6);
  let x = 0;
  while (x < size.width) {
    const w = Math.floor(6 + rand() * 54);
    ctx.fillStyle = states[Math.floor(rand() * states.length)]!;
    ctx.fillRect(x, y, Math.min(w, size.width - x), h);
    x += w;
  }
}

function collectSubtreeIds(track: TrackTreeItem, out: string[]): void {
  out.push(track.id);
  if (track.children) {
    for (const child of track.children) {
      collectSubtreeIds(child, out);
    }
  }
}

function moveTrackInTree(
  tracks: ReadonlyArray<TrackTreeItem>,
  draggedId: string,
  targetId: string,
  position: TrackTreeMovePosition,
): TrackTreeItem[] {
  if (draggedId === targetId) return [...tracks];

  let extracted: TrackTreeItem | undefined;
  const remove = (list: ReadonlyArray<TrackTreeItem>): TrackTreeItem[] => {
    const next: TrackTreeItem[] = [];
    for (const item of list) {
      if (item.id === draggedId) {
        extracted = item;
        continue;
      }
      if (item.children) {
        const nextChildren = remove(item.children);
        next.push(
          nextChildren === item.children
            ? item
            : {...item, children: nextChildren},
        );
      } else {
        next.push(item);
      }
    }
    return next;
  };

  const without = remove(tracks);
  if (!extracted) return [...tracks];

  // Guard against dropping an ancestor inside its own descendant.
  const subtreeIds: string[] = [];
  collectSubtreeIds(extracted, subtreeIds);
  if (subtreeIds.includes(targetId)) return [...tracks];

  const insert = (list: ReadonlyArray<TrackTreeItem>): TrackTreeItem[] => {
    const next: TrackTreeItem[] = [];
    for (const item of list) {
      if (item.id === targetId) {
        if (position === 'before') {
          next.push(extracted!, item);
        } else if (position === 'after') {
          next.push(item, extracted!);
        } else {
          next.push({
            ...item,
            collapsed: false,
            children: [...(item.children ?? []), extracted!],
          });
        }
      } else if (item.children) {
        next.push({...item, children: insert(item.children)});
      } else {
        next.push(item);
      }
    }
    return next;
  };

  return insert(without);
}

function parsePositiveInt(
  value: string | undefined,
  fallback: number,
  min = 1,
  max = 5000,
): number {
  if (value === undefined) return fallback;
  const parsed = Number.parseInt(value, 10);
  if (!Number.isFinite(parsed)) return fallback;
  return Math.max(min, Math.min(max, parsed));
}

function frameStyle(
  args: FixtureArgs,
  defaultWidth: string,
  defaultHeight: string,
): Record<string, string> {
  return {
    width: args.width ?? defaultWidth,
    height: args.height ?? defaultHeight,
    border: '1px solid var(--pf-color-border)',
    background: 'var(--pf-color-background)',
    display: 'flex',
    flexDirection: 'column',
  };
}

function applyCollapsed(
  items: ReadonlyArray<TrackTreeItem>,
  collapsedIds: ReadonlySet<string>,
): TrackTreeItem[] {
  return items.map((item) => ({
    ...item,
    collapsed: collapsedIds.has(item.id),
    ...(item.children
      ? {children: applyCollapsed(item.children, collapsedIds)}
      : {}),
  }));
}

interface HugeTreeSpec {
  readonly tracks: ReadonlyArray<TrackTreeItem>;
  readonly initialCollapsed: Set<string>;
  readonly allGroupIds: ReadonlyArray<string>;
  readonly totalTracks: number;
}

function buildHugeNestedTree(processCount: number): HugeTreeSpec {
  const tracks: TrackTreeItem[] = [];
  const initialCollapsed = new Set<string>();
  const allGroupIds: string[] = [];
  let totalTracks = 0;

  const count = (item: TrackTreeItem): TrackTreeItem => {
    totalTracks++;
    if (item.children && item.children.length > 0) {
      allGroupIds.push(item.id);
    }
    return item;
  };

  // 1. Flat top-level CPU tracks.
  for (let cpu = 0; cpu < 8; cpu++) {
    const id = `cpu-${cpu}`;
    tracks.push(
      count({
        id,
        title: `CPU ${cpu}`,
        heightPx: 24,
        chips: cpu >= 6 ? ['big'] : undefined,
        onRender: (ctx) => drawSyntheticSlices(ctx, hashString(id), 1),
      }),
    );
  }

  // 2. Global memory counters inside a headless wrapper (hoisted to root).
  const headlessCounters: TrackTreeItem[] = [
    'MemAvailable',
    'SwapCached',
    'IonHeap',
    'GpuMemory',
  ].map((name, i) => {
    const id = `global-counter-${name}`;
    return count({
      id,
      title: name,
      subtitle: 'Global counter (inside headless group)',
      heightPx: 30,
      onRender: (ctx) =>
        drawSyntheticCounter(
          ctx,
          hashString(id),
          SLICE_PALETTE[i % SLICE_PALETTE.length],
        ),
    });
  });
  tracks.push(
    count({
      id: 'headless-global-counters',
      title: 'Headless Global Counters',
      headless: true,
      summary: true,
      children: headlessCounters,
    }),
  );

  // 3. Many processes with varied nesting combinations.
  for (let p = 0; p < processCount; p++) {
    const pid = 1000 + p * 7;
    const procId = `proc-${p}`;
    const variant = p % 5;
    const children: TrackTreeItem[] = [];

    if (variant === 0) {
      // Deeply nested summary -> summary -> non-summary parent -> leaf chain
      // (up to 6 levels deep).
      const chainLeaf = count({
        id: `${procId}-deep-5`,
        title: 'Level 5 leaf',
        heightPx: 20,
        onRender: (ctx) => drawSyntheticSlices(ctx, hashString(procId) + 55, 1),
      });
      const chain4 = count({
        id: `${procId}-deep-4`,
        title: 'Level 4 non-summary parent',
        heightPx: 22,
        onRender: (ctx) => drawSyntheticSlices(ctx, hashString(procId) + 44, 1),
        children: [chainLeaf],
      });
      const chain3 = count({
        id: `${procId}-deep-3`,
        title: 'Level 3 non-summary parent',
        heightPx: 22,
        onRender: (ctx) => drawSyntheticSlices(ctx, hashString(procId) + 33, 1),
        children: [chain4],
      });
      const nestedSummary = count({
        id: `${procId}-sub-summary`,
        title: 'Nested summary group',
        subtitle: 'Stacked sticky header',
        summary: true,
        heightPx: 20,
        children: [chain3],
      });
      children.push(nestedSummary);
    } else if (variant === 1) {
      // Non-summary parent containing a summary subgroup (mixed nesting).
      const innerSummary = count({
        id: `${procId}-mixed-summary`,
        title: 'Sub-summary inside track',
        summary: true,
        heightPx: 20,
        children: [0, 1, 2].map((k) =>
          count({
            id: `${procId}-mixed-leaf-${k}`,
            title: `Worker slice ${k}`,
            heightPx: 18 + (k % 2) * 10,
            onRender: (ctx) =>
              drawSyntheticSlices(ctx, hashString(`${procId}-${k}`), 1),
          }),
        ),
      });
      children.push(
        count({
          id: `${procId}-mixed-parent`,
          title: 'Non-summary parent track',
          heightPx: 28,
          onRender: (ctx) =>
            drawSyntheticCounter(ctx, hashString(procId) + 9, '#59a14f'),
          children: [innerSummary],
        }),
      );
    } else if (variant === 2) {
      // Empty summary subgroup alongside regular tracks.
      children.push(
        count({
          id: `${procId}-empty-sub`,
          title: 'Empty subgroup',
          summary: true,
          heightPx: 20,
          children: [],
        }),
      );
    }

    // Add memory counter and thread tracks (with paired state + slice tracks).
    const rssId = `${procId}-rss`;
    children.push(
      count({
        id: rssId,
        title: 'mem.rss',
        heightPx: 32,
        onRender: (ctx) =>
          drawSyntheticCounter(ctx, hashString(rssId), '#76b7b2'),
      }),
    );

    const threadCount = 18;
    for (let t = 0; t < threadCount; t++) {
      const tid = pid + t + 1;
      const stateId = `${procId}-t${t}-state`;
      const sliceId = `${procId}-t${t}-slices`;
      const isMain = t === 0;
      const isErrored = p === 1 && t === 3;
      const isHighlighted = p === 0 && t === 4;
      const isSelected = p === 0 && (t === 1 || t === 2);

      const sliceTrack = count({
        id: sliceId,
        title: isMain ? `main ${tid}` : `Thread-${t} ${tid}`,
        chips: isMain ? ['main thread'] : undefined,
        heightPx: isMain ? 48 : 20 + (t % 3) * 8,
        highlight: isHighlighted,
        selected: isSelected,
        error: isErrored ? new Error('Simulated track crash') : undefined,
        onRender: isErrored
          ? undefined
          : (ctx) =>
              drawSyntheticSlices(
                ctx,
                hashString(sliceId),
                isMain ? 3 : 1 + (t % 2),
              ),
        buttons: () => [
          m(Button, {
            className: 'pf-visible-on-hover',
            icon: Icons.Pin,
            title: 'Pin track',
            onclick: () => record({type: 'pin', id: sliceId}),
          }),
        ],
      });

      const stateTrack = count({
        id: stateId,
        title: `Thread state ${tid}`,
        heightPx: 18,
        selected: isSelected,
        onRender: (ctx) => drawThreadStates(ctx, hashString(stateId)),
      });

      if (t % 6 === 0) {
        // Group every 6th thread under a thread-level subgroup.
        const tgId = `${procId}-tg-${t}`;
        children.push(
          count({
            id: tgId,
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

    const startCollapsed = p % 4 === 3;
    if (startCollapsed) {
      initialCollapsed.add(procId);
    }

    tracks.push(
      count({
        id: procId,
        title: `com.example.service_${p} (${pid})`,
        subtitle: `${threadCount} threads`,
        summary: true,
        heightPx: 24,
        chips:
          p === 0 ? ['foreground'] : p % 10 === 0 ? ['browser'] : undefined,
        onRender: (ctx) => drawSyntheticSlices(ctx, hashString(procId), 1),
        children,
      }),
    );
  }

  return {tracks, initialCollapsed, allGroupIds, totalTracks};
}

export default {
  // Empty track list showing the provided emptyState placeholder.
  empty: (args) => ({
    view: () =>
      m(
        '',
        {style: frameStyle(args, '800px', '280px')},
        m(TrackTree, {
          tracks: [],
          emptyState: m(EmptyState, {
            icon: 'inbox',
            title: 'No tracks to display',
          }),
        }),
      ),
  }),

  // Small flat list with varying track heights, chips, subtitles, lazy buttons,
  // canvas rendering (slices, counters, thread states), and hover tooltips.
  small_flat: (args) => {
    const pinned = new Set<string>(['flat-cpu-0']);
    let selectedId: string | undefined = 'flat-cpu-1';

    const makePinButton = (id: string) => {
      const isPinned = pinned.has(id);
      return m(Button, {
        className: classNames(!isPinned && 'pf-visible-on-hover'),
        icon: Icons.Pin,
        iconFilled: isPinned,
        title: isPinned ? 'Unpin' : 'Pin',
        onclick: () => {
          if (pinned.has(id)) {
            pinned.delete(id);
          } else {
            pinned.add(id);
          }
          record({type: 'pin', id, pinned: pinned.has(id)});
        },
      });
    };

    const specs: ReadonlyArray<{
      id: string;
      title: string;
      subtitle?: string;
      heightPx: number;
      chips?: string[];
      kind: 'slice' | 'counter' | 'state';
      rows?: number;
      color?: string;
    }> = [
      {
        id: 'flat-cpu-0',
        title: 'CPU 0',
        heightPx: 24,
        chips: ['little'],
        kind: 'slice',
      },
      {
        id: 'flat-cpu-1',
        title: 'CPU 1',
        heightPx: 24,
        chips: ['big'],
        kind: 'slice',
      },
      {
        id: 'flat-state',
        title: 'Main thread state',
        heightPx: 18,
        kind: 'state',
      },
      {
        id: 'flat-slices',
        title: 'Choreographer / UI slices',
        subtitle: '3 nested depths',
        heightPx: 54,
        chips: ['main thread'],
        kind: 'slice',
        rows: 3,
      },
      {
        id: 'flat-mem',
        title: 'mem.rss',
        subtitle: 'Resident set size',
        heightPx: 38,
        kind: 'counter',
        color: '#59a14f',
      },
      {
        id: 'flat-gpu',
        title: 'GPU frequency',
        heightPx: 32,
        kind: 'counter',
        color: '#f28e2b',
      },
    ];

    return {
      view: () =>
        m(
          '',
          {style: frameStyle(args, '860px', '300px')},
          m(TrackTree, {
            tracks: specs.map((s): TrackTreeItem => ({
              id: s.id,
              title: s.title,
              subtitle: s.subtitle,
              heightPx: s.heightPx,
              chips: s.chips,
              selected: selectedId === s.id,
              buttons: () => [makePinButton(s.id)],
              onRender: (ctx) => {
                const seed = hashString(s.id);
                if (s.kind === 'counter') {
                  drawSyntheticCounter(ctx, seed, s.color);
                } else if (s.kind === 'state') {
                  drawThreadStates(ctx, seed);
                } else {
                  drawSyntheticSlices(ctx, seed, s.rows ?? 1);
                }
              },
              renderTooltip: () => m('', `${s.title} (${s.heightPx}px)`),
              onContentClick: (pos) => {
                selectedId = s.id;
                record({type: 'click', id: s.id, x: Math.round(pos.x)});
                return true;
              },
            })),
            onRenderBackground: drawGridlines,
          }),
        ),
    };
  },

  // Small list highlighting TrackShell visual states: selected, highlighted,
  // errored, collapsed & expanded summary headers, and a headless wrapper.
  small_states: (args) => {
    const shellWidthPx =
      args.shellWidth !== undefined
        ? parsePositiveInt(args.shellWidth, 250, 120, 500)
        : undefined;
    const showHeadless = args.showHeadless === 'true';

    const tracks: ReadonlyArray<TrackTreeItem> = [
      {
        id: 'st-normal',
        title: 'Normal track',
        heightPx: 24,
        onRender: (ctx) => drawSyntheticSlices(ctx, 101, 1),
      },
      {
        id: 'st-selected',
        title: 'Selected track',
        heightPx: 24,
        selected: true,
        onRender: (ctx) => drawSyntheticSlices(ctx, 102, 1),
      },
      {
        id: 'st-highlight',
        title: 'Highlighted track (search match)',
        heightPx: 24,
        highlight: true,
        onRender: (ctx) => drawSyntheticSlices(ctx, 103, 1),
      },
      {
        id: 'st-error',
        title: 'Crashed track',
        heightPx: 28,
        pluginId: 'com.example.Broken',
        error: new Error('SQL error: no such table: missing_table'),
      },
      {
        id: 'st-summary-collapsed',
        title: 'Collapsed summary group',
        subtitle: 'Shows summary canvas when collapsed',
        summary: true,
        collapsed: true,
        heightPx: 28,
        onRender: (ctx) => drawSyntheticSlices(ctx, 104, 1),
        children: [
          {
            id: 'st-summary-collapsed-child',
            title: 'Hidden child',
            heightPx: 20,
          },
        ],
      },
      {
        id: 'st-summary-expanded',
        title: 'Expanded summary group',
        subtitle: 'Subtitle shown in content area',
        summary: true,
        collapsed: false,
        heightPx: 22,
        children: [
          {
            id: 'st-summary-expanded-child',
            title: 'Child inside expanded summary',
            heightPx: 24,
            onRender: (ctx) => drawSyntheticCounter(ctx, 105, '#b07aa1'),
          },
        ],
      },
      {
        id: 'st-headless',
        title: 'Headless container',
        headless: true,
        summary: true,
        children: [
          {
            id: 'st-headless-child',
            title: 'Hoisted child (from headless wrapper)',
            heightPx: 24,
            onRender: (ctx) => drawThreadStates(ctx, 106),
          },
        ],
      },
    ];

    return {
      view: () =>
        m(
          '',
          {style: frameStyle(args, '860px', '320px')},
          m(TrackTree, {
            tracks,
            shellWidthPx,
            showHeadless,
            onRenderBackground: drawGridlines,
          }),
        ),
    };
  },

  // Small nested & reorderable tree with interactive expand/collapse (including
  // Shift+click) and drag-and-drop reordering.
  small_nested: (args) => {
    let tracks: ReadonlyArray<TrackTreeItem> = [
      {
        id: 'n-proc',
        title: 'system_server (1420)',
        subtitle: 'Sticky summary group',
        summary: true,
        heightPx: 24,
        chips: ['system'],
        onRender: (ctx) => drawSyntheticSlices(ctx, 1, 1),
        children: [
          {
            id: 'n-proc-mem',
            title: 'mem.rss',
            heightPx: 30,
            onRender: (ctx) => drawSyntheticCounter(ctx, 2, '#59a14f'),
          },
          {
            id: 'n-proc-threads',
            title: 'Threads',
            subtitle: 'Nested sticky summary',
            summary: true,
            heightPx: 20,
            children: [
              {
                id: 'n-t-main',
                title: 'main (1420)',
                heightPx: 40,
                chips: ['main thread'],
                onRender: (ctx) => drawSyntheticSlices(ctx, 3, 2),
                children: [
                  {
                    id: 'n-t-main-child',
                    title: 'Async child track (non-summary parent)',
                    heightPx: 24,
                    onRender: (ctx) => drawSyntheticSlices(ctx, 4, 1),
                  },
                ],
              },
              {
                id: 'n-t-binder',
                title: 'binder:1420_1 (1455)',
                heightPx: 24,
                onRender: (ctx) => drawThreadStates(ctx, 5),
              },
            ],
          },
        ],
      },
      {
        id: 'n-gpu',
        title: 'GPU',
        summary: true,
        collapsed: true,
        heightPx: 24,
        onRender: (ctx) => drawSyntheticSlices(ctx, 6, 1),
        children: [
          {
            id: 'n-gpu-q0',
            title: 'Queue 0',
            heightPx: 24,
            onRender: (ctx) => drawSyntheticSlices(ctx, 7, 1),
          },
          {
            id: 'n-gpu-q1',
            title: 'Queue 1',
            heightPx: 24,
            onRender: (ctx) => drawSyntheticSlices(ctx, 8, 1),
          },
        ],
      },
      {
        id: 'n-top-leaf',
        title: 'Top-level counter',
        heightPx: 28,
        onRender: (ctx) => drawSyntheticCounter(ctx, 9, '#e15759'),
      },
    ];

    const collapsedIds = new Set<string>(['n-gpu']);

    return {
      view: () =>
        m(
          '',
          {style: frameStyle(args, '860px', '380px')},
          m(TrackTree, {
            tracks: applyCollapsed(tracks, collapsedIds),
            reorderable: true,
            onRenderBackground: drawGridlines,
            onCollapsedChanged: (track, collapsed, shiftKey) => {
              const ids: string[] = [];
              if (shiftKey) {
                collectSubtreeIds(track, ids);
              } else {
                ids.push(track.id);
              }
              for (const id of ids) {
                if (collapsed) {
                  collapsedIds.add(id);
                } else {
                  collapsedIds.delete(id);
                }
              }
              record({type: 'collapse', id: track.id, collapsed, shiftKey});
            },
            onMove: (draggedId, target, position) => {
              tracks = moveTrackInTree(tracks, draggedId, target.id, position);
              if (position === 'inside') {
                collapsedIds.delete(target.id);
              }
              record({type: 'move', draggedId, targetId: target.id, position});
            },
          }),
        ),
    };
  },

  // Huge track tree (~4,800 tracks by default via 120 processes) combining flat
  // CPU tracks, headless wrappers, stacked sticky summary groups, deep
  // non-summary parent chains, mixed summary/non-summary nesting, empty groups,
  // and varied track heights/states.
  huge_nested: (args) => {
    const processCount = parsePositiveInt(args.processes, 120, 1, 1000);
    const spec = buildHugeNestedTree(processCount);
    const collapsedIds = new Set<string>(spec.initialCollapsed);
    let showHeadless = args.showHeadless === 'true';
    let virtualization: TrackTreeVirtualization =
      args.virtualization === 'none' ? 'none' : 'lite';
    let cachedTracks = applyCollapsed(spec.tracks, collapsedIds);

    const rebuild = () => {
      cachedTracks = applyCollapsed(spec.tracks, collapsedIds);
    };

    return {
      view: () =>
        m(
          '',
          {style: frameStyle(args, '960px', '600px')},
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
                for (const id of spec.allGroupIds) {
                  collapsedIds.add(id);
                }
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
            m(TrackTree, {
              tracks: cachedTracks,
              showHeadless,
              virtualization,
              onRenderBackground: drawGridlines,
              renderTrackTooltip: (track) => m('', `${track.title}`),
              onCollapsedChanged: (track, collapsed, shiftKey) => {
                const ids: string[] = [];
                if (shiftKey) {
                  collectSubtreeIds(track, ids);
                } else {
                  ids.push(track.id);
                }
                for (const id of ids) {
                  if (collapsed) {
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
    };
  },
} satisfies FixtureModule;
