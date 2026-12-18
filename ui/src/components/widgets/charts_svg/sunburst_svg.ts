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

// Pure SVG interactive Sunburst Chart widget.
// Renders hierarchical proportional data as concentric radial rings around a
// live readout donut center, with ancestor-lineage hover highlighting, rich
// cursor tooltips, multi-level click-to-zoom subtree exploration, and a
// synchronized breakdown legend.

import m from 'mithril';
import {classNames} from '../../../base/classnames';
import {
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
import './sunburst_svg.scss';

const TWO_PI = Math.PI * 2;
const START_ANGLE = -Math.PI / 2; // 12 o'clock
const FULL_CIRCLE_EPS = 1e-4;
const FULL_CIRCLE_LABEL_EPS = 0.05;
const RING_GAP_PX = 2.5;
const MIN_LABEL_ANGLE = 0.34;
const MIN_LABEL_ARC_PX = 48;
const ZOOM_ANIM_DURATION_MS = 320;
const VIEWPORT_EPS = 1e-5;

let nextSunburstInstanceId = 0;

export type SunburstSegment = HierarchySegment;

export interface SunburstSvgAttrs {
  readonly data: SunburstSegment;
  // Formats a segment's value for labels, center readout, and default tooltip.
  readonly formatValue?: (value: number) => string;
  // Diameter of the SVG sunburst in px (default: 350).
  readonly size?: number;
  // Maximum number of concentric rings rendered at once (default: 4). Deeper
  // children remain reachable by clicking a parent slice to zoom in.
  readonly maxVisibleDepth?: number;
  // Invoked when a segment is clicked.
  readonly onSegmentClick?: (seg: SunburstSegment) => void;
  // When true (default), clicking a segment with children zooms into it and
  // clicking the center donut steps back up one level.
  readonly zoomable?: boolean;
  // Show a synchronized interactive breakdown list beside the sunburst
  // (default: true).
  readonly showLegend?: boolean;
  readonly className?: string;
}

// Exported for testing.
export interface TreeNode {
  readonly index: number;
  readonly id: string;
  readonly parentId?: string;
  readonly seg: SunburstSegment;
  readonly color: string;
  readonly depth: number; // 0 for root, 1+ for descendants
  readonly x0: number; // normalized angular start in [0, 1]
  readonly x1: number; // normalized angular end in [0, 1]
  readonly rawKey: string;
  readonly stepKey: string;
  readonly fullPathKeys: readonly string[];
  readonly ancestorIds: ReadonlySet<string>;
  readonly hasPositiveChildren: boolean;
  readonly maxDescendantDepth: number;
}

interface SunburstViewport {
  readonly x0: number;
  readonly x1: number;
  readonly depthOffset: number;
  readonly visibleRings: number;
}

interface ZoomAnimation {
  readonly from: SunburstViewport;
  readonly to: SunburstViewport;
  readonly startMs: number;
  readonly durationMs: number;
}

// Exported for testing.
export function collectTree(root: SunburstSegment): {
  readonly rootNode: TreeNode;
  readonly nodes: TreeNode[];
  readonly nodesByParent: Map<string, TreeNode[]>;
  readonly nodeById: Map<string, TreeNode>;
} {
  const nodes: TreeNode[] = [];
  const nodesByParent = new Map<string, TreeNode[]>();
  const nodeById = new Map<string, TreeNode>();

  const build = (
    seg: SunburstSegment,
    depth: number,
    x0: number,
    x1: number,
    parentId: string | undefined,
    rawKey: string,
    stepKey: string,
    fullPathKeys: readonly string[],
    ancestorIds: ReadonlySet<string>,
    siblingIndex: number,
    siblingCount: number,
    parentBranchColor: string,
    parentDepthFromBranch: number,
  ): TreeNode => {
    const id = fullPathKeys.join('\u001f');
    const nextAncestors = new Set(ancestorIds);
    if (id !== '') {
      nextAncestors.add(id);
    }

    const {color, branchColor, depthFromBranch} = resolveHierarchyColor(
      seg,
      depth,
      siblingIndex,
      siblingCount,
      parentBranchColor,
      parentDepthFromBranch,
    );

    const positiveChildren: {
      readonly seg: SunburstSegment;
      readonly origIdx: number;
    }[] = [];
    let childTotal = 0;
    for (let i = 0; i < seg.children.length; i++) {
      const child = seg.children[i];
      if (child !== undefined && child.value > 0) {
        positiveChildren.push({seg: child, origIdx: i});
        childTotal += child.value;
      }
    }
    const hasPositiveChildren = childTotal > 0;
    const childNodes: TreeNode[] = [];
    let maxDescendantDepth = depth;

    // Reserve slot so pre-order traversal matches visual ring order.
    const slotIndex = nodes.length;
    const placeholder: TreeNode = {
      index: slotIndex,
      id,
      parentId,
      seg,
      color,
      depth,
      x0,
      x1,
      rawKey,
      stepKey,
      fullPathKeys,
      ancestorIds: nextAncestors,
      hasPositiveChildren,
      maxDescendantDepth: depth,
    };
    nodes.push(placeholder);

    if (hasPositiveChildren) {
      // Detect duplicate raw keys among siblings so every node gets a unique
      // key/path even if callers pass two slices with the same label.
      const keyCounts = new Map<string, number>();
      for (const c of seg.children) {
        const k = c.key ?? c.name;
        keyCounts.set(k, (keyCounts.get(k) ?? 0) + 1);
      }

      const denom =
        seg.value > 0 ? Math.max(seg.value, childTotal) : childTotal;
      const span = x1 - x0;
      let cursor = x0;

      for (let i = 0; i < positiveChildren.length; i++) {
        const entry = positiveChildren[i];
        if (entry === undefined) continue;
        const child = entry.seg;
        const nextCursor = cursor + (child.value / denom) * span;
        const cRawKey = child.key ?? child.name;
        const cStepKey = segmentKey(
          child,
          entry.origIdx,
          (keyCounts.get(cRawKey) ?? 0) > 1,
        );
        const childNode = build(
          child,
          depth + 1,
          cursor,
          nextCursor,
          id,
          cRawKey,
          cStepKey,
          [...fullPathKeys, cStepKey],
          nextAncestors,
          i,
          positiveChildren.length,
          branchColor,
          depthFromBranch,
        );
        childNodes.push(childNode);
        if (childNode.maxDescendantDepth > maxDescendantDepth) {
          maxDescendantDepth = childNode.maxDescendantDepth;
        }
        cursor = nextCursor;
      }
    }

    const resolved: TreeNode = {
      ...placeholder,
      maxDescendantDepth,
    };
    nodes[slotIndex] = resolved;
    nodeById.set(id, resolved);
    if (childNodes.length > 0) {
      nodesByParent.set(id, childNodes);
    }
    return resolved;
  };

  const rootRawKey = root.key ?? root.name;
  const rootNode = build(
    root,
    0,
    0,
    1,
    undefined,
    rootRawKey,
    rootRawKey,
    [],
    new Set(),
    0,
    1,
    ROOT_DEFAULT_COLOR,
    0,
  );
  return {rootNode, nodes, nodesByParent, nodeById};
}

function polarToCartesian(
  cx: number,
  cy: number,
  r: number,
  angle: number,
): {x: number; y: number} {
  return {
    x: cx + r * Math.cos(angle),
    y: cy + r * Math.sin(angle),
  };
}

// Builds an SVG path for an annular sector (wedge) between [r0, r1] and
// [startAngle, endAngle]. Splits near-360° rings into two 180° arcs so SVG
// arc rendering never collapses when start and end points coincide.
// Exported for testing.
export function annularArcPath(
  cx: number,
  cy: number,
  r0: number,
  r1: number,
  startAngle: number,
  endAngle: number,
): string {
  const sweep = endAngle - startAngle;
  if (sweep >= TWO_PI - FULL_CIRCLE_EPS) {
    const mid = startAngle + Math.PI;
    const o1 = polarToCartesian(cx, cy, r1, startAngle);
    const o2 = polarToCartesian(cx, cy, r1, mid);
    const i1 = polarToCartesian(cx, cy, r0, startAngle);
    const i2 = polarToCartesian(cx, cy, r0, mid);
    return [
      `M ${o1.x.toFixed(2)} ${o1.y.toFixed(2)}`,
      `A ${r1.toFixed(2)} ${r1.toFixed(2)} 0 1 1 ${o2.x.toFixed(2)} ${o2.y.toFixed(2)}`,
      `A ${r1.toFixed(2)} ${r1.toFixed(2)} 0 1 1 ${o1.x.toFixed(2)} ${o1.y.toFixed(2)}`,
      `M ${i1.x.toFixed(2)} ${i1.y.toFixed(2)}`,
      `A ${r0.toFixed(2)} ${r0.toFixed(2)} 0 1 0 ${i2.x.toFixed(2)} ${i2.y.toFixed(2)}`,
      `A ${r0.toFixed(2)} ${r0.toFixed(2)} 0 1 0 ${i1.x.toFixed(2)} ${i1.y.toFixed(2)}`,
      'Z',
    ].join(' ');
  }

  const largeArc = sweep > Math.PI ? 1 : 0;
  const pOuterStart = polarToCartesian(cx, cy, r1, startAngle);
  const pOuterEnd = polarToCartesian(cx, cy, r1, endAngle);
  const pInnerEnd = polarToCartesian(cx, cy, r0, endAngle);
  const pInnerStart = polarToCartesian(cx, cy, r0, startAngle);

  return [
    `M ${pOuterStart.x.toFixed(2)} ${pOuterStart.y.toFixed(2)}`,
    `A ${r1.toFixed(2)} ${r1.toFixed(2)} 0 ${largeArc} 1 ${pOuterEnd.x.toFixed(2)} ${pOuterEnd.y.toFixed(2)}`,
    `L ${pInnerEnd.x.toFixed(2)} ${pInnerEnd.y.toFixed(2)}`,
    `A ${r0.toFixed(2)} ${r0.toFixed(2)} 0 ${largeArc} 0 ${pInnerStart.x.toFixed(2)} ${pInnerStart.y.toFixed(2)}`,
    'Z',
  ].join(' ');
}

// Builds a single circular arc SVG path at radius `r` for curved `<textPath>`
// labels. Reverses arcs whose midpoint sits in the bottom half of the circle
// so text always reads upright left-to-right, and places near-360° rings along
// the upper semicircle centered at 12 o'clock.
// Exported for testing.
export function labelArcPath(
  cx: number,
  cy: number,
  r: number,
  startAngle: number,
  endAngle: number,
): {readonly d: string; readonly arcLen: number} {
  const sweep = endAngle - startAngle;
  if (sweep >= TWO_PI - FULL_CIRCLE_LABEL_EPS) {
    const p1 = polarToCartesian(cx, cy, r, -Math.PI);
    const p2 = polarToCartesian(cx, cy, r, 0);
    return {
      d: `M ${p1.x.toFixed(2)} ${p1.y.toFixed(2)} A ${r.toFixed(2)} ${r.toFixed(2)} 0 0 1 ${p2.x.toFixed(2)} ${p2.y.toFixed(2)}`,
      arcLen: r * Math.PI,
    };
  }

  const midAngle = (startAngle + endAngle) / 2;
  const labelSweep = Math.min(sweep, Math.PI * 1.9);
  const labelStart = midAngle - labelSweep / 2;
  const labelEnd = midAngle + labelSweep / 2;
  const flip = Math.sin(midAngle) > 0;
  const p1 = polarToCartesian(cx, cy, r, flip ? labelEnd : labelStart);
  const p2 = polarToCartesian(cx, cy, r, flip ? labelStart : labelEnd);
  const largeArc = labelSweep > Math.PI ? 1 : 0;
  const sweepFlag = flip ? 0 : 1;
  return {
    d: `M ${p1.x.toFixed(2)} ${p1.y.toFixed(2)} A ${r.toFixed(2)} ${r.toFixed(2)} 0 ${largeArc} ${sweepFlag} ${p2.x.toFixed(2)} ${p2.y.toFixed(2)}`,
    arcLen: r * labelSweep,
  };
}

function lerpViewport(
  from: SunburstViewport,
  to: SunburstViewport,
  t: number,
): SunburstViewport {
  return {
    x0: from.x0 + (to.x0 - from.x0) * t,
    x1: from.x1 + (to.x1 - from.x1) * t,
    depthOffset: from.depthOffset + (to.depthOffset - from.depthOffset) * t,
    visibleRings: from.visibleRings + (to.visibleRings - from.visibleRings) * t,
  };
}

function viewportsEqual(a: SunburstViewport, b: SunburstViewport): boolean {
  return (
    Math.abs(a.x0 - b.x0) < VIEWPORT_EPS &&
    Math.abs(a.x1 - b.x1) < VIEWPORT_EPS &&
    Math.abs(a.depthOffset - b.depthOffset) < VIEWPORT_EPS &&
    Math.abs(a.visibleRings - b.visibleRings) < VIEWPORT_EPS
  );
}

// Walks a saved zoom path (list of child keys) against the latest normalized
// tree. Falls back to the deepest still-matching ancestor if data changed.
// Exported for testing.
export function resolveZoomTrail(
  rootNode: TreeNode,
  nodesByParent: Map<string, TreeNode[]>,
  zoomPath: readonly string[],
): {readonly trail: TreeNode[]; readonly focus: TreeNode} {
  const trail: TreeNode[] = [rootNode];
  let cur = rootNode;
  for (const targetKey of zoomPath) {
    const children = nodesByParent.get(cur.id) ?? [];
    const next = children.find(
      (c) => c.stepKey === targetKey || c.rawKey === targetKey,
    );
    if (next === undefined || !next.hasPositiveChildren) break;
    trail.push(next);
    cur = next;
  }
  return {trail, focus: cur};
}

export class SunburstSvg implements m.ClassComponent<SunburstSvgAttrs> {
  private readonly instanceId = nextSunburstInstanceId++;
  private hoveredId?: string;
  private zoomPath: string[] = [];
  private currentView?: SunburstViewport;
  private pendingAnimFrom?: SunburstViewport;
  private anim?: ZoomAnimation;
  private rafId?: number;

  onremove() {
    this.cancelAnim();
    this.pendingAnimFrom = undefined;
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
    this.pendingAnimFrom = this.currentView;
    this.cancelAnim();
    this.zoomPath = [...nextPath];
    this.hoveredId = undefined;
  }

  view({attrs}: m.Vnode<SunburstSvgAttrs>): m.Children {
    const {
      data,
      formatValue = String,
      size = 350,
      maxVisibleDepth = 4,
      onSegmentClick,
      zoomable = true,
      showLegend = true,
      className,
    } = attrs;

    const maxDepthLimit = Math.max(1, Math.floor(maxVisibleDepth));
    const {rootNode, nodes, nodesByParent, nodeById} = collectTree(data);

    const {trail, focus} = zoomable
      ? resolveZoomTrail(rootNode, nodesByParent, this.zoomPath)
      : {trail: [rootNode], focus: rootNode};

    if (zoomable && trail.length - 1 !== this.zoomPath.length) {
      this.zoomPath = [...focus.fullPathKeys];
    }

    const focusTotal = focus.seg.value;
    const shareOfFocus = (node: TreeNode): number =>
      focusTotal > 0 ? node.seg.value / focusTotal : 0;

    const targetVisibleRings = Math.max(
      1,
      Math.min(maxDepthLimit, focus.maxDescendantDepth - focus.depth),
    );
    const targetView: SunburstViewport = {
      x0: focus.x0,
      x1: focus.x1,
      depthOffset: focus.depth,
      visibleRings: targetVisibleRings,
    };

    if (this.pendingAnimFrom !== undefined) {
      const from = this.pendingAnimFrom;
      this.pendingAnimFrom = undefined;
      if (!prefersReducedMotion() && !viewportsEqual(from, targetView)) {
        this.anim = {
          from,
          to: targetView,
          startMs: performance.now(),
          durationMs: ZOOM_ANIM_DURATION_MS,
        };
        this.currentView = from;
        this.scheduleFrame();
      } else {
        this.currentView = targetView;
      }
    } else if (this.anim !== undefined) {
      if (!viewportsEqual(this.anim.to, targetView)) {
        this.anim = {...this.anim, to: targetView};
      }
      const rawT = Math.min(
        1,
        Math.max(
          0,
          (performance.now() - this.anim.startMs) / this.anim.durationMs,
        ),
      );
      if (rawT >= 1) {
        this.currentView = this.anim.to;
        this.anim = undefined;
      } else {
        this.currentView = lerpViewport(
          this.anim.from,
          this.anim.to,
          easeOutCubic(rawT),
        );
        this.scheduleFrame();
      }
    } else {
      this.currentView = targetView;
    }

    const view = this.currentView;
    const isAnimating = this.anim !== undefined;

    const cx = size / 2;
    const cy = size / 2;
    const outerR = size / 2 - 6;
    const innerHoleR = Math.round(outerR * 0.3);
    const ringSpan = (outerR - innerHoleR) / Math.max(1, view.visibleRings);
    const viewSpan = view.x1 - view.x0;

    const rawHovered =
      !isAnimating && this.hoveredId !== undefined
        ? nodeById.get(this.hoveredId)
        : undefined;
    const hoveredNode =
      rawHovered !== undefined &&
      rawHovered.depth > focus.depth &&
      rawHovered.depth <= focus.depth + maxDepthLimit &&
      (focus.id === '' || rawHovered.ancestorIds.has(focus.id))
        ? rawHovered
        : undefined;

    const hasHiddenChildren = (node: TreeNode): boolean =>
      node.depth - focus.depth === maxDepthLimit && node.hasPositiveChildren;

    const isZoomed = trail.length > 1;
    const centerSeg = hoveredNode?.seg ?? focus.seg;
    const centerShare =
      hoveredNode !== undefined
        ? shareOfFocus(hoveredNode)
        : data.value > 0
          ? focus.seg.value / data.value
          : 1;

    const zoomInto = (
      fullPathKeys: readonly string[],
      seg: SunburstSegment,
    ) => {
      const hasChildren = seg.children.some((c) => c.value > 0);
      if (zoomable && hasChildren) {
        this.setZoomPath(fullPathKeys);
      }
      onSegmentClick?.(seg);
    };

    const trailSegments = trail.map((n) => n.seg);

    const stepOut = () => {
      if (!isZoomed) return;
      const parent = trail[trail.length - 2];
      this.setZoomPath(parent !== undefined ? parent.fullPathKeys : []);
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

    // Legend displays the focus node's immediate children (and their top
    // sub-children) sorted largest-first, linked bidirectionally with the SVG.
    const legendRoots = (nodesByParent.get(focus.id) ?? [])
      .slice()
      .sort((a, b) => b.seg.value - a.seg.value);

    const legendItems: HierarchyLegendItem[] = legendRoots.map((rootArc) => {
      const subs =
        maxDepthLimit >= 2
          ? (nodesByParent.get(rootArc.id) ?? [])
              .slice()
              .sort((a, b) => b.seg.value - a.seg.value)
          : [];
      const rootShare = shareOfFocus(rootArc);
      return {
        id: rootArc.id,
        seg: rootArc.seg,
        color: rootArc.color,
        barShare: rootShare,
        displayShare: rootShare,
        isHovered:
          hoveredNode !== undefined &&
          (hoveredNode.id === rootArc.id ||
            hoveredNode.ancestorIds.has(rootArc.id)),
        canZoom: zoomable && rootArc.hasPositiveChildren,
        onHover: (hovered) => setHovered(rootArc.id, hovered),
        onActivate: () => zoomInto(rootArc.fullPathKeys, rootArc.seg),
        children: subs.map((subArc) => ({
          id: subArc.id,
          seg: subArc.seg,
          color: subArc.color,
          displayShare: shareOfFocus(subArc),
          isHovered:
            hoveredNode !== undefined &&
            (hoveredNode.id === subArc.id ||
              hoveredNode.ancestorIds.has(subArc.id)),
          canZoom: zoomable && subArc.hasPositiveChildren,
          onHover: (hovered) => setHovered(subArc.id, hovered),
          onActivate: () => zoomInto(subArc.fullPathKeys, subArc.seg),
        })),
      };
    });

    const labelPathDefs: m.Children[] = [];
    const sliceElements: m.Children[] = [];

    if (viewSpan > 0) {
      for (const node of nodes) {
        if (node.depth === 0) continue;
        const relDepth = node.depth - view.depthOffset;
        if (relDepth <= 0 || relDepth >= view.visibleRings + 1) continue;
        if (node.x1 <= view.x0 + 1e-6 || node.x0 >= view.x1 - 1e-6) continue;

        const clampedX0 = Math.max(0, (node.x0 - view.x0) / viewSpan);
        const clampedX1 = Math.min(1, (node.x1 - view.x0) / viewSpan);
        const startAngle = START_ANGLE + clampedX0 * TWO_PI;
        const endAngle = START_ANGLE + clampedX1 * TWO_PI;
        const sweep = endAngle - startAngle;
        if (sweep <= FULL_CIRCLE_EPS) continue;

        const rawR0 = innerHoleR + (relDepth - 1) * ringSpan;
        const rawR1 = innerHoleR + relDepth * ringSpan - RING_GAP_PX;
        const r0 = Math.max(innerHoleR, rawR0);
        const r1 = Math.min(outerR, rawR1);
        if (r1 <= r0 + 0.5) continue;

        const d = annularArcPath(cx, cy, r0, r1, startAngle, endAngle);
        const innerFade = Math.min(1, Math.max(0, relDepth));
        const outerFade = Math.min(
          1,
          Math.max(0, view.visibleRings + 1 - relDepth),
        );
        const ringOpacity = isAnimating ? Math.min(innerFade, outerFade) : 1;

        const isHovered = hoveredNode?.id === node.id;
        const isRelated =
          hoveredNode === undefined ||
          hoveredNode.ancestorIds.has(node.id) ||
          node.ancestorIds.has(hoveredNode.id);
        const canZoom = zoomable && node.hasPositiveChildren;
        const nodeHasHiddenChildren = hasHiddenChildren(node);

        // Curved label along midR inside wide-enough wedges
        const midR = (r0 + r1) / 2;
        const labelArc = labelArcPath(cx, cy, midR, startAngle, endAngle);
        const showArcLabel =
          sweep >= MIN_LABEL_ANGLE &&
          labelArc.arcLen >= MIN_LABEL_ARC_PX &&
          r1 - r0 >= 18;
        const maxChars = Math.floor((labelArc.arcLen - 10) / 6.5);
        const shortText = showArcLabel
          ? truncateLabel(node.seg.name, maxChars, 3)
          : '';
        let labelPathId: string | undefined;
        if (shortText !== '') {
          labelPathId = `pf-sb-${this.instanceId}-${node.index}`;
          labelPathDefs.push(
            m('path', {
              key: labelPathId,
              id: labelPathId,
              d: labelArc.d,
            }),
          );
        }

        sliceElements.push(
          m(
            'g.pf-sunburst__slice',
            {
              key: node.id,
              style: {'--pf-seg-color': node.color},
              opacity:
                isAnimating && ringOpacity < 0.999
                  ? ringOpacity.toFixed(3)
                  : undefined,
              class: classNames(
                isHovered && 'pf-sunburst__slice--hovered',
                !isRelated && 'pf-sunburst__slice--dimmed',
                (canZoom || onSegmentClick !== undefined) &&
                  'pf-sunburst__slice--clickable',
                nodeHasHiddenChildren && 'pf-sunburst__slice--has-more',
              ),
              onmouseenter: () => setHovered(node.id, true),
              onmouseleave: () => setHovered(node.id, false),
              onclick: () => zoomInto(node.fullPathKeys, node.seg),
            },
            [
              m('path.pf-sunburst__arc', {d}),
              labelPathId !== undefined &&
                m(
                  'text.pf-sunburst__arc-label',
                  m(
                    'textPath',
                    {
                      href: `#${labelPathId}`,
                      startOffset: '50%',
                    },
                    shortText,
                  ),
                ),
            ],
          ),
        );
      }
    }

    const hoveredHasHiddenChildren =
      hoveredNode !== undefined && hasHiddenChildren(hoveredNode);
    const hoveredHint =
      hoveredNode === undefined
        ? undefined
        : hoveredHasHiddenChildren
          ? 'Click to drill down further'
          : hoveredNode.hasPositiveChildren && zoomable
            ? 'Click to zoom in'
            : undefined;

    return m('.pf-sunburst', {className}, [
      // Zoom breadcrumb trail (shown when zoomed into a subtree)
      m(HierarchyBreadcrumbs, {
        trail: trailSegments,
        onSelectCrumb: (idx) => {
          const target = trail[idx];
          this.setZoomPath(target !== undefined ? target.fullPathKeys : []);
        },
        onReset: () => this.setZoomPath([]),
      }),

      m('.pf-sunburst__layout', [
        // Left: Pure SVG Sunburst
        m('.pf-sunburst__chart', [
          m(
            'svg.pf-sunburst__svg',
            {
              'width': size,
              'height': size,
              'viewBox': `0 0 ${size} ${size}`,
              'class': classNames(isAnimating && 'pf-sunburst__svg--animating'),
              'role': 'img',
              'aria-label': `${focus.seg.name} sunburst chart`,
            },
            [
              labelPathDefs.length > 0 && m('defs', labelPathDefs),

              // Concentric arcs
              sliceElements,

              // Interactive Center Donut Hole
              m(
                'g.pf-sunburst__center',
                {
                  class: classNames(isZoomed && 'pf-sunburst__center--back'),
                  onclick: isZoomed ? stepOut : undefined,
                },
                [
                  m('circle.pf-sunburst__center-bg', {
                    cx,
                    cy,
                    r: Math.max(10, innerHoleR - 3),
                  }),
                  m(
                    'text.pf-sunburst__center-name',
                    {x: cx, y: cy - 16},
                    truncateLabel(centerSeg.name, 16, 3),
                  ),
                  m(
                    'text.pf-sunburst__center-value',
                    {x: cx, y: cy + 5},
                    formatValue(centerSeg.value),
                  ),
                  m(
                    'text.pf-sunburst__center-sub',
                    {x: cx, y: cy + 22},
                    hoveredNode !== undefined
                      ? `${(centerShare * 100).toFixed(1)}%` +
                          (hoveredHasHiddenChildren ? ' · click ▸' : '')
                      : isZoomed
                        ? '← Zoom out'
                        : '100%',
                  ),
                ],
              ),
            ],
          ),
        ]),

        // Right: Synchronized Breakdown Legend
        showLegend &&
          m(HierarchyLegend, {
            items: legendItems,
            formatValue,
            className: 'pf-sunburst__legend',
          }),
      ]),

      // Cursor-following rich tooltip
      hoveredNode !== undefined &&
        m(HierarchyTooltip, {
          seg: hoveredNode.seg,
          share: shareOfFocus(hoveredNode),
          formatValue,
          hint: hoveredHint,
        }),
    ]);
  }
}
