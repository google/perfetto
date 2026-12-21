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
 * |┌─────────────────────────────────────────────────────────────────────────┐|
 * || pf-track__header                                                        ||
 * │|┌─────────┐┌─────────────────────────────────────────┐┌─────────────────┐│|
 * │|│::before ||pf-track__shell                          ││pf-track__canvas ││|
 * │|│(Indent) ||┌───────────────────────────────────────┐││                 ││|
 * │|│         ||│pf-track__menubar (sticky)             │││                 ││|
 * │|│         ||│┌───────────────┐┌────────────────────┐│││                 ││|
 * │|│         ||││pf-track__title││pf-track__buttons   ││││                 ││|
 * │|│         ||│└───────────────┘└────────────────────┘│││                 ││|
 * │|│         ||└───────────────────────────────────────┘││                 ││|
 * │|└─────────┘└─────────────────────────────────────────┘└─────────────────┘│|
 * |└─────────────────────────────────────────────────────────────────────────┘|
 * |┌─────────────────────────────────────────────────────────────────────────┐|
 * || pf-track__children (if expanded with children)                          ||
 * |└─────────────────────────────────────────────────────────────────────────┘|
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
import {Icons} from '../../../base/semantic_icons';
import {Button, ButtonBar, ButtonVariant} from '../../../widgets/button';
import {Chip} from '../../../widgets/chip';
import {Intent} from '../../../widgets/common';
import {CursorTooltip} from '../../../widgets/cursor_tooltip';
import {Popup} from '../../../widgets/popup';
import {Stack} from '../../../widgets/stack';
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
export type TrackTreeVirtualization = 'none' | 'lite';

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

export interface TrackTreeItem {
  // Unique identifier used as Mithril key, DOM id, and drag/drop payload.
  readonly id: string;

  // Title rendered inside the track shell.
  readonly title: string;

  // Optional subtitle rendered underneath the title (or in the content area for
  // expanded summary tracks).
  readonly subtitle?: string;

  // Optional DOM `ref` attribute applied to the `.pf-track` element.
  readonly ref?: string;

  // Height of this track row in CSS pixels. Clamped to `minTrackHeightPx` and
  // rounded up to an integer. Defaults to `minTrackHeightPx`.
  readonly heightPx?: number;

  // Nested child tracks rendered when this track is expanded.
  readonly children?: ReadonlyArray<TrackTreeItem>;

  // Whether child tracks are hidden. Defaults to false (expanded).
  readonly collapsed?: boolean;

  // Whether to show the collapse chevron and toggle on shell click. Defaults to
  // `true` when `children` is non-empty, `false` otherwise.
  readonly collapsible?: boolean;

  // When true (and `TrackTreeAttrs.showHeadless` is false), this track is
  // not rendered and its children are hoisted to the same depth and stickyTop.
  readonly headless?: boolean;

  // Style this track as a summary/group track (sticky header when expanded).
  readonly summary?: boolean;

  // Optional chip labels rendered after the title.
  readonly chips?: ReadonlyArray<string>;

  // Optional buttons rendered on the right side of the track shell. May be a
  // factory function so off-screen lite tracks avoid building button vnodes.
  readonly buttons?: m.Children | (() => m.Children);

  // Render this track in error state (skips `onRender`).
  readonly error?: Error;

  // Highlight the track shell (e.g. active search match).
  readonly highlight?: boolean;

  // Tint the track shell to indicate it is part of the current selection.
  readonly selected?: boolean;

  // Override `TrackTreeAttrs.reorderable` for this track.
  readonly reorderable?: boolean;

  // Scroll this track into view when its DOM element is created.
  readonly scrollToOnCreate?: boolean;

  // Optional owning plugin ID and sub-feature name for attribution attributes.
  readonly pluginId?: string;
  readonly feature?: FeatureName;

  // Draws this track's content onto the shared overlay canvas when visible.
  // Skipped when `error` is set or when an expanded `summary` track has
  // children (whose header is sticky and displays its subtitle in the content
  // area).
  readonly onRender?: (ctx: TrackTreeCanvasDrawContext) => void;

  // Returns tooltip content rendered inside a CursorTooltip while this track's
  // content area is hovered.
  readonly renderTooltip?: () => m.Children;

  // Called when the track's shell is clicked to toggle collapse state.
  readonly onCollapsedChanged?: (collapsed: boolean, shiftKey: boolean) => void;

  // Mouse events within this track's content area.
  readonly onContentMouseMove?: (pos: Point2D, contentBounds: Bounds2D) => void;
  readonly onContentMouseOut?: () => void;
  readonly onContentClick?: (pos: Point2D, contentBounds: Bounds2D) => boolean;
  readonly onContentDoubleClick?: (
    pos: Point2D,
    contentBounds: Bounds2D,
  ) => boolean;

  // Drag-and-drop reorder callbacks when reorderable.
  readonly onMoveBefore?: (draggedTrackId: string) => void;
  readonly onMoveInside?: (draggedTrackId: string) => void;
  readonly onMoveAfter?: (draggedTrackId: string) => void;
}

export interface TrackTreeAttrs {
  // Top-level tracks to display in the scrolling stack.
  readonly tracks: ReadonlyArray<TrackTreeItem>;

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

  // Default `reorderable` setting for tracks that don't specify one.
  readonly reorderable?: boolean;

  // Scroll newly created tracks into view. Defaults to false.
  readonly scrollToNewTracks?: boolean;

  // Render tracks marked `headless: true` instead of hoisting their children.
  readonly showHeadless?: boolean;

  // Controls how off-screen tracks are rendered:
  // - 'none': all tracks render in full.
  // - 'lite': off-screen tracks render as bare transparent-title shells (keeps
  //   native Find on Page working while omitting buttons, content, and
  //   `data-owner`).
  // Defaults to 'lite'.
  readonly virtualization?: TrackTreeVirtualization;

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

  // Called after visible tracks are drawn (e.g. for selections or overlays).
  readonly onRenderForeground?: (ctx: TrackTreeOverlayDrawContext) => void;

  // Optional tree-level callback invoked for each visible, non-errored track
  // (in addition to `track.onRender`) so large trees can share one renderer
  // instead of allocating a closure per track.
  readonly onRenderTrack?: (ctx: TrackTreeCanvasDrawContext) => void;

  // Optional tree-level callbacks (invoked in addition to per-track callbacks)
  // so large trees can share a single handler instead of allocating closures
  // per track.
  readonly onCollapsedChanged?: (
    track: TrackTreeItem,
    collapsed: boolean,
    shiftKey: boolean,
  ) => void;
  readonly onMove?: (
    draggedTrackId: string,
    targetTrack: TrackTreeItem,
    position: TrackTreeMovePosition,
  ) => void;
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
  readonly renderTrackTooltip?: (track: TrackTreeItem) => m.Children;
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

function renderCrashButton(error: Error, pluginId: string | undefined) {
  return m(
    Popup,
    {
      trigger: m(Button, {
        icon: Icons.Crashed,
        compact: true,
      }),
    },
    m(
      '.pf-track__crash-popup',
      m('span', 'This track has crashed.'),
      pluginId && m('span', `Owning plugin: ${pluginId}`),
      m(Button, {
        label: 'View & Report Crash',
        intent: Intent.Primary,
        variant: ButtonVariant.Filled,
        className: Popup.DISMISS_POPUP_GROUP_CLASS,
        onclick: () => {
          throw error;
        },
      }),
    ),
  );
}

export class TrackTree implements m.ClassComponent<TrackTreeAttrs> {
  private canvasRect?: Rect2D;
  private hoveredTrackId?: string;
  private hoveredTrackHasTooltip = false;
  private mouseDownPos?: Vector2D;
  private selectionOccurred = false;
  private scrollIntoViewTrackId?: string;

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
    let top = 0;
    let hoveredTrack: TrackTreeItem | undefined;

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

      const collapsible = track.collapsible ?? hasChildren;
      const collapsed = collapsible ? (track.collapsed ?? false) : false;
      const expanded = hasChildren && !collapsed;
      const heightPx = resolveTrackHeight(track.heightPx, minTrackHeightPx);
      const trackTop = top;
      const verticalBounds: VerticalBounds = {
        top: trackTop,
        bottom: trackTop + heightPx,
      };
      top += heightPx;

      const isTrackOnScreen =
        virtualization === 'lite'
          ? (this.canvasRect?.overlaps({
              left: 0,
              right: 1,
              top: verticalBounds.top,
              bottom: verticalBounds.bottom,
            }) ?? false)
          : true;

      const layoutIndex = layoutItems.length;
      const shouldRenderCanvas =
        (track.onRender !== undefined || attrs.onRenderTrack !== undefined) &&
        track.error === undefined &&
        !(track.summary && expanded);

      // Placeholder entry inserted in pre-order; `isVisible` is updated below
      // once child visibility is known so ancestors of visible tracks stay
      // mounted in full mode (preserving sticky headers).
      layoutItems.push({
        track,
        depth,
        verticalBounds,
        stickyTop,
        isVisible: isTrackOnScreen,
        shouldRenderCanvas,
      });

      const childStickyTop =
        track.summary && expanded ? stickyTop + heightPx : stickyTop;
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
      if (isVisible !== isTrackOnScreen) {
        layoutItems[layoutIndex] = {
          ...layoutItems[layoutIndex]!,
          isVisible,
        };
      }

      if (track.id === this.hoveredTrackId) {
        hoveredTrack = track;
      }

      const lite = !isVisible;
      const topPx = trackTop - parentChildrenTop;
      const subtreeHeightPx = top - trackTop;
      const scrollToOnCreate = track.scrollToOnCreate ?? scrollToNewTracks;

      out.push(
        this.renderTrackRow(
          track,
          attrs,
          {
            depth,
            stickyTop,
            heightPx,
            topPx,
            subtreeHeightPx,
            collapsible,
            collapsed,
            expanded,
            lite,
            reorderable: track.reorderable ?? reorderable,
            scrollToOnCreate,
          },
          childVnodes,
        ),
      );

      return isVisible;
    };

    const rootVnodes: m.Vnode[] = [];
    for (const track of tracks) {
      layoutTrack(track, 0, 0, 0, rootVnodes);
    }

    if (rootVnodes.length === 0) {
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

          if (virtualization === 'lite') {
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
      hoveredTrack !== undefined && this.renderTooltip(hoveredTrack, attrs),
    );
  }

  private renderTrackRow(
    track: TrackTreeItem,
    attrs: TrackTreeAttrs,
    state: {
      readonly depth: number;
      readonly stickyTop: number;
      readonly heightPx: number;
      readonly topPx: number;
      readonly subtreeHeightPx: number;
      readonly collapsible: boolean;
      readonly collapsed: boolean;
      readonly expanded: boolean;
      readonly lite: boolean;
      readonly reorderable: boolean;
      readonly scrollToOnCreate: boolean;
    },
    childVnodes: ReadonlyArray<m.Vnode>,
  ): m.Vnode {
    const {
      depth,
      stickyTop,
      heightPx,
      topPx,
      subtreeHeightPx,
      collapsible,
      collapsed,
      expanded,
      lite,
      reorderable,
      scrollToOnCreate,
    } = state;
    const summary = Boolean(track.summary);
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
          [OWNER_ATTRIBUTE]: lite ? undefined : track.pluginId,
          [FEATURE_ATTRIBUTE]:
            !lite && track.pluginId ? track.feature : undefined,
          className: classNames(
            summary && 'pf-track__header--summary',
            expanded && 'pf-track__header--expanded',
            summary && expanded && 'pf-track__header--expanded--summary',
          ),
        },
        lite
          ? m(
              '.pf-track__shell.pf-track__shell--lite',
              {
                className: classNames(
                  collapsible && 'pf-track__shell--clickable',
                  track.highlight && 'pf-track__shell--highlight',
                  track.selected && 'pf-track__shell--selected',
                ),
              },
              track.title,
            )
          : this.renderShell(
              track,
              attrs,
              collapsible,
              collapsed,
              summary,
              reorderable,
            ),
        !lite && this.renderContent(track, attrs, summary && !collapsed),
      ),
      childVnodes.length > 0 && m('.pf-track__children', childVnodes),
    );
  }

  private renderShell(
    track: TrackTreeItem,
    attrs: TrackTreeAttrs,
    collapsible: boolean,
    collapsed: boolean,
    summary: boolean,
    reorderable: boolean,
  ): m.Vnode {
    const subtitleInContent = summary && !collapsed;
    const buttons =
      typeof track.buttons === 'function' ? track.buttons() : track.buttons;

    const dragHandlers = reorderable
      ? {
          draggable: true,
          ondragstart: (e: DragEvent) => {
            e.dataTransfer?.setData('text/plain', track.id);
          },
          ondragover: (e: DragEvent) => {
            const target = e.currentTarget as HTMLElement;
            const pos = getDropPosition(target, e, summary);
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
              const pos = getDropPosition(target, e, summary);
              if (pos === 'before') {
                track.onMoveBefore?.(draggedId);
              } else if (pos === 'inside') {
                track.onMoveInside?.(draggedId);
              } else {
                track.onMoveAfter?.(draggedId);
              }
              attrs.onMove?.(draggedId, track, pos);
            }
            clearDragClassnames(target);
          },
        }
      : undefined;

    return m(
      '.pf-track__shell',
      {
        className: classNames(
          collapsible && 'pf-track__shell--clickable',
          track.highlight && 'pf-track__shell--highlight',
          track.selected && 'pf-track__shell--selected',
        ),
        onclick: collapsible
          ? (e: MouseEvent) => {
              const nextCollapsed = !collapsed;
              track.onCollapsedChanged?.(nextCollapsed, e.shiftKey);
              attrs.onCollapsedChanged?.(track, nextCollapsed, e.shiftKey);
              if (nextCollapsed) {
                this.scrollIntoViewTrackId = track.id;
              }
            }
          : undefined,
        ...dragHandlers,
      },
      m(
        '.pf-track__menubar',
        collapsible
          ? m(Button, {
              className: 'pf-track__collapse-button',
              compact: true,
              icon: collapsed ? Icons.ExpandDown : Icons.ExpandUp,
            })
          : m('.pf-track__title-spacer'),
        m('.pf-track__title', track.title),
        track.chips &&
          m(
            Stack,
            {
              className: 'pf-track__chips',
              spacing: 'small',
              orientation: 'horizontal',
            },
            track.chips.map((chip) =>
              m(Chip, {label: chip, compact: true, rounded: true}),
            ),
          ),
        m(
          ButtonBar,
          {
            className: 'pf-track__buttons',
            // Block button clicks from hitting the shell's onclick handler.
            onclick: (e: MouseEvent) => e.stopPropagation(),
          },
          buttons,
          track.error && renderCrashButton(track.error, track.pluginId),
        ),
        track.subtitle &&
          !subtitleInContent &&
          m('.pf-track__subtitle', {title: track.subtitle}, track.subtitle),
      ),
    );
  }

  private renderContent(
    track: TrackTreeItem,
    attrs: TrackTreeAttrs,
    showSubtitleInContent: boolean,
  ): m.Vnode {
    return m(
      '.pf-track__canvas',
      {
        className: classNames(track.error && 'pf-track__canvas--error'),
        onmousemove: (e: MithrilEvent<MouseEvent>) => {
          e.redraw = false;
          const pos = currentTargetOffset(e);
          const bounds = getTargetContainerSize(e);
          this.setHoveredTrack(track, attrs);
          track.onContentMouseMove?.(pos, bounds);
          attrs.onContentMouseMove?.(track, pos, bounds);
        },
        onmouseout: () => {
          this.clearHoveredTrack(track, attrs);
          track.onContentMouseOut?.();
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
          const handled = track.onContentClick?.(pos, bounds) ?? false;
          const treeHandled =
            attrs.onContentClick?.(track, pos, bounds) ?? false;
          if (handled || treeHandled) {
            e.preventDefault();
          }
        },
        ondblclick: (e: MouseEvent) => {
          const pos = currentTargetOffset(e);
          const bounds = getTargetContainerSize(e);
          const handled = track.onContentDoubleClick?.(pos, bounds) ?? false;
          const treeHandled =
            attrs.onContentDoubleClick?.(track, pos, bounds) ?? false;
          if (handled || treeHandled) {
            e.preventDefault();
          }
        },
      },
      track.subtitle &&
        showSubtitleInContent &&
        m('.pf-track__subtitle', {title: track.subtitle}, track.subtitle),
    );
  }

  private setHoveredTrack(track: TrackTreeItem, attrs: TrackTreeAttrs): void {
    if (this.hoveredTrackId === track.id) return;
    const prevHadTooltip = this.hoveredTrackHasTooltip;
    const nextHasTooltip =
      track.renderTooltip !== undefined ||
      attrs.renderTrackTooltip !== undefined;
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
    attrs: TrackTreeAttrs,
  ): m.Children {
    const content =
      track.renderTooltip?.() ?? attrs.renderTrackTooltip?.(track);
    if (content === undefined || content === null || content === false) {
      return null;
    }
    return m(
      CursorTooltip,
      {className: 'pf-track-tree__tooltip'},
      withOwner(track.pluginId, content, track.feature),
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

      const trackDrawCtx: TrackTreeCanvasDrawContext = {
        ctx,
        renderer,
        size: trackRect,
        canvasRect,
        viewportRect,
        track,
        verticalBounds,
        depth,
      };
      track.onRender?.(trackDrawCtx);
      attrs.onRenderTrack?.(trackDrawCtx);
    }

    attrs.onRenderForeground?.(overlayCtx);
  }
}
