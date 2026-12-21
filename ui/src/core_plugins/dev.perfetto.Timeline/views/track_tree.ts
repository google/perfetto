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

/**
 * Pure, self-contained Mithril component that renders a hierarchical list of
 * tracks in a scrolling stack with a shared virtual overlay canvas, nested
 * indentation, sticky summary headers, off-screen lite virtualization,
 * drag-and-drop reordering callbacks, and hover tooltips.
 *
 * Each track row uses the following DOM structure:
 *
 * ┌───────────────────────────────────────────────────────────────────────────┐
 * │ pf-track                                                                  │
 * │┌─────────────────────────────────────────────────────────────────────────┐│
 * ││ pf-track__header                                                        ││
 * ││┌─────────┐┌─────────────────────────────────────────┐┌─────────────────┐││
 * │││::before ││pf-track__shell                          ││pf-track__canvas │││
 * │││(Indent) ││  (renderShell slot, lazy when !lite)    ││(renderContent)  │││
 * ││└─────────┘└─────────────────────────────────────────┘└─────────────────┘││
 * │└─────────────────────────────────────────────────────────────────────────┘│
 * │┌─────────────────────────────────────────────────────────────────────────┐│
 * ││ pf-track__children (if expanded with children)                          ││
 * │└─────────────────────────────────────────────────────────────────────────┘│
 * └───────────────────────────────────────────────────────────────────────────┘
 */

import './track_tree.scss';
import m from 'mithril';
import {classNames} from '../../../base/classnames';
import {currentTargetOffset} from '../../../base/dom_utils';
import {FEATURE_ATTRIBUTE, type FeatureName} from '../../../base/feature_name';
import {
  type Bounds2D,
  type Point2D,
  Rect2D,
  type Size2D,
  type Vector2D,
  type VerticalBounds,
} from '../../../base/geom';
import {clamp} from '../../../base/math_utils';
import type {MithrilEvent} from '../../../base/mithril_utils';
import {OWNER_ATTRIBUTE, withOwner} from '../../../base/owner_attribute';
import type {Renderer} from '../../../base/renderer';
import type {HTMLAttrs} from '../../../widgets/common';
import {CursorTooltip} from '../../../widgets/cursor_tooltip';
import {
  VirtualOverlayCanvas,
  type VirtualOverlayCanvasApi,
  type VirtualOverlayCanvasDrawContext,
} from '../../../widgets/virtual_overlay_canvas';

export const DEFAULT_MIN_TRACK_HEIGHT_PX = 18;
export const DEFAULT_TRACK_SHELL_WIDTH_PX = 250;

const DRAG_BEFORE_CLASS = 'pf-track__shell--drag-before';
const DRAG_INSIDE_CLASS = 'pf-track__shell--drag-inside';
const DRAG_AFTER_CLASS = 'pf-track__shell--drag-after';

export type TrackTreeMovePosition = 'before' | 'inside' | 'after';
export type TrackTreeVirtualization = 'none' | 'lite' | 'full';

export type TrackTreeShellAttrs = Pick<HTMLAttrs, 'onclick' | 'className'> & {
  readonly draggable?: boolean;
  readonly ondragstart?: (e: DragEvent) => void;
  readonly ondragover?: (e: DragEvent) => void;
  readonly ondragleave?: (e: DragEvent) => void;
  readonly ondrop?: (e: DragEvent) => void;
};

const EMPTY_SHELL_ATTRS: TrackTreeShellAttrs = {};

export interface TrackTreeItem {
  // Unique identifier used as Mithril key, DOM id, and drag/drop payload.
  readonly id: string;

  // Optional DOM `ref` attribute applied to the `.pf-track` element.
  readonly ref?: string;

  // Height of this track row in CSS pixels. Clamped to `minTrackHeightPx` and
  // rounded up to an integer. Defaults to `minTrackHeightPx`.
  readonly heightPx?: number;

  // Nested child tracks rendered when this track is expanded.
  readonly children?: ReadonlyArray<TrackTreeItem>;

  // Whether child tracks are hidden. Defaults to false (expanded).
  readonly collapsed?: boolean;

  // When true (and `TrackTreeAttrs.showHeadless` is false), this track is
  // not rendered and its children are hoisted to the same depth and stickyTop.
  readonly headless?: boolean;

  // When true and expanded with children, this track's header stays sticky and
  // offsets its descendants' `--sticky-top` (and skips `onRenderTrack`).
  readonly sticky?: boolean;

  // Plain text placed inside off-screen `lite` shells (rendered transparent so
  // native browser Find-on-Page still matches).
  readonly liteLabel?: string;

  // Scroll this track into view when its DOM element is created.
  readonly scrollToOnCreate?: boolean;
}

export interface TrackTreeRowState {
  readonly depth: number;
  readonly stickyTop: number;
  readonly heightPx: number;
  readonly hasChildren: boolean;
  readonly collapsed: boolean;
  readonly expanded: boolean;
  readonly lite: boolean;
  // Click and drag-and-drop attributes to spread onto the returned `TrackShell`
  // (or `.pf-track__shell` element). Empty when `lite` is true.
  readonly shellAttrs: TrackTreeShellAttrs;
}

export interface TrackTreeRowProps {
  readonly summary?: boolean;
  readonly error?: boolean;
  readonly reorderable?: boolean;
  readonly allowDropInside?: boolean;
  readonly pluginId?: string;
  readonly feature?: FeatureName;
  readonly hasTooltip?: boolean;
}

export interface TrackTreeLayoutItem {
  readonly track: TrackTreeItem;
  readonly depth: number;
  readonly verticalBounds: VerticalBounds;
  readonly stickyTop: number;
  readonly isVisible: boolean;
}

export interface TrackTreeCanvasDrawContext {
  // 2D canvas context clipped and translated so (0, 0) is the top-left of this
  // track's content area.
  readonly ctx: CanvasRenderingContext2D;

  // Renderer (WebGL when enabled and available, else Canvas2D), also clipped
  // and translated to this track's content area.
  readonly renderer: Renderer;

  // Size of this track's content area in CSS pixels.
  readonly size: Size2D;

  // Full floating canvas rect in track-tree coordinates (includes overdraw).
  readonly canvasRect: Rect2D;

  // Un-overdrawn visible viewport rect in track-tree coordinates.
  readonly viewportRect: Rect2D;

  // The track being drawn and its layout within the stack.
  readonly track: TrackTreeItem;
  readonly verticalBounds: VerticalBounds;
  readonly depth: number;
}

export interface TrackTreeOverlayDrawContext {
  // 2D canvas context in track-tree coordinates, clipped to `contentRect`.
  readonly ctx: CanvasRenderingContext2D;

  // Renderer in track-tree coordinates, clipped to `contentRect`.
  readonly renderer: Renderer;

  // Full size of the scrolling virtual canvas in CSS pixels.
  readonly size: Size2D;

  // Rect of the track content column (excluding the left track shell).
  readonly contentRect: Rect2D;

  // Full floating canvas rect in track-tree coordinates (includes overdraw).
  readonly canvasRect: Rect2D;

  // Un-overdrawn visible viewport rect in track-tree coordinates.
  readonly viewportRect: Rect2D;

  // All laid-out tracks in visual top-to-bottom order.
  readonly tracks: ReadonlyArray<TrackTreeLayoutItem>;
}

export interface TrackTreeAttrs {
  // Top-level tracks to display in the scrolling stack.
  readonly tracks: ReadonlyArray<TrackTreeItem>;

  // Lazy slot for the left shell column of each track. Invoked only when
  // `!state.lite` so off-screen rows avoid constructing vnodes.
  readonly renderShell: (
    item: TrackTreeItem,
    state: TrackTreeRowState,
  ) => m.Children;

  // Optional lazy slot for DOM inside `.pf-track__canvas` (e.g. an expanded
  // summary subtitle). Invoked only when `!state.lite`.
  readonly renderContent?: (
    item: TrackTreeItem,
    state: TrackTreeRowState,
  ) => m.Children;

  // Optional lazy presentation/behavior flags for visible (`!state.lite`) rows.
  readonly getRowProps?: (
    item: TrackTreeItem,
    state: TrackTreeRowState,
  ) => TrackTreeRowProps | undefined;

  // Optional tooltip content rendered inside a CursorTooltip while a track's
  // content area is hovered.
  readonly renderTooltip?: (item: TrackTreeItem) => m.Children;

  // Additional class names applied to the scrolling root element.
  readonly className?: string;

  // Optional inline styles applied to the scrolling root element.
  readonly style?: Partial<CSSStyleDeclaration>;

  // Optional DOM `ref` attribute applied to the inner scrolling track container
  // (e.g. for attaching a ZonedInteractionHandler).
  readonly containerRef?: string;

  // Minimum track height in CSS pixels. Defaults to 18.
  readonly minTrackHeightPx?: number;

  // Width of the left track shell column in CSS pixels. When omitted, reads
  // the CSS custom property `--track-shell-width` (defaulting to 250).
  readonly shellWidthPx?: number;

  // Default `reorderable` setting for rows that don't specify one.
  readonly reorderable?: boolean;

  // Scroll newly created tracks into view. Defaults to false.
  readonly scrollToNewTracks?: boolean;

  // Render tracks marked `headless: true` instead of hoisting their children.
  readonly showHeadless?: boolean;

  // Controls how off-screen tracks are rendered:
  // - 'none': all tracks render in full.
  // - 'lite': off-screen tracks render as bare transparent-label shells (keeps
  //   native Find on Page working while skipping `renderShell`, `renderContent`,
  //   `getRowProps`, event handlers, and `data-owner`).
  // - 'full': off-screen tracks are omitted from the DOM entirely; only visible
  //   tracks and their ancestors (for sticky headers) are mounted, while
  //   `--total-height` and `--subtree-height` preserve scroll geometry.
  // Defaults to 'lite'.
  readonly virtualization?: TrackTreeVirtualization;

  // When set to a track ID present in this tree, scrolls the container so that
  // track is centered in the viewport (works even when off-screen under
  // `virtualization: 'full'`). Calls `onScrolledToTrack` once scrolled.
  readonly scrollToTrackId?: string;
  readonly onScrolledToTrack?: (trackId: string) => void;

  // Optional ID of a track to highlight in addition to `track.highlight`
  // (e.g. active find-in-timeline match) without cloning the tracks array.
  readonly highlightedTrackId?: string;

  // Enable WebGL rendering on the underlying VirtualOverlayCanvas. Defaults to
  // false.
  readonly enableWebGL?: boolean;

  // Forwarded to VirtualOverlayCanvas. When true, the caller drives canvas
  // redraws via `onMount`'s API. Defaults to false.
  readonly disableCanvasRedrawOnMithrilUpdates?: boolean;

  // Content rendered when there are no visible tracks to display.
  readonly emptyState?: m.Children;

  // Called when the underlying VirtualOverlayCanvas mounts.
  readonly onMount?: (api: VirtualOverlayCanvasApi) => Disposable | void;

  // Called before visible tracks are drawn (e.g. for vertical gridlines).
  readonly onRenderBackground?: (ctx: TrackTreeOverlayDrawContext) => void;

  // Called for each visible, non-errored track (skipped for expanded sticky
  // rows).
  readonly onRenderTrack?: (ctx: TrackTreeCanvasDrawContext) => void;

  // Called after visible tracks are drawn (e.g. for selections or overlays).
  readonly onRenderForeground?: (ctx: TrackTreeOverlayDrawContext) => void;

  // Called when a clickable track shell is clicked.
  readonly onShellClick?: (
    item: TrackTreeItem,
    state: TrackTreeRowState,
    event: MouseEvent,
  ) => void;

  // Called when a reorderable track is dropped before/inside/after a target.
  readonly onMove?: (
    draggedTrackId: string,
    targetTrack: TrackTreeItem,
    position: TrackTreeMovePosition,
  ) => void;

  // Mouse events within a track's content area.
  readonly onContentMouseMove?: (
    track: TrackTreeItem,
    pos: Point2D,
    contentBounds: Bounds2D,
  ) => void;
  readonly onContentMouseOut?: (track: TrackTreeItem) => void;
  readonly onContentClick?: (
    track: TrackTreeItem,
    pos: Point2D,
    contentBounds: Bounds2D,
  ) => boolean;
  readonly onContentDoubleClick?: (
    track: TrackTreeItem,
    pos: Point2D,
    contentBounds: Bounds2D,
  ) => boolean;
  readonly onTrackHoverChanged?: (track: TrackTreeItem | undefined) => void;
}

interface LaidOutTrack extends TrackTreeLayoutItem {
  readonly shouldRenderCanvas: boolean;
}

function resolveTrackHeight(
  heightPx: number | undefined,
  minTrackHeightPx: number,
): number {
  if (heightPx === undefined) return minTrackHeightPx;
  return Math.ceil(Math.max(heightPx, minTrackHeightPx));
}

function measureShellWidth(dom: Element): number {
  const raw = getComputedStyle(dom).getPropertyValue('--track-shell-width');
  const parsed = Number.parseFloat(raw);
  return Number.isFinite(parsed) && parsed > 0
    ? parsed
    : DEFAULT_TRACK_SHELL_WIDTH_PX;
}

function findFirstTrackAtOrBelow(
  tracks: ReadonlyArray<LaidOutTrack>,
  y: number,
): number {
  let lo = 0;
  let hi = tracks.length;
  while (lo < hi) {
    const mid = (lo + hi) >>> 1;
    if (tracks[mid]!.verticalBounds.bottom <= y) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return lo;
}

function clearDragClassnames(target: HTMLElement): void {
  target.classList.remove(
    DRAG_BEFORE_CLASS,
    DRAG_INSIDE_CLASS,
    DRAG_AFTER_CLASS,
  );
}

function getDropPosition(
  target: HTMLElement,
  e: DragEvent,
  allowInside: boolean,
): TrackTreeMovePosition {
  const y = currentTargetOffset(e).y;
  if (allowInside) {
    const third = target.offsetHeight / 3;
    if (y < third) return 'before';
    if (y < third * 2) return 'inside';
    return 'after';
  }
  return y < target.offsetHeight / 2 ? 'before' : 'after';
}

function getTargetContainerSize(event: MouseEvent): Bounds2D {
  return (event.target as HTMLElement).getBoundingClientRect();
}

export class TrackTree implements m.ClassComponent<TrackTreeAttrs> {
  private canvasRect?: Rect2D;
  private hoveredTrackId?: string;
  private hoveredTrackHasTooltip = false;
  private mouseDownPos?: Vector2D;
  private selectionOccurred = false;
  private scrollIntoViewTrackId?: string;
  private layoutById = new Map<string, LaidOutTrack>();
  private hasTracks = false;

  view({attrs}: m.CVnode<TrackTreeAttrs>): m.Children {
    const {
      tracks,
      className,
      style,
      containerRef,
      minTrackHeightPx = DEFAULT_MIN_TRACK_HEIGHT_PX,
      shellWidthPx,
      reorderable = false,
      scrollToNewTracks = false,
      showHeadless = false,
      virtualization = 'lite',
      enableWebGL = false,
      disableCanvasRedrawOnMithrilUpdates = false,
      emptyState,
      onMount,
    } = attrs;

    const layoutItems: LaidOutTrack[] = [];
    const layoutById = new Map<string, LaidOutTrack>();
    const trackVisibility = virtualization !== 'none';
    let top = 0;
    let hoveredTrack: TrackTreeItem | undefined;
    let hoveredRowProps: TrackTreeRowProps | undefined;

    const layoutTrack = (
      track: TrackTreeItem,
      depth: number,
      stickyTop: number,
      parentChildrenTop: number,
      out: m.Vnode[],
    ): boolean => {
      const children = track.children;
      const hasChildren = children !== undefined && children.length > 0;

      if (track.headless && !showHeadless) {
        if (!hasChildren) return false;
        let anyChildVisible = false;
        for (const child of children) {
          if (layoutTrack(child, depth, stickyTop, parentChildrenTop, out)) {
            anyChildVisible = true;
          }
        }
        return anyChildVisible;
      }

      const collapsed = track.collapsed ?? false;
      const expanded = hasChildren && !collapsed;
      const sticky = Boolean(track.sticky);
      const heightPx = resolveTrackHeight(track.heightPx, minTrackHeightPx);
      const trackTop = top;
      const verticalBounds: VerticalBounds = {
        top: trackTop,
        bottom: trackTop + heightPx,
      };
      top += heightPx;

      const isTrackOnScreen = trackVisibility
        ? (this.canvasRect?.overlaps({
            left: 0,
            right: 1,
            top: verticalBounds.top,
            bottom: verticalBounds.bottom,
          }) ?? false)
        : true;

      const layoutIndex = layoutItems.length;
      const baseShouldRenderCanvas =
        attrs.onRenderTrack !== undefined && !(sticky && expanded);

      // Placeholder inserted in pre-order; updated once child visibility and
      // (for non-lite rows) `rowProps?.error` are known.
      layoutItems.push({
        track,
        depth,
        verticalBounds,
        stickyTop,
        isVisible: isTrackOnScreen,
        shouldRenderCanvas: baseShouldRenderCanvas,
      });

      const childStickyTop =
        sticky && expanded ? stickyTop + heightPx : stickyTop;
      const childrenTop = top;
      const childVnodes: m.Vnode[] = [];
      let anyChildVisible = false;
      if (expanded) {
        for (const child of children) {
          if (
            layoutTrack(
              child,
              depth + 1,
              childStickyTop,
              childrenTop,
              childVnodes,
            )
          ) {
            anyChildVisible = true;
          }
        }
      }

      const isVisible = isTrackOnScreen || anyChildVisible;
      const lite = !isVisible;
      const baseRowState: TrackTreeRowState = {
        depth,
        stickyTop,
        heightPx,
        hasChildren,
        collapsed,
        expanded,
        lite,
        shellAttrs: EMPTY_SHELL_ATTRS,
      };
      const rowProps = lite
        ? undefined
        : attrs.getRowProps?.(track, baseRowState);
      const rowState: TrackTreeRowState = lite
        ? baseRowState
        : {
            ...baseRowState,
            shellAttrs: this.buildShellAttrs(
              track,
              attrs,
              baseRowState,
              rowProps,
              rowProps?.reorderable ?? reorderable,
            ),
          };
      const shouldRenderCanvas =
        baseShouldRenderCanvas && !Boolean(rowProps?.error);

      if (
        isVisible !== isTrackOnScreen ||
        shouldRenderCanvas !== baseShouldRenderCanvas
      ) {
        layoutItems[layoutIndex] = {
          ...layoutItems[layoutIndex]!,
          isVisible,
          shouldRenderCanvas,
        };
      }
      layoutById.set(track.id, layoutItems[layoutIndex]!);

      if (track.id === this.hoveredTrackId) {
        hoveredTrack = track;
        hoveredRowProps = rowProps;
      }

      if (virtualization === 'full' && !isVisible) {
        return false;
      }
      const topPx = trackTop - parentChildrenTop;
      const subtreeHeightPx = top - trackTop;
      const scrollToOnCreate = track.scrollToOnCreate ?? scrollToNewTracks;

      out.push(
        this.renderTrackRow(
          track,
          attrs,
          rowState,
          rowProps,
          topPx,
          subtreeHeightPx,
          sticky,
          scrollToOnCreate,
          childVnodes,
        ),
      );

      return isVisible;
    };

    const rootVnodes: m.Vnode[] = [];
    for (const track of tracks) {
      layoutTrack(track, 0, 0, 0, rootVnodes);
    }

    this.layoutById = layoutById;
    this.hasTracks = layoutItems.length > 0;

    if (layoutItems.length === 0) {
      return emptyState ?? null;
    }

    const rootStyle: Partial<CSSStyleDeclaration> =
      shellWidthPx !== undefined
        ? ({
            ...style,
            '--track-shell-width': `${shellWidthPx}px`,
          } as Partial<CSSStyleDeclaration>)
        : (style ?? {});

    return m(
      VirtualOverlayCanvas,
      {
        className: classNames('pf-track-tree', className),
        style: rootStyle,
        overflowY: 'auto',
        overflowX: 'hidden',
        enableWebGL,
        disableCanvasRedrawOnMithrilUpdates,
        onMount,
        onCanvasRedraw: (drawCtx) => {
          this.drawCanvas(drawCtx, attrs, layoutItems);

          if (trackVisibility) {
            if (
              this.canvasRect === undefined ||
              !this.canvasRect.equals(drawCtx.canvasRect)
            ) {
              this.canvasRect = drawCtx.canvasRect;
              m.redraw();
            }
          }
        },
      },
      m(
        '.pf-track-tree__container',
        {
          ref: containerRef,
          style: {'--total-height': top},
        },
        rootVnodes,
      ),
      hoveredTrack !== undefined &&
        this.renderTooltip(hoveredTrack, hoveredRowProps, attrs),
    );
  }

  oncreate(vnode: m.VnodeDOM<TrackTreeAttrs>): void {
    this.handleScrollToTrack(vnode);
  }

  onupdate(vnode: m.VnodeDOM<TrackTreeAttrs>): void {
    this.handleScrollToTrack(vnode);
  }

  private handleScrollToTrack({attrs, dom}: m.VnodeDOM<TrackTreeAttrs>): void {
    const targetId = attrs.scrollToTrackId;
    if (
      targetId === undefined ||
      !this.hasTracks ||
      !(dom instanceof Element)
    ) {
      return;
    }
    const item = this.layoutById.get(targetId);
    if (!item) return;
    const {top, bottom} = item.verticalBounds;
    const trackHeight = bottom - top;
    const viewportHeight = dom.clientHeight;
    dom.scrollTop = Math.max(0, top - (viewportHeight - trackHeight) / 2);
    attrs.onScrolledToTrack?.(targetId);
  }

  private renderTrackRow(
    track: TrackTreeItem,
    attrs: TrackTreeAttrs,
    state: TrackTreeRowState,
    rowProps: TrackTreeRowProps | undefined,
    topPx: number,
    subtreeHeightPx: number,
    sticky: boolean,
    scrollToOnCreate: boolean,
    childVnodes: ReadonlyArray<m.Vnode>,
  ): m.Vnode {
    const {depth, stickyTop, heightPx, expanded, lite} = state;
    const summary = Boolean(rowProps?.summary);
    const shouldScrollIntoView = this.scrollIntoViewTrackId === track.id;

    return m(
      '.pf-track.pf-track--positioned',
      {
        key: track.id,
        id: track.id,
        ref: track.ref,
        style: {
          '--height': heightPx,
          '--depth': clamp(depth, 0, 16),
          '--sticky-top': Math.max(0, stickyTop),
          '--top': topPx,
          '--subtree-height': subtreeHeightPx,
        },
        oncreate: scrollToOnCreate
          ? ({dom}: m.VnodeDOM) =>
              dom.scrollIntoView({behavior: 'smooth', block: 'nearest'})
          : undefined,
        onupdate: shouldScrollIntoView
          ? ({dom}: m.VnodeDOM) => {
              dom.scrollIntoView({behavior: 'instant', block: 'nearest'});
              this.scrollIntoViewTrackId = undefined;
            }
          : undefined,
      },
      m(
        '.pf-track__header',
        {
          // Label the header rather than the whole track because the track also
          // contains its child tracks, which can belong to other plugins.
          // Off-screen `lite` tracks omit `data-owner` and `data-feature` so
          // screen-share snapshots skip measuring thousands of hidden tracks.
          [OWNER_ATTRIBUTE]: lite ? undefined : rowProps?.pluginId,
          [FEATURE_ATTRIBUTE]:
            !lite &&
            rowProps?.pluginId !== undefined &&
            rowProps.pluginId !== ''
              ? rowProps.feature
              : undefined,
          className: classNames(
            summary && 'pf-track__header--summary',
            expanded && 'pf-track__header--expanded',
            (sticky || summary) &&
              expanded &&
              'pf-track__header--expanded--summary',
          ),
        },
        lite
          ? m(
              '.pf-track__shell.pf-track__shell--lite',
              {
                className: classNames(
                  track.id === attrs.highlightedTrackId &&
                    'pf-track__shell--highlight',
                ),
              },
              track.liteLabel ?? '',
            )
          : attrs.renderShell(track, state),
        !lite && this.renderRowContent(track, attrs, state, rowProps),
      ),
      childVnodes.length > 0 && m('.pf-track__children', childVnodes),
    );
  }

  private buildShellAttrs(
    track: TrackTreeItem,
    attrs: TrackTreeAttrs,
    state: TrackTreeRowState,
    rowProps: TrackTreeRowProps | undefined,
    reorderable: boolean,
  ): TrackTreeShellAttrs {
    const allowDropInside =
      rowProps?.allowDropInside ?? Boolean(rowProps?.summary);

    const dragHandlers: TrackTreeShellAttrs = reorderable
      ? {
          draggable: true,
          ondragstart: (e: DragEvent) => {
            e.dataTransfer?.setData('text/plain', track.id);
          },
          ondragover: (e: DragEvent) => {
            const target = e.currentTarget as HTMLElement;
            const pos = getDropPosition(target, e, allowDropInside);
            clearDragClassnames(target);
            target.classList.add(
              pos === 'before'
                ? DRAG_BEFORE_CLASS
                : pos === 'inside'
                  ? DRAG_INSIDE_CLASS
                  : DRAG_AFTER_CLASS,
            );
          },
          ondragleave: (e: DragEvent) => {
            const target = e.currentTarget as HTMLElement;
            const related = e.relatedTarget as HTMLElement | null;
            if (related && !target.contains(related)) {
              clearDragClassnames(target);
            }
          },
          ondrop: (e: DragEvent) => {
            const target = e.currentTarget as HTMLElement;
            const draggedId = e.dataTransfer?.getData('text/plain');
            if (draggedId !== undefined) {
              const pos = getDropPosition(target, e, allowDropInside);
              attrs.onMove?.(draggedId, track, pos);
            }
            clearDragClassnames(target);
          },
        }
      : EMPTY_SHELL_ATTRS;

    const highlighted = track.id === attrs.highlightedTrackId;
    if (!attrs.onShellClick && !reorderable && !highlighted) {
      return EMPTY_SHELL_ATTRS;
    }

    return {
      ...dragHandlers,
      className: highlighted ? 'pf-track__shell--highlight' : undefined,
      onclick: attrs.onShellClick
        ? (e: MouseEvent) => {
            attrs.onShellClick?.(track, state, e);
            if (state.expanded) {
              this.scrollIntoViewTrackId = track.id;
            }
          }
        : undefined,
    };
  }

  private renderRowContent(
    track: TrackTreeItem,
    attrs: TrackTreeAttrs,
    state: TrackTreeRowState,
    rowProps: TrackTreeRowProps | undefined,
  ): m.Vnode {
    return m(
      '.pf-track__canvas',
      {
        className: classNames(rowProps?.error && 'pf-track__canvas--error'),
        onmousemove: (e: MithrilEvent<MouseEvent>) => {
          e.redraw = false;
          const pos = currentTargetOffset(e);
          const bounds = getTargetContainerSize(e);
          this.setHoveredTrack(track, rowProps?.hasTooltip, attrs);
          attrs.onContentMouseMove?.(track, pos, bounds);
        },
        onmouseout: () => {
          this.clearHoveredTrack(track, attrs);
          attrs.onContentMouseOut?.(track);
        },
        onmousedown: (e: MouseEvent) => {
          this.mouseDownPos = currentTargetOffset(e);
        },
        onmouseup: (e: MouseEvent) => {
          if (!this.mouseDownPos) return;
          if (
            this.mouseDownPos.sub(currentTargetOffset(e)).manhattanDistance > 1
          ) {
            this.selectionOccurred = true;
          }
          this.mouseDownPos = undefined;
        },
        onclick: (e: MouseEvent) => {
          // Suppress clicks that follow a drag gesture (e.g. area selection).
          if (this.selectionOccurred) {
            this.selectionOccurred = false;
            return;
          }
          const pos = currentTargetOffset(e);
          const bounds = getTargetContainerSize(e);
          const handled = attrs.onContentClick?.(track, pos, bounds) ?? false;
          if (handled) {
            e.preventDefault();
          }
        },
        ondblclick: (e: MouseEvent) => {
          const pos = currentTargetOffset(e);
          const bounds = getTargetContainerSize(e);
          const handled =
            attrs.onContentDoubleClick?.(track, pos, bounds) ?? false;
          if (handled) {
            e.preventDefault();
          }
        },
      },
      attrs.renderContent?.(track, state),
    );
  }

  private setHoveredTrack(
    track: TrackTreeItem,
    hasTooltip: boolean | undefined,
    attrs: TrackTreeAttrs,
  ): void {
    if (this.hoveredTrackId === track.id) return;
    const prevHadTooltip = this.hoveredTrackHasTooltip;
    const nextHasTooltip =
      attrs.renderTooltip !== undefined && (hasTooltip ?? true);
    this.hoveredTrackId = track.id;
    this.hoveredTrackHasTooltip = nextHasTooltip;
    attrs.onTrackHoverChanged?.(track);
    // mousemove suppresses Mithril redraws, so trigger a redraw when entering
    // or leaving a track that renders a tooltip.
    if (prevHadTooltip || nextHasTooltip) {
      m.redraw();
    }
  }

  private clearHoveredTrack(track: TrackTreeItem, attrs: TrackTreeAttrs): void {
    if (this.hoveredTrackId !== track.id) return;
    this.hoveredTrackId = undefined;
    this.hoveredTrackHasTooltip = false;
    attrs.onTrackHoverChanged?.(undefined);
  }

  private renderTooltip(
    track: TrackTreeItem,
    rowProps: TrackTreeRowProps | undefined,
    attrs: TrackTreeAttrs,
  ): m.Children {
    const content = attrs.renderTooltip?.(track);
    if (content === undefined || content === null || content === false) {
      return null;
    }
    return m(
      CursorTooltip,
      {className: 'pf-track-tree__tooltip'},
      withOwner(rowProps?.pluginId, content, rowProps?.feature),
    );
  }

  private drawCanvas(
    drawCtx: VirtualOverlayCanvasDrawContext,
    attrs: TrackTreeAttrs,
    layoutItems: ReadonlyArray<LaidOutTrack>,
  ): void {
    const {ctx, dom, virtualCanvasSize, canvasRect, viewportRect, renderer} =
      drawCtx;
    const shellWidth = attrs.shellWidthPx ?? measureShellWidth(dom);
    if (virtualCanvasSize.width <= shellWidth) {
      return;
    }

    const contentRect = new Rect2D({
      left: shellWidth,
      top: 0,
      right: virtualCanvasSize.width,
      bottom: virtualCanvasSize.height,
    });

    using _clip = renderer.clip(
      contentRect.left,
      contentRect.top,
      contentRect.width,
      contentRect.height,
    );

    const overlayCtx: TrackTreeOverlayDrawContext = {
      ctx,
      renderer,
      size: virtualCanvasSize,
      contentRect,
      canvasRect,
      viewportRect,
      tracks: layoutItems,
    };

    attrs.onRenderBackground?.(overlayCtx);

    const startIdx = findFirstTrackAtOrBelow(layoutItems, canvasRect.top);
    for (let i = startIdx; i < layoutItems.length; i++) {
      const item = layoutItems[i]!;
      const {track, verticalBounds, depth, shouldRenderCanvas} = item;
      if (verticalBounds.top >= canvasRect.bottom) {
        break;
      }
      if (!shouldRenderCanvas) {
        continue;
      }

      const trackRect = new Rect2D({
        left: contentRect.left,
        right: contentRect.right,
        top: verticalBounds.top,
        bottom: verticalBounds.bottom,
      });

      using _trackClip = renderer.clip(
        trackRect.left,
        trackRect.top,
        trackRect.width,
        trackRect.height,
      );
      using _trackTranslate = renderer.pushTransform({
        offsetX: trackRect.left,
        offsetY: trackRect.top,
      });

      attrs.onRenderTrack?.({
        ctx,
        renderer,
        size: trackRect,
        canvasRect,
        viewportRect,
        track,
        verticalBounds,
        depth,
      });
    }

    attrs.onRenderForeground?.(overlayCtx);
  }
}
