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

// Pure SVG interactive Squarified Treemap Chart widget for proportional
// hierarchical data (such as process memory breakdowns). Renders two levels of
// nested rectangles (depth-1 category containers with depth-2 child tiles),
// with multi-level click-to-zoom exploration, breadcrumb navigation with
// contextual page links, rich cursor tooltips, and a synchronized breakdown
// legend.

import m from 'mithril';
import {classNames} from '../../../base/classnames';
import {SimpleResizeObserver} from '../../../base/resize_observer';
import {CursorTooltip} from '../../../widgets/cursor_tooltip';
import {Icon} from '../../../widgets/icon';
import {PopupPosition} from '../../../widgets/popup';
import './treemap_svg.scss';

export interface TreemapSegmentAction {
  readonly label: string;
  readonly icon?: string;
  readonly onclick: () => void;
}

export interface TreemapSegment {
  // Optional stable key to disambiguate siblings that share the same display
  // name. Falls back to `name`.
  readonly key?: string;
  readonly name: string;
  readonly value: number;
  readonly cssColor: string;
  readonly children: readonly TreemapSegment[];
  // Optional signed delta badge displayed inline in the synchronized legend
  // (e.g. when comparing two snapshots).
  readonly delta?: m.Children;
  // Optional rich tooltip body. When omitted a default tooltip is shown with
  // the name, formatted value, and share of the current root.
  readonly tooltip?: m.Children;
  // Optional contextual navigation links to drill further into dedicated views
  // (shown in the breadcrumb bar when zoomed in, on legend rows, and invoked
  // when clicking a leaf segment).
  readonly actions?: readonly TreemapSegmentAction[];
}

const TOOLTIP_OFFSET_PX = 14;
const DEFAULT_WIDTH = 520;
const DEFAULT_HEIGHT = 380;
const DEFAULT_MAX_VISIBLE_DEPTH = 2;
const GROUP_GAP = 3;
const GROUP_HEADER_H = 19;
const SUBGROUP_HEADER_H = 15;
const GROUP_INNER_PAD = 3;
const SUBGROUP_INNER_PAD = 2;
const TILE_GAP = 2;
const MIN_HEADER_W = 56;
const MIN_HEADER_H = 42;
const MIN_SUBHEADER_W = 48;
const MIN_SUBHEADER_H = 34;
const MIN_SUBDIVIDE_SIZE = 20;
const MIN_NESTED_SUBDIVIDE_W = 26;
const MIN_NESTED_SUBDIVIDE_H = 22;

let nextTreemapInstanceId = 0;

export interface TreemapRect {
  readonly x: number;
  readonly y: number;
  readonly w: number;
  readonly h: number;
}

export interface SquarifiedItem<T> {
  readonly item: T;
  readonly rect: TreemapRect;
}

export interface TreemapSvgAttrs {
  readonly data: TreemapSegment;
  // Formats a segment's value for tile labels, header readout, and default
  // tooltip.
  readonly formatValue?: (value: number) => string;
  // SVG viewport width in px (default: 520).
  readonly width?: number;
  // SVG viewport height in px (default: 380).
  readonly height?: number;
  // Invoked when a tile or legend row is clicked.
  readonly onSegmentClick?: (seg: TreemapSegment) => void;
  // When true (default), clicking a segment with children zooms into it.
  readonly zoomable?: boolean;
  // Show a synchronized interactive breakdown list beside the treemap
  // (default: true).
  readonly showLegend?: boolean;
  // Maximum nesting depth rendered simultaneously inside the treemap
  // (default: 2).
  readonly maxVisibleDepth?: number;
  readonly className?: string;
}

interface ResolvedNode {
  readonly id: string;
  readonly parentId?: string;
  readonly ancestorIds: readonly string[];
  readonly seg: TreemapSegment;
  readonly depth: number;
  readonly shareOfFocus: number;
  readonly shareOfRoot: number;
  readonly pathKeys: readonly string[];
  readonly hasChildren: boolean;
}

interface PlacedNode {
  readonly node: ResolvedNode;
  readonly rect: TreemapRect;
  readonly showHeader: boolean;
  readonly headerHeight: number;
  readonly children: readonly PlacedNode[];
}

function worstAspectRatio(
  maxArea: number,
  minArea: number,
  rowSum: number,
  shortSide: number,
): number {
  if (minArea <= 0 || rowSum <= 0 || shortSide <= 0) return Infinity;
  const sideSq = shortSide * shortSide;
  const sumSq = rowSum * rowSum;
  return Math.max((sideSq * maxArea) / sumSq, sumSq / (sideSq * minArea));
}

// Bruls–Huizing–van Wijk squarified treemap layout. Partitions `bounds` into
// non-overlapping rectangles whose areas are proportional to each item's
// positive `value`, keeping aspect ratios as close to square as possible.
export function squarify<T>(
  items: readonly {readonly item: T; readonly value: number}[],
  bounds: TreemapRect,
): SquarifiedItem<T>[] {
  if (bounds.w <= 0 || bounds.h <= 0) return [];
  const positive = items
    .filter((it) => it.value > 0)
    .slice()
    .sort((a, b) => b.value - a.value);
  if (positive.length === 0) return [];

  const totalValue = positive.reduce((s, it) => s + it.value, 0);
  if (totalValue <= 0) return [];

  const totalArea = bounds.w * bounds.h;
  const scaled = positive.map((it) => ({
    item: it.item,
    area: (it.value / totalValue) * totalArea,
  }));

  const out: SquarifiedItem<T>[] = [];
  let remX = bounds.x;
  let remY = bounds.y;
  let remW = bounds.w;
  let remH = bounds.h;
  let idx = 0;

  while (idx < scaled.length && remW > 0 && remH > 0) {
    const first = scaled[idx];
    if (first === undefined) break;
    const shortSide = Math.min(remW, remH);

    const row: {readonly item: T; readonly area: number}[] = [first];
    let rowSum = first.area;
    let curWorst = worstAspectRatio(first.area, first.area, rowSum, shortSide);
    idx++;

    while (idx < scaled.length) {
      const next = scaled[idx];
      if (next === undefined) break;
      const nextSum = rowSum + next.area;
      const nextWorst = worstAspectRatio(
        first.area,
        next.area,
        nextSum,
        shortSide,
      );
      if (nextWorst <= curWorst) {
        row.push(next);
        rowSum = nextSum;
        curWorst = nextWorst;
        idx++;
      } else {
        break;
      }
    }

    const isLastRow = idx >= scaled.length;
    if (remW >= remH) {
      const stripW = isLastRow ? remW : Math.min(remW, rowSum / remH);
      let cy = remY;
      for (let i = 0; i < row.length; i++) {
        const entry = row[i];
        if (entry === undefined) continue;
        const isLastInRow = i === row.length - 1;
        const rh = isLastInRow
          ? Math.max(0, remY + remH - cy)
          : stripW > 0
            ? Math.min(remY + remH - cy, entry.area / stripW)
            : 0;
        out.push({
          item: entry.item,
          rect: {x: remX, y: cy, w: stripW, h: rh},
        });
        cy += rh;
      }
      remX += stripW;
      remW = Math.max(0, remW - stripW);
    } else {
      const stripH = isLastRow ? remH : Math.min(remH, rowSum / remW);
      let cx = remX;
      for (let i = 0; i < row.length; i++) {
        const entry = row[i];
        if (entry === undefined) continue;
        const isLastInRow = i === row.length - 1;
        const rw = isLastInRow
          ? Math.max(0, remX + remW - cx)
          : stripH > 0
            ? Math.min(remX + remW - cx, entry.area / stripH)
            : 0;
        out.push({
          item: entry.item,
          rect: {x: cx, y: remY, w: rw, h: stripH},
        });
        cx += rw;
      }
      remY += stripH;
      remH = Math.max(0, remH - stripH);
    }
  }

  return out;
}

function insetRect(rect: TreemapRect, pad: number): TreemapRect {
  const dx = Math.min(pad, Math.max(0, (rect.w - 1) / 2));
  const dy = Math.min(pad, Math.max(0, (rect.h - 1) / 2));
  return {
    x: rect.x + dx,
    y: rect.y + dy,
    w: Math.max(0, rect.w - dx * 2),
    h: Math.max(0, rect.h - dy * 2),
  };
}

function segmentKey(seg: TreemapSegment, index: number, dup: boolean): string {
  const base = seg.key ?? seg.name;
  return dup ? `${base}#${index}` : base;
}

function uniqueKeys(
  children: readonly TreemapSegment[],
): readonly {readonly seg: TreemapSegment; readonly key: string}[] {
  const positive = children
    .filter((c) => c.value > 0)
    .slice()
    .sort((a, b) => b.value - a.value);
  const counts = new Map<string, number>();
  for (const c of positive) {
    const raw = c.key ?? c.name;
    counts.set(raw, (counts.get(raw) ?? 0) + 1);
  }
  return positive.map((seg, i) => {
    const raw = seg.key ?? seg.name;
    return {seg, key: segmentKey(seg, i, (counts.get(raw) ?? 0) > 1)};
  });
}

function resolveTrail(
  root: TreemapSegment,
  zoomPath: readonly string[],
): TreemapSegment[] {
  const trail: TreemapSegment[] = [root];
  let cur = root;
  for (const key of zoomPath) {
    const keyed = uniqueKeys(cur.children);
    const match = keyed.find((item) => item.key === key);
    if (match === undefined) break;
    trail.push(match.seg);
    cur = match.seg;
  }
  return trail;
}

function parseHexColor(c: string): [number, number, number] | undefined {
  const short = /^#([0-9a-f])([0-9a-f])([0-9a-f])$/i.exec(c);
  if (short !== null) {
    const r = short[1] ?? '0';
    const g = short[2] ?? '0';
    const b = short[3] ?? '0';
    return [parseInt(r + r, 16), parseInt(g + g, 16), parseInt(b + b, 16)];
  }
  const long = /^#([0-9a-f]{2})([0-9a-f]{2})([0-9a-f]{2})$/i.exec(c);
  if (long !== null) {
    return [
      parseInt(long[1] ?? '00', 16),
      parseInt(long[2] ?? '00', 16),
      parseInt(long[3] ?? '00', 16),
    ];
  }
  return undefined;
}

function isLightColor(bg: string): boolean {
  const rgb = parseHexColor(bg);
  if (rgb === undefined) return true;
  const [r, g, b] = rgb;
  const luminance = (0.299 * r + 0.587 * g + 0.114 * b) / 255;
  return luminance > 0.62;
}

function tileLabelFill(bg: string): string {
  return isLightColor(bg) ? 'rgba(0, 0, 0, 0.84)' : 'rgba(255, 255, 255, 0.96)';
}

function tileSubLabelFill(bg: string): string {
  return isLightColor(bg) ? 'rgba(0, 0, 0, 0.65)' : 'rgba(255, 255, 255, 0.82)';
}

function truncateText(text: string, maxChars: number): string {
  if (maxChars <= 2) return '';
  if (text.length <= maxChars) return text;
  return `${text.slice(0, maxChars - 1)}…`;
}

function defaultFormatValue(v: number): string {
  if (v >= 1e9) return `${(v / 1e9).toFixed(2)}G`;
  if (v >= 1e6) return `${(v / 1e6).toFixed(2)}M`;
  if (v >= 1e3) return `${(v / 1e3).toFixed(1)}K`;
  return v.toLocaleString();
}

function defaultTooltip(
  seg: TreemapSegment,
  shareOfRoot: number,
  formatValue: (v: number) => string,
): m.Children {
  return [
    m('.pf-treemap-tooltip__name', seg.name),
    m(
      '.pf-treemap-tooltip__value',
      `${formatValue(seg.value)} · ${(shareOfRoot * 100).toFixed(1)}%`,
    ),
  ];
}

export class TreemapSvg implements m.ClassComponent<TreemapSvgAttrs> {
  private readonly instanceId = nextTreemapInstanceId++;
  private hoveredId?: string;
  private zoomPath: string[] = [];
  private resizeObs?: Disposable;
  private observedWrap?: HTMLElement;
  private measuredWidth?: number;

  private observeWrap(dom: Element) {
    const wrap = dom.querySelector('.pf-treemap__canvas-wrap');
    if (!(wrap instanceof HTMLElement)) return;
    if (this.observedWrap === wrap) return;
    this.resizeObs?.[Symbol.dispose]();
    this.observedWrap = wrap;
    const update = () => {
      const w = Math.floor(wrap.clientWidth);
      if (w > 0 && w !== this.measuredWidth) {
        this.measuredWidth = w;
        m.redraw();
      }
    };
    update();
    this.resizeObs = new SimpleResizeObserver(wrap, update);
  }

  oncreate({dom}: m.VnodeDOM<TreemapSvgAttrs>) {
    this.observeWrap(dom);
  }

  onupdate({dom}: m.VnodeDOM<TreemapSvgAttrs>) {
    this.observeWrap(dom);
  }

  onremove() {
    this.resizeObs?.[Symbol.dispose]();
    this.resizeObs = undefined;
    this.observedWrap = undefined;
  }

  view({attrs}: m.CVnode<TreemapSvgAttrs>): m.Children {
    const {
      data,
      formatValue = defaultFormatValue,
      width = this.measuredWidth ?? DEFAULT_WIDTH,
      height = DEFAULT_HEIGHT,
      onSegmentClick,
      zoomable = true,
      showLegend = true,
      maxVisibleDepth = DEFAULT_MAX_VISIBLE_DEPTH,
      className,
    } = attrs;
    const maxDepth = Math.max(1, Math.floor(maxVisibleDepth));

    const trail = zoomable ? resolveTrail(data, this.zoomPath) : [data];
    if (trail.length - 1 !== this.zoomPath.length) {
      this.zoomPath = this.zoomPath.slice(0, trail.length - 1);
    }
    const focus = trail[trail.length - 1] ?? data;
    const isZoomed = trail.length > 1;
    const rootTotal = Math.max(0, data.value);
    const focusTotal = Math.max(0, focus.value);

    // Recursively build visible nodes up to `maxDepth` for the focused subtree.
    const childrenByParentId = new Map<string, ResolvedNode[]>();
    const nodeById = new Map<string, ResolvedNode>();

    const buildLevel = (
      segments: readonly TreemapSegment[],
      depth: number,
      parentId: string | undefined,
      ancestorIds: readonly string[],
      pathPrefix: readonly string[],
    ): ResolvedNode[] => {
      const items = uniqueKeys(segments);
      const list: ResolvedNode[] = [];
      for (const item of items) {
        const id =
          parentId === undefined ? `d1/${item.key}` : `${parentId}/${item.key}`;
        const pathKeys = [...pathPrefix, item.key];
        const hasChildren = item.seg.children.some((g) => g.value > 0);
        const node: ResolvedNode = {
          id,
          parentId,
          ancestorIds,
          seg: item.seg,
          depth,
          shareOfFocus: focusTotal > 0 ? item.seg.value / focusTotal : 0,
          shareOfRoot: rootTotal > 0 ? item.seg.value / rootTotal : 0,
          pathKeys,
          hasChildren,
        };
        list.push(node);
        nodeById.set(id, node);

        if (depth < maxDepth && hasChildren) {
          const subs = buildLevel(
            item.seg.children,
            depth + 1,
            id,
            [...ancestorIds, id],
            pathKeys,
          );
          if (subs.length > 0) {
            childrenByParentId.set(id, subs);
          }
        }
      }
      return list;
    };

    const parentNodes = buildLevel(focus.children, 1, undefined, [], []);

    // Recursively squarify nested containers down to `maxDepth`.
    const layoutLevel = (
      nodes: readonly ResolvedNode[],
      bounds: TreemapRect,
      insetGap: number,
    ): PlacedNode[] =>
      squarify(
        nodes.map((n) => ({item: n, value: n.seg.value})),
        bounds,
      ).map((placed) => {
        const node = placed.item;
        const rect = insetRect(placed.rect, insetGap);
        const subs =
          node.depth < maxDepth ? (childrenByParentId.get(node.id) ?? []) : [];
        const isRootLevel = node.depth === 1;
        const minSubW = isRootLevel
          ? MIN_SUBDIVIDE_SIZE
          : MIN_NESTED_SUBDIVIDE_W;
        const minSubH = isRootLevel
          ? MIN_SUBDIVIDE_SIZE
          : MIN_NESTED_SUBDIVIDE_H;
        const canSubdivide =
          subs.length > 0 && rect.w >= minSubW && rect.h >= minSubH;
        const headerHeight = isRootLevel ? GROUP_HEADER_H : SUBGROUP_HEADER_H;
        const innerPad = isRootLevel ? GROUP_INNER_PAD : SUBGROUP_INNER_PAD;
        const minHdrW = isRootLevel ? MIN_HEADER_W : MIN_SUBHEADER_W;
        const minHdrH = isRootLevel ? MIN_HEADER_H : MIN_SUBHEADER_H;
        const showHeader =
          canSubdivide && rect.w >= minHdrW && rect.h >= minHdrH;

        let children: PlacedNode[] = [];
        if (canSubdivide) {
          const innerBounds: TreemapRect = showHeader
            ? {
                x: rect.x + innerPad,
                y: rect.y + headerHeight,
                w: Math.max(0, rect.w - innerPad * 2),
                h: Math.max(0, rect.h - headerHeight - innerPad),
              }
            : {
                x: rect.x + 1,
                y: rect.y + 1,
                w: Math.max(0, rect.w - 2),
                h: Math.max(0, rect.h - 2),
              };
          const subGap = showHeader ? TILE_GAP / 2 : 0.5;
          children = layoutLevel(subs, innerBounds, subGap);
        }

        return {
          node,
          rect,
          showHeader,
          headerHeight,
          children,
        };
      });

    const placedRoots = layoutLevel(
      parentNodes,
      {x: 0, y: 0, w: width, h: height},
      GROUP_GAP / 2,
    );

    const hoveredNode =
      this.hoveredId !== undefined ? nodeById.get(this.hoveredId) : undefined;

    const activateNode = (node: ResolvedNode) => {
      if (zoomable && node.hasChildren) {
        this.zoomPath = [
          ...this.zoomPath.slice(0, trail.length - 1),
          ...node.pathKeys,
        ];
        this.hoveredId = undefined;
      } else if (!node.hasChildren && node.seg.actions?.[0] !== undefined) {
        node.seg.actions[0].onclick();
      }
      onSegmentClick?.(node.seg);
    };

    const stepOut = () => {
      if (!isZoomed) return;
      this.zoomPath = this.zoomPath.slice(0, trail.length - 2);
      this.hoveredId = undefined;
    };

    const isNodeClickable = (node: ResolvedNode): boolean =>
      (zoomable && node.hasChildren) ||
      (!node.hasChildren && node.seg.actions?.[0] !== undefined) ||
      onSegmentClick !== undefined;

    // Contextual navigation actions for the focused zoomed subtree (falling
    // back to the nearest zoomed ancestor that defines actions).
    let focusActions: readonly TreemapSegmentAction[] = [];
    for (let i = trail.length - 1; i >= 1; i--) {
      const candidate = trail[i]?.actions;
      if (candidate !== undefined && candidate.length > 0) {
        focusActions = candidate;
        break;
      }
    }

    const focusSharePct =
      rootTotal > 0 ? ((focusTotal / rootTotal) * 100).toFixed(1) : '100.0';

    const clipDefs: m.Children[] = [];
    let clipSeq = 0;
    const makeClip = (r: TreemapRect): string => {
      const id = `pf-tm-${this.instanceId}-${clipSeq++}`;
      clipDefs.push(
        m(
          'clipPath',
          {id},
          m('rect', {
            x: r.x,
            y: r.y,
            width: Math.max(0, r.w),
            height: Math.max(0, r.h),
          }),
        ),
      );
      return `url(#${id})`;
    };

    const renderTile = (
      node: ResolvedNode,
      rect: TreemapRect,
      rx: number,
      state: 'normal' | 'active' | 'sibling' | 'dimmed',
    ): m.Children => {
      const showName = rect.w >= 34 && rect.h >= 17;
      const showValue = rect.w >= 46 && rect.h >= 31;
      const showPct = rect.w >= 86 && rect.h >= 31;
      const padX = 5;
      const availW = Math.max(0, rect.w - padX * 2);
      const nameText = showName
        ? truncateText(node.seg.name, Math.floor(availW / 6.3))
        : '';
      const rawSub = showPct
        ? `${formatValue(node.seg.value)} · ${(node.shareOfFocus * 100).toFixed(0)}%`
        : formatValue(node.seg.value);
      const subText = showValue
        ? truncateText(rawSub, Math.floor(availW / 5.5))
        : '';
      const clipUrl =
        nameText !== '' || subText !== '' ? makeClip(rect) : undefined;

      return m(
        'g.pf-treemap__tile',
        {
          key: node.id,
          class: classNames(
            isNodeClickable(node) && 'pf-treemap__tile--clickable',
            state === 'active' && 'pf-treemap__tile--active',
            state === 'sibling' && 'pf-treemap__tile--sibling',
            state === 'dimmed' && 'pf-treemap__tile--dimmed',
          ),
          onmouseenter: () => {
            this.hoveredId = node.id;
          },
          onmouseleave: () => {
            if (this.hoveredId === node.id) {
              this.hoveredId = undefined;
            }
          },
          onclick: () => activateNode(node),
        },
        [
          m('rect.pf-treemap__tile-rect', {
            x: rect.x,
            y: rect.y,
            width: Math.max(0, rect.w),
            height: Math.max(0, rect.h),
            rx,
            ry: rx,
            fill: node.seg.cssColor,
            class: classNames(
              state === 'active' && 'pf-treemap__tile-rect--active',
            ),
          }),
          clipUrl !== undefined &&
            m('g', {'clip-path': clipUrl}, [
              nameText !== '' &&
                m(
                  'text.pf-treemap__tile-label',
                  {
                    x: rect.x + padX,
                    y: rect.y + 13,
                    fill: tileLabelFill(node.seg.cssColor),
                  },
                  nameText,
                ),
              subText !== '' &&
                m(
                  'text.pf-treemap__tile-sub',
                  {
                    x: rect.x + padX,
                    y: rect.y + 25,
                    fill: tileSubLabelFill(node.seg.cssColor),
                  },
                  subText,
                ),
            ]),
        ],
      );
    };

    const isSameOrAncestor = (
      ancestorId: string,
      candidate: ResolvedNode,
    ): boolean =>
      candidate.id === ancestorId || candidate.ancestorIds.includes(ancestorId);

    const tileState = (
      node: ResolvedNode,
    ): 'normal' | 'active' | 'sibling' | 'dimmed' => {
      if (hoveredNode === undefined) return 'normal';
      if (
        hoveredNode.id === node.id ||
        node.ancestorIds.includes(hoveredNode.id)
      ) {
        return 'active';
      }
      if (
        hoveredNode.parentId !== undefined &&
        hoveredNode.parentId === node.parentId
      ) {
        return 'sibling';
      }
      return 'dimmed';
    };

    const renderPlacedNode = (placed: PlacedNode): m.Children => {
      const {node, rect, showHeader, headerHeight, children} = placed;
      const isRootLevel = node.depth === 1;
      const rx = isRootLevel ? 4 : node.depth === 2 ? 3 : 2;

      if (children.length === 0) {
        return renderTile(node, rect, rx, tileState(node));
      }

      const groupSelected =
        hoveredNode !== undefined &&
        (isSameOrAncestor(node.id, hoveredNode) ||
          node.ancestorIds.includes(hoveredNode.id));
      const groupDimmed = hoveredNode !== undefined && !groupSelected;
      const isDirectHover = hoveredNode?.id === node.id;

      const minValW = isRootLevel ? 115 : 100;
      const headerValText =
        showHeader && rect.w >= minValW ? formatValue(node.seg.value) : '';
      const charW = isRootLevel ? 6.3 : 5.7;
      const valCharW = isRootLevel ? 6.2 : 5.5;
      const swatchSize = isRootLevel ? 7 : 6;
      const swatchX = rect.x + (isRootLevel ? 5 : 4);
      const swatchY = rect.y + (headerHeight - swatchSize) / 2;
      const titleX = swatchX + swatchSize + 4;
      const textY = rect.y + (isRootLevel ? 13 : 11);
      const headerReservedRight =
        headerValText !== '' ? headerValText.length * valCharW + 10 : 5;
      const headerNameAvailW = Math.max(
        0,
        rect.w - (titleX - rect.x) - headerReservedRight,
      );
      const headerNameText = showHeader
        ? truncateText(node.seg.name, Math.floor(headerNameAvailW / charW))
        : '';
      const headerClipUrl = showHeader
        ? makeClip({x: rect.x, y: rect.y, w: rect.w, h: headerHeight})
        : undefined;

      return m(
        'g.pf-treemap__group',
        {
          key: node.id,
          class: classNames(
            groupDimmed && 'pf-treemap__group--dimmed',
            !isRootLevel && 'pf-treemap__group--nested',
          ),
        },
        [
          m('rect.pf-treemap__group-bg', {
            x: rect.x,
            y: rect.y,
            width: Math.max(0, rect.w),
            height: Math.max(0, rect.h),
            rx,
            ry: rx,
            fill: node.seg.cssColor,
            stroke: node.seg.cssColor,
            class: classNames(
              !isRootLevel && 'pf-treemap__group-bg--nested',
              isDirectHover && 'pf-treemap__group-bg--active',
            ),
          }),
          showHeader &&
            m(
              'g.pf-treemap__group-header',
              {
                'class': classNames(
                  isNodeClickable(node) &&
                    'pf-treemap__group-header--clickable',
                ),
                'clip-path': headerClipUrl,
                'onmouseenter': () => {
                  this.hoveredId = node.id;
                },
                'onmouseleave': () => {
                  if (this.hoveredId === node.id) {
                    this.hoveredId = undefined;
                  }
                },
                'onclick': () => activateNode(node),
              },
              [
                m('rect.pf-treemap__group-hit', {
                  x: rect.x,
                  y: rect.y,
                  width: Math.max(0, rect.w),
                  height: headerHeight,
                }),
                m('rect', {
                  x: swatchX,
                  y: swatchY,
                  width: swatchSize,
                  height: swatchSize,
                  rx: isRootLevel ? 2 : 1.5,
                  fill: node.seg.cssColor,
                }),
                headerNameText !== '' &&
                  m(
                    'text.pf-treemap__group-title',
                    {
                      x: titleX,
                      y: textY,
                      class: classNames(
                        !isRootLevel && 'pf-treemap__group-title--nested',
                      ),
                    },
                    headerNameText,
                  ),
                headerValText !== '' &&
                  m(
                    'text.pf-treemap__group-val',
                    {
                      x: rect.x + rect.w - (isRootLevel ? 6 : 4),
                      y: textY,
                      class: classNames(
                        !isRootLevel && 'pf-treemap__group-val--nested',
                      ),
                    },
                    headerValText,
                  ),
              ],
            ),
          children.map(renderPlacedNode),
        ],
      );
    };

    const groupElements = placedRoots.map(renderPlacedNode);

    return m('.pf-treemap', {className}, [
      // Zoom breadcrumb trail (shown when zoomed into a subtree)
      isZoomed &&
        m('.pf-treemap__crumbs', [
          trail.map((node, idx) => {
            const isLast = idx === trail.length - 1;
            return m(
              'span.pf-treemap__crumb-item',
              {key: `${idx}-${node.key ?? node.name}`},
              [
                idx > 0 &&
                  m(Icon, {
                    icon: 'chevron_right',
                    className: 'pf-treemap__crumb-sep',
                  }),
                m(
                  'button.pf-treemap__crumb',
                  {
                    type: 'button',
                    disabled: isLast,
                    className: classNames(
                      isLast && 'pf-treemap__crumb--current',
                    ),
                    onclick: () => {
                      this.zoomPath = this.zoomPath.slice(0, idx);
                      this.hoveredId = undefined;
                    },
                  },
                  node.name,
                ),
              ],
            );
          }),
          m('.pf-treemap__crumb-tail', [
            focusActions.map((act, i) =>
              m(
                'button.pf-treemap__crumb-action',
                {
                  key: `${act.label}-${i}`,
                  type: 'button',
                  title: act.label,
                  onclick: act.onclick,
                },
                [
                  m(Icon, {icon: act.icon ?? 'open_in_new'}),
                  m('span', act.label),
                ],
              ),
            ),
            m(
              'button.pf-treemap__crumb-reset',
              {
                type: 'button',
                onclick: () => {
                  this.zoomPath = [];
                  this.hoveredId = undefined;
                },
              },
              'Reset zoom',
            ),
          ]),
        ]),

      m('.pf-treemap__layout', [
        // Left: Squarified Treemap Card
        m('.pf-treemap__card', [
          m('.pf-treemap__card-header', [
            m('.pf-treemap__focus-meta', [
              isZoomed &&
                m(
                  'button.pf-treemap__back-btn',
                  {
                    type: 'button',
                    title: 'Zoom out one level',
                    onclick: stepOut,
                  },
                  m(Icon, {icon: 'arrow_back'}),
                ),
              m('span.pf-treemap__focus-name', focus.name),
              m('span.pf-treemap__focus-val', formatValue(focusTotal)),
              isZoomed && m('span.pf-treemap__focus-pct', `${focusSharePct}%`),
            ]),
          ]),

          m(
            '.pf-treemap__canvas-wrap',
            m(
              'svg.pf-treemap__svg',
              {
                'width': width,
                'height': height,
                'viewBox': `0 0 ${width} ${height}`,
                'style': {height: `${height}px`},
                'role': 'img',
                'aria-label': `${focus.name} treemap chart`,
              },
              [clipDefs.length > 0 && m('defs', clipDefs), groupElements],
            ),
          ),

          // Compact live readout footer inside the treemap card
          m(
            '.pf-treemap__card-footer',
            hoveredNode !== undefined && [
              m('span.pf-treemap__swatch', {
                style: {background: hoveredNode.seg.cssColor},
              }),
              m('span.pf-treemap__footer-name', hoveredNode.seg.name),
              m(
                'span.pf-treemap__footer-val',
                `${formatValue(hoveredNode.seg.value)} (${(hoveredNode.shareOfRoot * 100).toFixed(1)}%)`,
              ),
            ],
          ),
        ]),

        // Right: Synchronized Breakdown Legend
        showLegend &&
          parentNodes.length > 0 &&
          m('.pf-treemap__legend', [
            parentNodes.map((pNode) => {
              const subs = childrenByParentId.get(pNode.id) ?? [];
              const parentHovered =
                hoveredNode !== undefined &&
                isSameOrAncestor(pNode.id, hoveredNode);
              const canZoomParent = zoomable && pNode.hasChildren;
              const parentAction = pNode.seg.actions?.[0];

              return m('.pf-treemap__legend-group', {key: pNode.id}, [
                m(
                  '.pf-treemap__legend-item',
                  {
                    onmouseenter: () => {
                      this.hoveredId = pNode.id;
                    },
                    onmouseleave: () => {
                      if (this.hoveredId === pNode.id) {
                        this.hoveredId = undefined;
                      }
                    },
                  },
                  [
                    m(
                      'button.pf-treemap__legend-row.pf-treemap__legend-row--parent',
                      {
                        type: 'button',
                        className: classNames(
                          parentHovered && 'pf-treemap__legend-row--active',
                          (canZoomParent || parentAction !== undefined) &&
                            'pf-treemap__legend-row--zoomable',
                        ),
                        onclick: () => activateNode(pNode),
                      },
                      [
                        m('span.pf-treemap__swatch', {
                          style: {background: pNode.seg.cssColor},
                        }),
                        m('span.pf-treemap__legend-name', pNode.seg.name),
                        m(
                          'span.pf-treemap__legend-bar',
                          m('span.pf-treemap__legend-bar-fill', {
                            style: {
                              width: `${Math.min(100, Math.max(2, pNode.shareOfFocus * 100)).toFixed(1)}%`,
                              background: pNode.seg.cssColor,
                            },
                          }),
                        ),
                        m(
                          'span.pf-treemap__legend-val',
                          formatValue(pNode.seg.value),
                        ),
                        pNode.seg.delta !== undefined &&
                          m('span.pf-treemap__legend-delta', pNode.seg.delta),
                        m(
                          'span.pf-treemap__legend-pct',
                          `${(pNode.shareOfRoot * 100).toFixed(1)}%`,
                        ),
                        canZoomParent &&
                          m(Icon, {
                            icon: 'chevron_right',
                            className: 'pf-treemap__legend-chevron',
                          }),
                      ],
                    ),
                    parentAction !== undefined &&
                      m(
                        'button.pf-treemap__legend-action',
                        {
                          type: 'button',
                          title: parentAction.label,
                          onclick: () => parentAction.onclick(),
                        },
                        m(Icon, {icon: parentAction.icon ?? 'open_in_new'}),
                      ),
                  ],
                ),
                subs.length > 0 &&
                  m(
                    '.pf-treemap__legend-children',
                    subs.map((cNode) => {
                      const subHovered =
                        hoveredNode !== undefined &&
                        isSameOrAncestor(cNode.id, hoveredNode);
                      const canZoomSub = zoomable && cNode.hasChildren;
                      const subAction = cNode.seg.actions?.[0];
                      return m(
                        '.pf-treemap__legend-item',
                        {
                          key: cNode.id,
                          onmouseenter: () => {
                            this.hoveredId = cNode.id;
                          },
                          onmouseleave: () => {
                            if (this.hoveredId === cNode.id) {
                              this.hoveredId = undefined;
                            }
                          },
                        },
                        [
                          m(
                            'button.pf-treemap__legend-row.pf-treemap__legend-row--child',
                            {
                              type: 'button',
                              className: classNames(
                                subHovered && 'pf-treemap__legend-row--active',
                                (canZoomSub || subAction !== undefined) &&
                                  'pf-treemap__legend-row--zoomable',
                              ),
                              onclick: () => activateNode(cNode),
                            },
                            [
                              m(
                                'span.pf-treemap__swatch.pf-treemap__swatch--sm',
                                {
                                  style: {background: cNode.seg.cssColor},
                                },
                              ),
                              m('span.pf-treemap__legend-name', cNode.seg.name),
                              m(
                                'span.pf-treemap__legend-val',
                                formatValue(cNode.seg.value),
                              ),
                              cNode.seg.delta !== undefined &&
                                m(
                                  'span.pf-treemap__legend-delta',
                                  cNode.seg.delta,
                                ),
                              m(
                                'span.pf-treemap__legend-pct',
                                `${(cNode.shareOfRoot * 100).toFixed(1)}%`,
                              ),
                              canZoomSub &&
                                m(Icon, {
                                  icon: 'chevron_right',
                                  className: 'pf-treemap__legend-chevron',
                                }),
                            ],
                          ),
                          subAction !== undefined &&
                            m(
                              'button.pf-treemap__legend-action',
                              {
                                type: 'button',
                                title: subAction.label,
                                onclick: () => subAction.onclick(),
                              },
                              m(Icon, {icon: subAction.icon ?? 'open_in_new'}),
                            ),
                        ],
                      );
                    }),
                  ),
              ]);
            }),
          ]),
      ]),

      // Cursor-following rich tooltip
      hoveredNode !== undefined &&
        m(
          CursorTooltip,
          {
            position: PopupPosition.BottomStart,
            offset: TOOLTIP_OFFSET_PX,
            skidOffset: TOOLTIP_OFFSET_PX,
          },
          m('.pf-treemap-tooltip', [
            hoveredNode.seg.tooltip ??
              defaultTooltip(
                hoveredNode.seg,
                hoveredNode.shareOfRoot,
                formatValue,
              ),
            hoveredNode.hasChildren && zoomable
              ? m('.pf-treemap-tooltip__hint', 'Click to drill down further')
              : !hoveredNode.hasChildren &&
                hoveredNode.seg.actions?.[0] !== undefined &&
                m(
                  '.pf-treemap-tooltip__hint',
                  `Click to open: ${hoveredNode.seg.actions[0].label} ↗`,
                ),
          ]),
        ),
    ]);
  }
}
