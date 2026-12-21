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
import {Chip} from '../../../widgets/chip';
import {EmptyState} from '../../../widgets/empty_state';
import {Select} from '../../../widgets/select';
import {TrackCrashButton} from './track_crash_button';
import {TrackShell} from './track_shell';
import {
  TrackTree,
  type TrackTreeCanvasDrawContext,
  type TrackTreeItem,
  type TrackTreeMovePosition,
  type TrackTreeOverlayDrawContext,
  type TrackTreeRowProps,
  type TrackTreeRowState,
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

interface DemoTrackMeta {
  readonly title: string;
  readonly subtitle?: string;
  readonly summary?: boolean;
  readonly chips?: ReadonlyArray<string>;
  readonly highlight?: boolean;
  readonly selected?: boolean;
  readonly error?: Error;
  readonly pluginId?: string;
  readonly renderTrailing?: () => m.Children;
  readonly onRender?: (ctx: TrackTreeCanvasDrawContext) => void;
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
      highlight: meta.highlight,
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
        meta.error &&
          m(TrackCrashButton, {error: meta.error, pluginId: meta.pluginId}),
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
    pluginId: meta.pluginId,
  };
}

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
  readonly metaById: ReadonlyMap<string, DemoTrackMeta>;
  readonly initialCollapsed: Set<string>;
  readonly allGroupIds: ReadonlyArray<string>;
  readonly totalTracks: number;
}

function buildHugeNestedTree(processCount: number): HugeTreeSpec {
  const tracks: TrackTreeItem[] = [];
  const metaById = new Map<string, DemoTrackMeta>();
  const initialCollapsed = new Set<string>();
  const allGroupIds: string[] = [];
  let totalTracks = 0;

  const reg = (item: TrackTreeItem, meta: DemoTrackMeta): TrackTreeItem => {
    totalTracks++;
    metaById.set(item.id, meta);
    if (item.children && item.children.length > 0) {
      allGroupIds.push(item.id);
    }
    return {...item, liteLabel: meta.title, sticky: meta.summary};
  };

  for (let cpu = 0; cpu < 8; cpu++) {
    const id = `cpu-${cpu}`;
    tracks.push(
      reg(
        {id, heightPx: 24},
        {
          title: `CPU ${cpu}`,
          chips: cpu >= 6 ? ['big'] : undefined,
          onRender: (ctx) => drawSyntheticSlices(ctx, hashString(id), 1),
        },
      ),
    );
  }

  const headlessCounters: TrackTreeItem[] = [
    'MemAvailable',
    'SwapCached',
    'IonHeap',
    'GpuMemory',
  ].map((name, i) => {
    const id = `global-counter-${name}`;
    return reg(
      {id, heightPx: 30},
      {
        title: name,
        subtitle: 'Global counter (inside headless group)',
        onRender: (ctx) =>
          drawSyntheticCounter(
            ctx,
            hashString(id),
            SLICE_PALETTE[i % SLICE_PALETTE.length],
          ),
      },
    );
  });
  tracks.push(
    reg(
      {
        id: 'headless-global-counters',
        headless: true,
        children: headlessCounters,
      },
      {title: 'Headless Global Counters', summary: true},
    ),
  );

  for (let p = 0; p < processCount; p++) {
    const pid = 1000 + p * 7;
    const procId = `proc-${p}`;
    const variant = p % 5;
    const children: TrackTreeItem[] = [];

    if (variant === 0) {
      const chainLeaf = reg(
        {id: `${procId}-deep-5`, heightPx: 20},
        {
          title: 'Level 5 leaf',
          onRender: (ctx) =>
            drawSyntheticSlices(ctx, hashString(procId) + 55, 1),
        },
      );
      const chain4 = reg(
        {id: `${procId}-deep-4`, heightPx: 22, children: [chainLeaf]},
        {
          title: 'Level 4 non-summary parent',
          onRender: (ctx) =>
            drawSyntheticSlices(ctx, hashString(procId) + 44, 1),
        },
      );
      const chain3 = reg(
        {id: `${procId}-deep-3`, heightPx: 22, children: [chain4]},
        {
          title: 'Level 3 non-summary parent',
          onRender: (ctx) =>
            drawSyntheticSlices(ctx, hashString(procId) + 33, 1),
        },
      );
      children.push(
        reg(
          {id: `${procId}-sub-summary`, heightPx: 20, children: [chain3]},
          {
            title: 'Nested summary group',
            subtitle: 'Stacked sticky header',
            summary: true,
          },
        ),
      );
    } else if (variant === 1) {
      const innerSummary = reg(
        {
          id: `${procId}-mixed-summary`,
          heightPx: 20,
          children: [0, 1, 2].map((k) =>
            reg(
              {id: `${procId}-mixed-leaf-${k}`, heightPx: 18 + (k % 2) * 10},
              {
                title: `Worker slice ${k}`,
                onRender: (ctx) =>
                  drawSyntheticSlices(ctx, hashString(`${procId}-${k}`), 1),
              },
            ),
          ),
        },
        {title: 'Sub-summary inside track', summary: true},
      );
      children.push(
        reg(
          {
            id: `${procId}-mixed-parent`,
            heightPx: 28,
            children: [innerSummary],
          },
          {
            title: 'Non-summary parent track',
            onRender: (ctx) =>
              drawSyntheticCounter(ctx, hashString(procId) + 9, '#59a14f'),
          },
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

    const rssId = `${procId}-rss`;
    children.push(
      reg(
        {id: rssId, heightPx: 32},
        {
          title: 'mem.rss',
          onRender: (ctx) =>
            drawSyntheticCounter(ctx, hashString(rssId), '#76b7b2'),
        },
      ),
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

      const sliceTrack = reg(
        {id: sliceId, heightPx: isMain ? 48 : 20 + (t % 3) * 8},
        {
          title: isMain ? `main ${tid}` : `Thread-${t} ${tid}`,
          chips: isMain ? ['main thread'] : undefined,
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
          renderTrailing: () =>
            m(Button, {
              className: 'pf-visible-on-hover',
              icon: Icons.Pin,
              title: 'Pin track',
              onclick: () => record({type: 'pin', id: sliceId}),
            }),
        },
      );

      const stateTrack = reg(
        {id: stateId, heightPx: 18},
        {
          title: `Thread state ${tid}`,
          selected: isSelected,
          onRender: (ctx) => drawThreadStates(ctx, hashString(stateId)),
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
          onRender: (ctx) => drawSyntheticSlices(ctx, hashString(procId), 1),
        },
      ),
    );
  }

  return {tracks, metaById, initialCollapsed, allGroupIds, totalTracks};
}

export default {
  empty: (args) => ({
    view: () =>
      m(
        '',
        {style: frameStyle(args, '800px', '280px')},
        m(TrackTree, {
          tracks: [],
          renderShell: () => null,
          emptyState: m(EmptyState, {
            icon: 'inbox',
            title: 'No tracks to display',
          }),
        }),
      ),
  }),

  small_flat: (args) => {
    const pinned = new Set<string>(['flat-cpu-0']);
    let selectedId: string | undefined = 'flat-cpu-1';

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
    const specById = new Map(specs.map((s) => [s.id, s]));
    const tracks: ReadonlyArray<TrackTreeItem> = specs.map((s) => ({
      id: s.id,
      heightPx: s.heightPx,
      liteLabel: s.title,
    }));

    return {
      view: () =>
        m(
          '',
          {style: frameStyle(args, '860px', '300px')},
          m(TrackTree, {
            tracks,
            getRowProps: () => ({hasTooltip: true}),
            renderShell: (item, state) => {
              const s = specById.get(item.id);
              if (!s) return null;
              const isPinned = pinned.has(s.id);
              return m(
                TrackShell,
                {
                  ...state.shellAttrs,
                  selected: selectedId === item.id,
                  subtitle: s.subtitle,
                  trailing: m(Button, {
                    className: classNames(!isPinned && 'pf-visible-on-hover'),
                    icon: Icons.Pin,
                    iconFilled: isPinned,
                    title: isPinned ? 'Unpin' : 'Pin',
                    onclick: () => {
                      if (pinned.has(s.id)) {
                        pinned.delete(s.id);
                      } else {
                        pinned.add(s.id);
                      }
                      record({type: 'pin', id: s.id, pinned: pinned.has(s.id)});
                    },
                  }),
                },
                m('.pf-track__title', s.title),
                s.chips?.map((chip) => m(Chip, {label: chip, rounded: true})),
              );
            },
            renderTooltip: (item) => {
              const s = specById.get(item.id);
              return s ? m('', `${s.title} (${s.heightPx}px)`) : null;
            },
            onRenderBackground: drawGridlines,
            onRenderTrack: (ctx) => {
              const s = specById.get(ctx.track.id);
              if (!s) return;
              const seed = hashString(s.id);
              if (s.kind === 'counter') {
                drawSyntheticCounter(ctx, seed, s.color);
              } else if (s.kind === 'state') {
                drawThreadStates(ctx, seed);
              } else {
                drawSyntheticSlices(ctx, seed, s.rows ?? 1);
              }
            },
            onContentClick: (item, pos) => {
              selectedId = item.id;
              record({type: 'click', id: item.id, x: Math.round(pos.x)});
              return true;
            },
          }),
        ),
    };
  },

  small_states: (args) => {
    const shellWidthPx =
      args.shellWidth !== undefined
        ? parsePositiveInt(args.shellWidth, 250, 120, 500)
        : undefined;
    const showHeadless = args.showHeadless === 'true';

    const metaById = new Map<string, DemoTrackMeta>([
      [
        'st-normal',
        {
          title: 'Normal track',
          onRender: (ctx) => drawSyntheticSlices(ctx, 101, 1),
        },
      ],
      [
        'st-selected',
        {
          title: 'Selected track',
          selected: true,
          onRender: (ctx) => drawSyntheticSlices(ctx, 102, 1),
        },
      ],
      [
        'st-highlight',
        {
          title: 'Highlighted track (search match)',
          highlight: true,
          onRender: (ctx) => drawSyntheticSlices(ctx, 103, 1),
        },
      ],
      [
        'st-error',
        {
          title: 'Crashed track',
          pluginId: 'com.example.Broken',
          error: new Error('SQL error: no such table: missing_table'),
        },
      ],
      [
        'st-summary-collapsed',
        {
          title: 'Collapsed summary group',
          subtitle: 'Shows summary canvas when collapsed',
          summary: true,
          onRender: (ctx) => drawSyntheticSlices(ctx, 104, 1),
        },
      ],
      ['st-summary-collapsed-child', {title: 'Hidden child'}],
      [
        'st-summary-expanded',
        {
          title: 'Expanded summary group',
          subtitle: 'Subtitle shown in content area',
          summary: true,
        },
      ],
      [
        'st-summary-expanded-child',
        {
          title: 'Child inside expanded summary',
          onRender: (ctx) => drawSyntheticCounter(ctx, 105, '#b07aa1'),
        },
      ],
      ['st-headless', {title: 'Headless container', summary: true}],
      [
        'st-headless-child',
        {
          title: 'Hoisted child (from headless wrapper)',
          onRender: (ctx) => drawThreadStates(ctx, 106),
        },
      ],
    ]);

    const tracks: ReadonlyArray<TrackTreeItem> = [
      {id: 'st-normal', liteLabel: 'Normal track', heightPx: 24},
      {id: 'st-selected', liteLabel: 'Selected track', heightPx: 24},
      {
        id: 'st-highlight',
        liteLabel: 'Highlighted track (search match)',
        heightPx: 24,
      },
      {id: 'st-error', liteLabel: 'Crashed track', heightPx: 28},
      {
        id: 'st-summary-collapsed',
        liteLabel: 'Collapsed summary group',
        sticky: true,
        collapsed: true,
        heightPx: 28,
        children: [{id: 'st-summary-collapsed-child', heightPx: 20}],
      },
      {
        id: 'st-summary-expanded',
        liteLabel: 'Expanded summary group',
        sticky: true,
        collapsed: false,
        heightPx: 22,
        children: [{id: 'st-summary-expanded-child', heightPx: 24}],
      },
      {
        id: 'st-headless',
        liteLabel: 'Headless container',
        headless: true,
        sticky: true,
        children: [{id: 'st-headless-child', heightPx: 24}],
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
            getRowProps: (item) => getDemoRowProps(metaById.get(item.id)),
            renderShell: (item, state) =>
              renderDemoShell(metaById.get(item.id), state),
            renderContent: (item, state) =>
              renderDemoContent(metaById.get(item.id), state),
            onRenderBackground: drawGridlines,
            onRenderTrack: (ctx) => metaById.get(ctx.track.id)?.onRender?.(ctx),
          }),
        ),
    };
  },

  small_nested: (args) => {
    const metaById = new Map<string, DemoTrackMeta>([
      [
        'n-proc',
        {
          title: 'system_server (1420)',
          subtitle: 'Sticky summary group',
          summary: true,
          chips: ['system'],
          onRender: (ctx) => drawSyntheticSlices(ctx, 1, 1),
        },
      ],
      [
        'n-proc-mem',
        {
          title: 'mem.rss',
          onRender: (ctx) => drawSyntheticCounter(ctx, 2, '#59a14f'),
        },
      ],
      [
        'n-proc-threads',
        {title: 'Threads', subtitle: 'Nested sticky summary', summary: true},
      ],
      [
        'n-t-main',
        {
          title: 'main (1420)',
          chips: ['main thread'],
          onRender: (ctx) => drawSyntheticSlices(ctx, 3, 2),
        },
      ],
      [
        'n-t-main-child',
        {
          title: 'Async child track (non-summary parent)',
          onRender: (ctx) => drawSyntheticSlices(ctx, 4, 1),
        },
      ],
      [
        'n-t-binder',
        {
          title: 'binder:1420_1 (1455)',
          onRender: (ctx) => drawThreadStates(ctx, 5),
        },
      ],
      [
        'n-gpu',
        {
          title: 'GPU',
          summary: true,
          onRender: (ctx) => drawSyntheticSlices(ctx, 6, 1),
        },
      ],
      [
        'n-gpu-q0',
        {title: 'Queue 0', onRender: (ctx) => drawSyntheticSlices(ctx, 7, 1)},
      ],
      [
        'n-gpu-q1',
        {title: 'Queue 1', onRender: (ctx) => drawSyntheticSlices(ctx, 8, 1)},
      ],
      [
        'n-top-leaf',
        {
          title: 'Top-level counter',
          onRender: (ctx) => drawSyntheticCounter(ctx, 9, '#e15759'),
        },
      ],
    ]);

    let tracks: ReadonlyArray<TrackTreeItem> = [
      {
        id: 'n-proc',
        liteLabel: 'system_server (1420)',
        sticky: true,
        heightPx: 24,
        children: [
          {id: 'n-proc-mem', liteLabel: 'mem.rss', heightPx: 30},
          {
            id: 'n-proc-threads',
            liteLabel: 'Threads',
            sticky: true,
            heightPx: 20,
            children: [
              {
                id: 'n-t-main',
                liteLabel: 'main (1420)',
                heightPx: 40,
                children: [{id: 'n-t-main-child', heightPx: 24}],
              },
              {
                id: 'n-t-binder',
                liteLabel: 'binder:1420_1 (1455)',
                heightPx: 24,
              },
            ],
          },
        ],
      },
      {
        id: 'n-gpu',
        liteLabel: 'GPU',
        sticky: true,
        collapsed: true,
        heightPx: 24,
        children: [
          {id: 'n-gpu-q0', heightPx: 24},
          {id: 'n-gpu-q1', heightPx: 24},
        ],
      },
      {id: 'n-top-leaf', liteLabel: 'Top-level counter', heightPx: 28},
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
            getRowProps: (item) => getDemoRowProps(metaById.get(item.id)),
            renderShell: (item, state) =>
              renderDemoShell(metaById.get(item.id), state),
            renderContent: (item, state) =>
              renderDemoContent(metaById.get(item.id), state),
            onRenderBackground: drawGridlines,
            onRenderTrack: (ctx) => metaById.get(ctx.track.id)?.onRender?.(ctx),
            onShellClick: (track, state, e) => {
              const nextCollapsed = !state.collapsed;
              const ids: string[] = [];
              if (e.shiftKey) {
                collectSubtreeIds(track, ids);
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
              record({
                type: 'collapse',
                id: track.id,
                collapsed: nextCollapsed,
                shiftKey: e.shiftKey,
              });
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

  huge_nested: (args) => {
    const processCount = parsePositiveInt(args.processes, 120, 1, 1000);
    const spec = buildHugeNestedTree(processCount);
    const collapsedIds = new Set<string>(spec.initialCollapsed);
    let showHeadless = args.showHeadless === 'true';
    let virtualization: TrackTreeVirtualization =
      args.virtualization === 'lite' || args.virtualization === 'none'
        ? args.virtualization
        : 'full';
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
            m(
              'label',
              {
                style: {
                  display: 'inline-flex',
                  alignItems: 'center',
                  gap: '4px',
                },
              },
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
          ),
          m(
            '',
            {style: {flex: '1 1 auto', minHeight: '0'}},
            m(TrackTree, {
              tracks: cachedTracks,
              showHeadless,
              virtualization,
              getRowProps: (item) =>
                getDemoRowProps(spec.metaById.get(item.id)),
              renderShell: (item, state) =>
                renderDemoShell(spec.metaById.get(item.id), state),
              renderContent: (item, state) =>
                renderDemoContent(spec.metaById.get(item.id), state),
              renderTooltip: (track) => {
                const meta = spec.metaById.get(track.id);
                return meta ? m('', meta.title) : null;
              },
              onRenderBackground: drawGridlines,
              onRenderTrack: (ctx) =>
                spec.metaById.get(ctx.track.id)?.onRender?.(ctx),
              onShellClick: (track, state, e) => {
                const nextCollapsed = !state.collapsed;
                const ids: string[] = [];
                if (e.shiftKey) {
                  collectSubtreeIds(track, ids);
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
    };
  },
} satisfies FixtureModule;
