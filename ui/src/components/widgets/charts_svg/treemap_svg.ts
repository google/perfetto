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
// with multi-level click-to-zoom exploration, breadcrumb navigation, rich
// cursor tooltips, and a synchronized breakdown legend.

import m from 'mithril';
import {classNames} from '../../../base/classnames';
import {SimpleResizeObserver} from '../../../base/resize_observer';
import {Icon} from '../../../widgets/icon';
import {
  defaultHierarchyFormatValue,
  easeOutCubic,
  HierarchyBreadcrumbs,
  HierarchyLegend,
  type HierarchyLegendItem,
  type HierarchySegment,
  HierarchyTooltip,
  prefersReducedMotion,
  resolveHierarchyColor,
  ROOT_DEFAULT_COLOR,
  segmentKey,
  truncateLabel,
} from './hierarchy_chart';
import './treemap_svg.scss';

export type TreemapSegment = HierarchySegment;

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
const ZOOM_ANIM_DURATION_MS = 300;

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
  readonly color: string;
  readonly depth: number;
  readonly shareOfFocus: number;
  readonly shareOfRoot: number;
  readonly pathKeys: readonly string[];
  readonly fullPathKeys: readonly string[];
  readonly hasChildren: boolean;
}

interface PlacedNode {
  readonly node: ResolvedNode;
  readonly rect: TreemapRect;
  readonly showHeader: boolean;
  readonly headerHeight: number;
  readonly children: readonly PlacedNode[];
}

interface TreemapSceneSnapshot {
  readonly focusPathKeys: readonly string[];
  readonly viewport: TreemapRect;
  readonly placedRoots: readonly PlacedNode[];
  readonly rectById: ReadonlyMap<string, TreemapRect>;
}

interface TreemapZoomAnim {
  readonly from: TreemapSceneSnapshot;
  readonly startMs: number;
  readonly durationMs: number;
  readonly direction: 'in' | 'out';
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

// Exported for testing.
export function resolveTrail(
  root: TreemapSegment,
  zoomPath: readonly string[],
): {
  readonly trail: TreemapSegment[];
  readonly branchColor: string;
  readonly depthFromBranch: number;
} {
  const trail: TreemapSegment[] = [root];
  const rootColor = resolveHierarchyColor(root, 0, 0, 1, ROOT_DEFAULT_COLOR, 0);
  let branchColor = rootColor.branchColor;
  let depthFromBranch = rootColor.depthFromBranch;
  let cur = root;
  let curDepth = 0;

  for (const key of zoomPath) {
    const keyed = uniqueKeys(cur.children);
    const matchIdx = keyed.findIndex((item) => item.key === key);
    if (matchIdx === -1) break;
    const match = keyed[matchIdx];
    if (match === undefined) break;
    curDepth++;
    const resolved = resolveHierarchyColor(
      match.seg,
      curDepth,
      matchIdx,
      keyed.length,
      branchColor,
      depthFromBranch,
    );
    branchColor = resolved.branchColor;
    depthFromBranch = resolved.depthFromBranch;
    trail.push(match.seg);
    cur = match.seg;
  }
  return {trail, branchColor, depthFromBranch};
}

function lerpRect(a: TreemapRect, b: TreemapRect, t: number): TreemapRect {
  return {
    x: a.x + (b.x - a.x) * t,
    y: a.y + (b.y - a.y) * t,
    w: a.w + (b.w - a.w) * t,
    h: a.h + (b.h - a.h) * t,
  };
}

function mapRect(
  r: TreemapRect,
  fromBounds: TreemapRect,
  toBounds: TreemapRect,
): TreemapRect {
  const sx = fromBounds.w > 0 ? toBounds.w / fromBounds.w : 1;
  const sy = fromBounds.h > 0 ? toBounds.h / fromBounds.h : 1;
  return {
    x: toBounds.x + (r.x - fromBounds.x) * sx,
    y: toBounds.y + (r.y - fromBounds.y) * sy,
    w: r.w * sx,
    h: r.h * sy,
  };
}

function collectPlacedRects(
  nodes: readonly PlacedNode[],
  out: Map<string, TreemapRect>,
): void {
  for (const placed of nodes) {
    out.set(placed.node.id, placed.rect);
    if (placed.children.length > 0) {
      collectPlacedRects(placed.children, out);
    }
  }
}

function findDeepestMappedPrefix(
  keys: readonly string[],
  map: ReadonlyMap<string, TreemapRect>,
): {readonly id: string; readonly rect: TreemapRect} | undefined {
  for (let len = keys.length; len >= 1; len--) {
    const id = keys.slice(0, len).join('\u001f');
    const rect = map.get(id);
    if (rect !== undefined) return {id, rect};
  }
  return undefined;
}

function shouldShowHeader(placed: PlacedNode, rect: TreemapRect): boolean {
  if (placed.children.length === 0) return false;
  const isRootLevel = placed.node.depth === 1;
  const minHdrW = isRootLevel ? MIN_HEADER_W : MIN_SUBHEADER_W;
  const minHdrH = isRootLevel ? MIN_HEADER_H : MIN_SUBHEADER_H;
  return rect.w >= minHdrW && rect.h >= minHdrH;
}

function projectPlacedTree(
  nodes: readonly PlacedNode[],
  projectRect: (r: TreemapRect) => TreemapRect,
  outRects?: Map<string, TreemapRect>,
): PlacedNode[] {
  return nodes.map((placed) => {
    const rect = projectRect(placed.rect);
    outRects?.set(placed.node.id, rect);
    const children = projectPlacedTree(placed.children, projectRect, outRects);
    return {
      ...placed,
      rect,
      showHeader: shouldShowHeader(placed, rect),
      children,
    };
  });
}

export class TreemapSvg implements m.ClassComponent<TreemapSvgAttrs> {
  private readonly instanceId = nextTreemapInstanceId++;
  private hoveredId?: string;
  private zoomPath: string[] = [];
  private resizeObs?: Disposable;
  private observedWrap?: HTMLElement;
  private measuredWidth?: number;
  private lastSnapshot?: TreemapSceneSnapshot;
  private pendingAnimFrom?: TreemapSceneSnapshot;
  private anim?: TreemapZoomAnim;
  private rafId?: number;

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

  private cancelAnim() {
    if (
      this.rafId !== undefined &&
      typeof cancelAnimationFrame === 'function'
    ) {
      cancelAnimationFrame(this.rafId);
    }
    this.rafId = undefined;
    this.anim = undefined;
  }

  private scheduleFrame() {
    if (
      this.rafId === undefined &&
      typeof requestAnimationFrame === 'function'
    ) {
      this.rafId = requestAnimationFrame(() => {
        this.rafId = undefined;
        m.redraw();
      });
    }
  }

  private setZoomPath(nextPath: readonly string[]) {
    this.pendingAnimFrom = this.lastSnapshot;
    this.cancelAnim();
    this.zoomPath = [...nextPath];
    this.hoveredId = undefined;
  }

  oncreate({dom}: m.VnodeDOM<TreemapSvgAttrs>) {
    this.observeWrap(dom);
  }

  onupdate({dom}: m.VnodeDOM<TreemapSvgAttrs>) {
    this.observeWrap(dom);
  }

  onremove() {
    this.cancelAnim();
    this.pendingAnimFrom = undefined;
    this.resizeObs?.[Symbol.dispose]();
    this.resizeObs = undefined;
    this.observedWrap = undefined;
  }

  view({attrs}: m.CVnode<TreemapSvgAttrs>): m.Children {
    const {
      data,
      formatValue = defaultHierarchyFormatValue,
      width = this.measuredWidth ?? DEFAULT_WIDTH,
      height = DEFAULT_HEIGHT,
      onSegmentClick,
      zoomable = true,
      showLegend = true,
      maxVisibleDepth = DEFAULT_MAX_VISIBLE_DEPTH,
      className,
    } = attrs;
    const maxDepth = Math.max(1, Math.floor(maxVisibleDepth));

    const resolvedTrail = zoomable
      ? resolveTrail(data, this.zoomPath)
      : resolveTrail(data, []);
    const {trail} = resolvedTrail;
    if (zoomable && trail.length - 1 !== this.zoomPath.length) {
      this.zoomPath = this.zoomPath.slice(0, trail.length - 1);
    }
    const focusPathKeys = zoomable ? this.zoomPath.slice() : [];
    const focusDepth = trail.length - 1;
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
      parentBranchColor: string,
      parentDepthFromBranch: number,
    ): ResolvedNode[] => {
      const items = uniqueKeys(segments);
      const list: ResolvedNode[] = [];
      for (let i = 0; i < items.length; i++) {
        const item = items[i];
        if (item === undefined) continue;
        const pathKeys = [...pathPrefix, item.key];
        const fullPathKeys = [...focusPathKeys, ...pathKeys];
        const id = fullPathKeys.join('\u001f');
        const hasChildren = item.seg.children.some((g) => g.value > 0);
        const {color, branchColor, depthFromBranch} = resolveHierarchyColor(
          item.seg,
          focusDepth + depth,
          i,
          items.length,
          parentBranchColor,
          parentDepthFromBranch,
        );
        const node: ResolvedNode = {
          id,
          parentId,
          ancestorIds,
          seg: item.seg,
          color,
          depth,
          shareOfFocus: focusTotal > 0 ? item.seg.value / focusTotal : 0,
          shareOfRoot: rootTotal > 0 ? item.seg.value / rootTotal : 0,
          pathKeys,
          fullPathKeys,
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
            branchColor,
            depthFromBranch,
          );
          if (subs.length > 0) {
            childrenByParentId.set(id, subs);
          }
        }
      }
      return list;
    };

    const parentNodes = buildLevel(
      focus.children,
      1,
      undefined,
      [],
      [],
      resolvedTrail.branchColor,
      resolvedTrail.depthFromBranch,
    );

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

    const viewport: TreemapRect = {x: 0, y: 0, w: width, h: height};
    const placedRoots = layoutLevel(parentNodes, viewport, GROUP_GAP / 2);
    const targetRectById = new Map<string, TreemapRect>();
    collectPlacedRects(placedRoots, targetRectById);

    // Advance or initialize zoom animation state.
    let animT = 1;
    if (this.pendingAnimFrom !== undefined) {
      const from = this.pendingAnimFrom;
      this.pendingAnimFrom = undefined;
      const sameFocus =
        from.focusPathKeys.length === focusPathKeys.length &&
        from.focusPathKeys.every((k, i) => k === focusPathKeys[i]);
      if (!prefersReducedMotion() && !sameFocus) {
        const direction: 'in' | 'out' =
          focusPathKeys.length >= from.focusPathKeys.length ? 'in' : 'out';
        this.anim = {
          from,
          startMs: performance.now(),
          durationMs: ZOOM_ANIM_DURATION_MS,
          direction,
        };
        animT = 0;
        this.scheduleFrame();
      }
    } else if (this.anim !== undefined) {
      const rawT = Math.min(
        1,
        Math.max(
          0,
          (performance.now() - this.anim.startMs) / this.anim.durationMs,
        ),
      );
      if (rawT >= 1) {
        this.anim = undefined;
        animT = 1;
      } else {
        animT = easeOutCubic(rawT);
        this.scheduleFrame();
      }
    }

    const activeAnim = this.anim;
    const isAnimating = activeAnim !== undefined;

    let displayRoots: readonly PlacedNode[] = placedRoots;
    let exitingRoots: readonly PlacedNode[] = [];
    let exitingOpacity = 0;
    if (activeAnim !== undefined) {
      const renderedRects = new Map<string, TreemapRect>();
      exitingOpacity = Math.max(0, 1 - animT);

      if (activeAnim.direction === 'in') {
        const focusFrom = findDeepestMappedPrefix(
          focusPathKeys,
          activeAnim.from.rectById,
        );
        if (focusFrom !== undefined) {
          const curFocusRect = lerpRect(focusFrom.rect, viewport, animT);
          displayRoots = projectPlacedTree(
            placedRoots,
            (r) => mapRect(r, viewport, curFocusRect),
            renderedRects,
          );
          exitingRoots = projectPlacedTree(activeAnim.from.placedRoots, (r) =>
            mapRect(r, focusFrom.rect, curFocusRect),
          );
        } else {
          collectPlacedRects(placedRoots, renderedRects);
          exitingRoots = activeAnim.from.placedRoots;
        }
      } else {
        const anchorTo = findDeepestMappedPrefix(
          activeAnim.from.focusPathKeys,
          targetRectById,
        );
        if (anchorTo !== undefined) {
          const curAnchorRect = lerpRect(
            activeAnim.from.viewport,
            anchorTo.rect,
            animT,
          );
          displayRoots = projectPlacedTree(
            placedRoots,
            (r) => mapRect(r, anchorTo.rect, curAnchorRect),
            renderedRects,
          );
          exitingRoots = projectPlacedTree(activeAnim.from.placedRoots, (r) =>
            mapRect(r, activeAnim.from.viewport, curAnchorRect),
          );
        } else {
          collectPlacedRects(placedRoots, renderedRects);
          exitingRoots = activeAnim.from.placedRoots;
        }
      }

      this.lastSnapshot = {
        focusPathKeys,
        viewport,
        placedRoots: displayRoots,
        rectById: renderedRects,
      };
    } else {
      this.lastSnapshot = {
        focusPathKeys,
        viewport,
        placedRoots,
        rectById: targetRectById,
      };
    }

    const hoveredNode =
      !isAnimating && this.hoveredId !== undefined
        ? nodeById.get(this.hoveredId)
        : undefined;

    const activateNode = (node: ResolvedNode) => {
      if (zoomable && node.hasChildren) {
        this.setZoomPath(node.fullPathKeys);
      }
      onSegmentClick?.(node.seg);
    };

    const stepOut = () => {
      if (!isZoomed) return;
      this.setZoomPath(focusPathKeys.slice(0, -1));
    };

    const setHovered = (id: string, hovered: boolean) => {
      if (hovered) {
        if (!isAnimating) {
          this.hoveredId = id;
        }
      } else if (this.hoveredId === id) {
        this.hoveredId = undefined;
      }
    };

    const isNodeClickable = (node: ResolvedNode): boolean =>
      (zoomable && node.hasChildren) || onSegmentClick !== undefined;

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
      exiting: boolean,
    ): m.Children => {
      const showName = rect.w >= 34 && rect.h >= 17;
      const showValue = rect.w >= 46 && rect.h >= 31;
      const showPct = rect.w >= 86 && rect.h >= 31;
      const padX = 5;
      const availW = Math.max(0, rect.w - padX * 2);
      const nameText = showName
        ? truncateLabel(node.seg.name, Math.floor(availW / 6.3))
        : '';
      const rawSub = showPct
        ? `${formatValue(node.seg.value)} · ${(node.shareOfFocus * 100).toFixed(0)}%`
        : formatValue(node.seg.value);
      const subText = showValue
        ? truncateLabel(rawSub, Math.floor(availW / 5.5))
        : '';
      const clipUrl =
        nameText !== '' || subText !== '' ? makeClip(rect) : undefined;

      return m(
        'g.pf-treemap__tile',
        {
          key: exiting ? `exit:${node.id}` : node.id,
          style: {'--pf-seg-color': node.color},
          class: classNames(
            !exiting && isNodeClickable(node) && 'pf-treemap__tile--clickable',
            state === 'active' && 'pf-treemap__tile--active',
            state === 'sibling' && 'pf-treemap__tile--sibling',
            state === 'dimmed' && 'pf-treemap__tile--dimmed',
          ),
          onmouseenter: exiting ? undefined : () => setHovered(node.id, true),
          onmouseleave: exiting ? undefined : () => setHovered(node.id, false),
          onclick: exiting ? undefined : () => activateNode(node),
        },
        [
          m('rect.pf-treemap__tile-rect', {
            x: rect.x,
            y: rect.y,
            width: Math.max(0, rect.w),
            height: Math.max(0, rect.h),
            rx,
            ry: rx,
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
                  },
                  nameText,
                ),
              subText !== '' &&
                m(
                  'text.pf-treemap__tile-sub',
                  {
                    x: rect.x + padX,
                    y: rect.y + 25,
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

    const renderPlacedNode = (
      placed: PlacedNode,
      exiting = false,
    ): m.Children => {
      const {node, rect, showHeader, headerHeight, children} = placed;
      const isRootLevel = node.depth === 1;
      const rx = isRootLevel ? 4 : node.depth === 2 ? 3 : 2;

      if (children.length === 0) {
        return renderTile(
          node,
          rect,
          rx,
          exiting ? 'normal' : tileState(node),
          exiting,
        );
      }

      const groupSelected =
        !exiting &&
        hoveredNode !== undefined &&
        (isSameOrAncestor(node.id, hoveredNode) ||
          node.ancestorIds.includes(hoveredNode.id));
      const groupDimmed =
        !exiting && hoveredNode !== undefined && !groupSelected;
      const isDirectHover = !exiting && hoveredNode?.id === node.id;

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
        ? truncateLabel(node.seg.name, Math.floor(headerNameAvailW / charW))
        : '';
      const headerClipUrl = showHeader
        ? makeClip({x: rect.x, y: rect.y, w: rect.w, h: headerHeight})
        : undefined;

      return m(
        'g.pf-treemap__group',
        {
          key: exiting ? `exit:${node.id}` : node.id,
          style: {'--pf-group-color': node.color},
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
                  !exiting &&
                    isNodeClickable(node) &&
                    'pf-treemap__group-header--clickable',
                ),
                'clip-path': headerClipUrl,
                'onmouseenter': exiting
                  ? undefined
                  : () => setHovered(node.id, true),
                'onmouseleave': exiting
                  ? undefined
                  : () => setHovered(node.id, false),
                'onclick': exiting ? undefined : () => activateNode(node),
              },
              [
                m('rect.pf-treemap__group-hit', {
                  x: rect.x,
                  y: rect.y,
                  width: Math.max(0, rect.w),
                  height: headerHeight,
                }),
                m('rect.pf-treemap__group-swatch', {
                  x: swatchX,
                  y: swatchY,
                  width: swatchSize,
                  height: swatchSize,
                  rx: isRootLevel ? 2 : 1.5,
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
          children.map((child) => renderPlacedNode(child, exiting)),
        ],
      );
    };

    const groupElements = displayRoots.map((p) => renderPlacedNode(p, false));
    const exitingLayer =
      exitingRoots.length > 0 &&
      exitingOpacity > 0.001 &&
      m(
        'g.pf-treemap__exiting',
        {
          opacity: exitingOpacity.toFixed(3),
        },
        exitingRoots.map((p) => renderPlacedNode(p, true)),
      );
    const svgLayers = [m('g', groupElements), exitingLayer];

    const legendItems: HierarchyLegendItem[] = parentNodes.map((pNode) => {
      const subs = childrenByParentId.get(pNode.id) ?? [];
      return {
        id: pNode.id,
        seg: pNode.seg,
        color: pNode.color,
        barShare: pNode.shareOfFocus,
        displayShare: pNode.shareOfRoot,
        isHovered:
          hoveredNode !== undefined && isSameOrAncestor(pNode.id, hoveredNode),
        canZoom: zoomable && pNode.hasChildren,
        onHover: (hovered) => setHovered(pNode.id, hovered),
        onActivate: () => activateNode(pNode),
        children: subs.map((cNode) => ({
          id: cNode.id,
          seg: cNode.seg,
          color: cNode.color,
          displayShare: cNode.shareOfRoot,
          isHovered:
            hoveredNode !== undefined &&
            isSameOrAncestor(cNode.id, hoveredNode),
          canZoom: zoomable && cNode.hasChildren,
          onHover: (hovered) => setHovered(cNode.id, hovered),
          onActivate: () => activateNode(cNode),
        })),
      };
    });

    const hoveredHint =
      hoveredNode !== undefined && hoveredNode.hasChildren && zoomable
        ? 'Click to drill down further'
        : undefined;

    return m('.pf-treemap', {className}, [
      // Zoom breadcrumb trail (shown when zoomed into a subtree)
      m(HierarchyBreadcrumbs, {
        trail,
        onSelectCrumb: (idx) => this.setZoomPath(focusPathKeys.slice(0, idx)),
        onReset: () => this.setZoomPath([]),
      }),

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
                'class': classNames(
                  isAnimating && 'pf-treemap__svg--animating',
                ),
                'role': 'img',
                'aria-label': `${focus.name} treemap chart`,
              },
              [clipDefs.length > 0 && m('defs', clipDefs), ...svgLayers],
            ),
          ),

          // Compact live readout footer inside the treemap card
          m(
            '.pf-treemap__card-footer',
            hoveredNode !== undefined && [
              m('span.pf-hierarchy-chart__swatch', {
                style: {background: hoveredNode.color},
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
          m(HierarchyLegend, {
            items: legendItems,
            formatValue,
          }),
      ]),

      // Cursor-following rich tooltip
      hoveredNode !== undefined &&
        m(HierarchyTooltip, {
          seg: hoveredNode.seg,
          share: hoveredNode.shareOfRoot,
          formatValue,
          hint: hoveredHint,
        }),
    ]);
  }
}
