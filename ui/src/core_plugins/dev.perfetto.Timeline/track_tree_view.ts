// Copyright (C) 2024 The Android Open Source Project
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
 * This module provides the TrackNodeTree mithril component, which is
 * responsible for rendering out a tree of tracks and drawing their content
 * onto the canvas.
 * - Rendering track panels and handling nested and sticky headers.
 * - Managing the virtual canvas & drawing the grid-lines, tracks and overlays
 *   onto the canvas.
 * - Handling track interaction events such as dragging, panning and scrolling.
 */

import {hex} from 'color-convert';
import m from 'mithril';
import {classNames} from '../../base/classnames';
import {DisposableStack} from '../../base/disposable_stack';
import {findRef, toHTMLElement} from '../../base/dom_utils';
import {
  type HorizontalBounds,
  Rect2D,
  type Size2D,
  Transform1D,
  type VerticalBounds,
} from '../../base/geom';
import {HighPrecisionTime} from '../../base/high_precision_time';
import {HighPrecisionTimeSpan} from '../../base/high_precision_time_span';
import {ensureExists} from '../../base/assert';
import {Time, TimeSpan} from '../../base/time';
import {TimeScale} from '../../base/time_scale';
import {
  type DragEvent,
  ZonedInteractionHandler,
} from '../../base/zoned_interaction_handler';
import {PerfStats, runningStatStr} from '../../core/perf_stats';
import type {TraceImpl} from '../../core/trace_impl';
import type {TrackNode} from '../../public/workspace';
import type {SnapPoint} from '../../public/track';
import {VirtualOverlayCanvas} from '../../widgets/virtual_overlay_canvas';
import {
  COLOR_ACCENT,
  COLOR_BACKGROUND,
  COLOR_BACKGROUND_SECONDARY,
  COLOR_BORDER,
  COLOR_BORDER_SECONDARY,
  COLOR_NEUTRAL,
  COLOR_TEXT,
  COLOR_TEXT_MUTED,
  COLOR_TIMELINE_OVERLAY,
  TRACK_SHELL_WIDTH,
} from '../../frontend/css_constants';
import {generateTicks, getMaxMajorTicks, TickType} from './gridline_helper';
import {
  shiftDragPanInteraction,
  wheelNavigationInteraction,
} from './timeline_interactions';
import {getTrackHeight, TrackView} from './track_view';
import {drawVerticalLineAtTime} from '../../base/vertical_line_helper';
import {featureFlags} from '../../core/feature_flags';
import {EmptyState} from '../../widgets/empty_state';
import {Button, ButtonVariant} from '../../widgets/button';
import {Intent} from '../../widgets/common';
import {CursorTooltip} from '../../widgets/cursor_tooltip';
import {withOwner} from '../../base/owner_attribute';
import type {CanvasColors} from '../../public/canvas_colors';
import {Icons} from '../../base/semantic_icons';
import type {Renderer} from '../../base/renderer';

const WEBGL_RENDERING = featureFlags.register({
  id: 'webglRendering',
  name: 'WebGL rendering',
  description: `Use WebGL for rendering track rectangles. Falls back to
    Canvas 2D when disabled or unavailable.`,
  defaultValue: true,
});

export const SHOW_HEADLESS_TRACKS = featureFlags.register({
  id: 'showHeadlessTracks',
  name: 'Show headless tracks',
  description:
    'Show tracks marked as headless, which are normally hidden and used purely for organization. Debugging only.',
  defaultValue: false,
});

// Snap-to-boundaries feature constants
const SNAP_THRESHOLD_PX = 15;
const SNAP_ENABLED_DEFAULT = true;

// Cache for CSS color to packed RGBA conversion
const cssColorCache = new Map<string, number>();

// Convert a CSS color string to packed RGBA (0xRRGGBBAA)
function cssColorToRgba(cssColor: string): number {
  const cached = cssColorCache.get(cssColor);
  if (cached !== undefined) return cached;

  // Use an offscreen canvas to parse CSS color
  const canvas = document.createElement('canvas');
  canvas.width = 1;
  canvas.height = 1;
  const ctx = canvas.getContext('2d')!;
  ctx.fillStyle = cssColor;
  ctx.fillRect(0, 0, 1, 1);
  const imageData = ctx.getImageData(0, 0, 1, 1);
  const [r, g, b, a] = imageData.data;
  const packed = ((r! << 24) | (g! << 16) | (b! << 8) | a!) >>> 0;

  cssColorCache.set(cssColor, packed);
  return packed;
}

export interface TrackTreeViewAttrs {
  // Access to the trace, for accessing the track registry / selection manager.
  readonly trace: TraceImpl;

  // The root track node for tracks to display in this stack. This node is not
  // actually displayed, only its children are, but it's used for reordering
  // purposes if `reorderable` is set to true.
  readonly rootNode: TrackNode;

  // Additional class names to add to the root level element.
  readonly className?: string;

  // Allow nodes to be reordered by dragging and dropping.
  // Default: false
  readonly canReorderNodes?: boolean;

  // Adds a little remove button to each node.
  // Default: false
  readonly canRemoveNodes?: boolean;

  // Scroll to scroll to new tracks as they are added.
  // Default: false
  readonly scrollToNewTracks?: boolean;

  // If supplied, each track will be run though this filter to work out whether
  // to show it or not.
  readonly trackFilter?: (track: TrackNode) => boolean;

  readonly filtersApplied?: boolean;

  // Whether virtual scrolling is enabled. When true, offscreen tracks are not
  // rendered at all. When false, offscreen tracks render in "lite" mode.
  // Default: true
  readonly virtualScrollingEnabled?: boolean;
}

const TRACK_CONTAINER_REF = 'track-container';
const SCROLL_CONTAINER_REF = 'scroll-container';

export class TrackTreeView implements m.ClassComponent<TrackTreeViewAttrs> {
  private readonly trace: TraceImpl;
  private readonly trash = new DisposableStack();
  private interactions?: ZonedInteractionHandler;
  private perfStatsEnabled = false;
  private trackPerfStats = new WeakMap<TrackNode, PerfStats>();
  private perfStats = {
    totalTracks: 0,
    tracksOnCanvas: 0,
    renderStats: new PerfStats(10),
  };
  private areaDrag?: InProgressAreaSelection;
  private handleDrag?: InProgressHandleDrag;
  private canvasRect?: Rect2D;
  private currentSnapPoint?: SnapPoint;
  private snapEnabled = SNAP_ENABLED_DEFAULT;

  // Reference to the scroll container element
  private scrollContainer?: HTMLElement;

  // Store rendered tracks for scroll-to-track functionality
  private renderedTracks: TrackView[] = [];

  // Store attrs needed for position calculation outside of view()
  private rootNode?: TrackNode;
  private trackFilter?: (track: TrackNode) => boolean;
  private filtersApplied = false;

  constructor({attrs}: m.Vnode<TrackTreeViewAttrs>) {
    this.trace = attrs.trace;
  }

  // Calculate the height of a track (without rendering)
  private getNodeHeight(node: TrackNode, showHeadless: boolean): number {
    const renderer = node.uri
      ? this.trace.tracks.getWrappedTrack(node.uri)
      : undefined;
    return getTrackHeight(node, renderer?.track, showHeadless);
  }

  // Check if a node matches the filter
  private filterMatches(node: TrackNode): boolean {
    if (!this.trackFilter) return true;
    if (this.trackFilter(node)) return true;
    if (node.children?.some((c) => this.filterMatches(c))) return true;
    return false;
  }

  // Calculate subtree height for a node
  private getSubtreeHeightForNode(
    node: TrackNode,
    showHeadless: boolean,
  ): number {
    if (!this.filterMatches(node)) return 0;
    if (node.headless && !showHeadless) {
      let height = 0;
      for (const child of node.children) {
        height += this.getSubtreeHeightForNode(child, showHeadless);
      }
      return height;
    }
    const trackHeight = this.getNodeHeight(node, showHeadless);
    let childrenHeight = 0;
    if ((node.expanded || this.filtersApplied) && node.hasChildren) {
      for (const child of node.children) {
        childrenHeight += this.getSubtreeHeightForNode(child, showHeadless);
      }
    }
    return trackHeight + childrenHeight;
  }

  // Find the absolute position of a track by walking the tree
  private findTrackPosition(
    targetId: string,
    node: TrackNode,
    currentTop: number,
    showHeadless: boolean,
  ): {top: number; height: number} | undefined {
    if (!this.filterMatches(node)) return undefined;

    if (node.headless && !showHeadless) {
      // Headless nodes: search children without adding height
      for (const child of node.children) {
        const result = this.findTrackPosition(
          targetId,
          child,
          currentTop,
          showHeadless,
        );
        if (result) return result;
        currentTop += this.getSubtreeHeightForNode(child, showHeadless);
      }
      return undefined;
    }

    const trackHeight = this.getNodeHeight(node, showHeadless);

    // Check if this is the target
    if (node.id === targetId) {
      return {top: currentTop, height: trackHeight};
    }

    // Move past this track's header
    currentTop += trackHeight;

    // Search children if expanded
    if ((node.expanded || this.filtersApplied) && node.hasChildren) {
      for (const child of node.children) {
        const result = this.findTrackPosition(
          targetId,
          child,
          currentTop,
          showHeadless,
        );
        if (result) return result;
        currentTop += this.getSubtreeHeightForNode(child, showHeadless);
      }
    }

    return undefined;
  }

  private hoveredTrackNode?: TrackNode;

  view({attrs}: m.Vnode<TrackTreeViewAttrs>): m.Children {
    const {
      trace,
      scrollToNewTracks,
      canReorderNodes,
      canRemoveNodes,
      className,
      rootNode,
      trackFilter,
      filtersApplied,
      virtualScrollingEnabled = true,
    } = attrs;
    const showHeadlessTracks = SHOW_HEADLESS_TRACKS.get();

    // Store for use in scrollToTrack
    this.rootNode = rootNode;
    this.trackFilter = trackFilter;
    this.filtersApplied = filtersApplied ?? false;

    const renderedTracks = new Array<TrackView>();
    let top = 0;

    function filterMatches(node: TrackNode): boolean {
      if (!trackFilter) return true; // Filter ignored, show all tracks.

      // If this track name matches filter, show it.
      if (trackFilter(node)) return true;

      // Also show if any of our children match.
      if (node.children?.some(filterMatches)) return true;

      return false;
    }

    const useVirtualScrolling =
      virtualScrollingEnabled && this.canvasRect !== undefined;

    // Check if a region overlaps with the visible canvas
    const isOnScreen = (top: number, bottom: number): boolean => {
      if (!this.canvasRect) return true;
      return this.canvasRect.overlaps({left: 0, right: 1, top, bottom});
    };

    // Helper to calculate subtree height without rendering.
    // This is fast because it doesn't create TrackViews or vnodes.
    const getSubtreeHeight = (node: TrackNode): number => {
      if (!filterMatches(node)) return 0;
      if (node.headless && !showHeadlessTracks) {
        let height = 0;
        for (const child of node.children) {
          height += getSubtreeHeight(child);
        }
        return height;
      }
      // Get this track's height
      const renderer = node.uri
        ? trace.tracks.getWrappedTrack(node.uri)
        : undefined;
      const trackHeight = getTrackHeight(
        node,
        renderer?.track,
        showHeadlessTracks,
      );

      // Add children heights if expanded
      let childrenHeight = 0;
      if ((node.expanded || filtersApplied) && node.hasChildren) {
        for (const child of node.children) {
          childrenHeight += getSubtreeHeight(child);
        }
      }
      return trackHeight + childrenHeight;
    };

    // Recursively render tracks, maintaining hierarchy for sticky headers.
    // Returns {vnodes, subtreeHeight, isVisible} where subtreeHeight is the
    // total height of this track and all its children.
    // When virtual scrolling is enabled:
    //   - Each track uses absolute positioning within its parent container
    //   - Offscreen tracks are not rendered (container height maintains scroll)
    // When virtual scrolling is disabled:
    //   - All tracks are rendered, but offscreen tracks use lite mode
    const renderTrack = (
      node: TrackNode,
      depth: number,
      stickyTop: number,
      childrenContainerTop: number, // Top position of the parent's children container
    ): {vnodes: m.Children; subtreeHeight: number; isVisible: boolean} => {
      // Skip nodes that don't match the filter and have no matching children.
      if (!filterMatches(node)) {
        return {vnodes: false, subtreeHeight: 0, isVisible: false};
      }

      if (node.headless && !showHeadlessTracks) {
        // Headless nodes are invisible, just render children.
        const childNodes: m.Children = [];
        let totalChildHeight = 0;
        let atLeastOneChildVisible = false;
        for (const child of node.children) {
          const result = renderTrack(
            child,
            depth,
            stickyTop,
            childrenContainerTop,
          );
          childNodes.push(result.vnodes);
          totalChildHeight += result.subtreeHeight;
          if (result.isVisible) atLeastOneChildVisible = true;
        }
        return {
          vnodes: childNodes,
          subtreeHeight: totalChildHeight,
          isVisible: atLeastOneChildVisible,
        };
      }

      const trackView = new TrackView(trace, node, top, showHeadlessTracks);
      renderedTracks.push(trackView);

      // Advance the global top position.
      top += trackView.height;

      // Calculate this track's absolute top position (global)
      const trackAbsoluteTop = trackView.verticalBounds.top;

      // Calculate relative position within the parent's children container
      const relativeTop = trackAbsoluteTop - childrenContainerTop;

      // The children container for this track starts at the bottom of this track
      const myChildrenContainerTop = trackView.verticalBounds.bottom;

      // Advance the sticky top position for children, if we are sticky.
      const childStickyTop = node.isSummary
        ? stickyTop + trackView.height
        : stickyTop;

      // Calculate total children height and render only visible children
      const childNodes: m.Children = [];
      let childrenHeight = 0;
      let atLeastOneChildVisible = false;

      if ((node.expanded || filtersApplied) && node.hasChildren) {
        // For virtual scrolling, calculate positions first and only render visible
        let childTop = myChildrenContainerTop;
        for (const child of node.children) {
          const childSubtreeHeight = getSubtreeHeight(child);
          const childBottom = childTop + childSubtreeHeight;

          // Check if this child's subtree is on screen
          const childOnScreen =
            !useVirtualScrolling || isOnScreen(childTop, childBottom);

          if (childOnScreen) {
            // This child (or part of its subtree) is visible, render it
            const result = renderTrack(
              child,
              depth + 1,
              childStickyTop,
              myChildrenContainerTop,
            );
            if (result.isVisible) {
              atLeastOneChildVisible = true;
            }
            if (result.vnodes !== false) {
              childNodes.push(result.vnodes);
            }
          } else {
            // Child is completely offscreen, just advance the global top position
            // without rendering (for canvas drawing consistency)
            top += childSubtreeHeight;
          }

          childrenHeight += childSubtreeHeight;
          childTop = childBottom;
        }
      }

      const subtreeHeight = trackView.height + childrenHeight;
      const trackOnScreen = isOnScreen(
        trackAbsoluteTop,
        trackAbsoluteTop + trackView.height,
      );

      // Track is visible if it's on screen or has visible children
      const isVisible = trackOnScreen || atLeastOneChildVisible;

      // When virtual scrolling is enabled, skip rendering if this track itself
      // is offscreen AND has no visible children
      if (useVirtualScrolling && !trackOnScreen && !atLeastOneChildVisible) {
        return {vnodes: false, subtreeHeight, isVisible: false};
      }

      // Render this track with its children nested inside
      const vnodes = trackView.renderDOM(
        {
          // When virtual scrolling is disabled, use lite mode for offscreen tracks
          lite: !useVirtualScrolling && !isVisible,
          scrollToOnCreate: scrollToNewTracks,
          reorderable: canReorderNodes,
          removable: canRemoveNodes,
          stickyTop,
          depth,
          collapsible: !filtersApplied,
          // Use absolute positioning when virtual scrolling is enabled
          absoluteTop: useVirtualScrolling ? relativeTop : undefined,
          // Pass children height for the container
          childrenHeight: useVirtualScrolling ? childrenHeight : undefined,
          onTrackMouseOver: () => {
            this.hoveredTrackNode = node;
          },
          onTrackMouseOut: () => {
            this.hoveredTrackNode = undefined;
          },
        },
        childNodes,
      );

      return {vnodes, subtreeHeight, isVisible};
    };

    // Render all root-level tracks
    const trackVnodes: m.Children = [];
    let totalHeight = 0;

    for (const track of rootNode.children) {
      const result = renderTrack(track, 0, 0, 0); // Root level tracks, container starts at 0
      trackVnodes.push(result.vnodes);
      totalHeight += result.subtreeHeight;
    }

    // Store for scroll-to-track in onupdate
    this.renderedTracks = renderedTracks;

    // If there are no rendered tracks, show "empty state" placeholder.
    if (renderedTracks.length === 0) {
      if (filtersApplied) {
        // If we are filtering, show 'no matching tracks' empty state widget.
        return m(
          EmptyState,
          {
            className,
            title: `No tracks match track filter`,
          },
          m(Button, {
            intent: Intent.Primary,
            variant: ButtonVariant.Filled,
            label: 'Clear track filter',
            icon: Icons.FilterOff,
            onclick: () => trace.tracks.filters.clearAll(),
          }),
        );
      } else {
        // Not filtering, the workspace must be empty.
        return m(EmptyState, {
          className,
          icon: 'inbox',
          title: 'Empty workspace',
        });
      }
    }

    return m(
      VirtualOverlayCanvas,
      {
        ref: SCROLL_CONTAINER_REF,
        onMount: ({redrawCanvas}) =>
          attrs.trace.raf.addCanvasRedrawCallback(redrawCanvas),
        disableCanvasRedrawOnMithrilUpdates: true,
        className: classNames(className, 'pf-track-tree'),
        overflowY: 'auto',
        overflowX: 'hidden',
        enableWebGL: WEBGL_RENDERING.get(),
        onCanvasRedraw: ({ctx, virtualCanvasSize, canvasRect, renderer}) => {
          this.drawCanvas(
            ctx,
            virtualCanvasSize,
            renderedTracks,
            canvasRect,
            rootNode,
            renderer,
          );

          // The VOC can ask us to redraw the canvas for any number of
          // reasons, we're interested in the case where the canvas rect has
          // moved (which indicates that the user has scrolled enough to
          // warrant drawing more content). If so, we should redraw the DOM in
          // order to keep the track nodes inside the viewport rendering in
          // full-fat mode (or virtualized mode).
          if (
            this.canvasRect === undefined ||
            !this.canvasRect.equals(canvasRect)
          ) {
            this.canvasRect = canvasRect;
            m.redraw();
          }
        },
      },
      m(
        '',
        {
          ref: TRACK_CONTAINER_REF,
          style: useVirtualScrolling
            ? {position: 'relative', height: `${totalHeight}px`}
            : undefined,
        },
        trackVnodes,
      ),
      this.hoveredTrackNode && this.renderPopup(this.hoveredTrackNode),
    );
  }

  private renderPopup(trackNode: TrackNode) {
    const track = trackNode.uri
      ? this.trace.tracks.getTrack(trackNode.uri)
      : undefined;
    const tooltipNodes = track?.renderer.renderTooltip?.();
    if (!Boolean(tooltipNodes)) {
      return;
    }
    // The tooltip comes from the track's plugin, so label it with that plugin.
    return m(
      CursorTooltip,
      {className: 'pf-track__tooltip'},
      withOwner(track?.pluginId, tooltipNodes),
    );
  }

  oncreate(vnode: m.VnodeDOM<TrackTreeViewAttrs>) {
    this.trash.use(
      vnode.attrs.trace.perfDebugging.addContainer({
        setPerfStatsEnabled: (enable: boolean) => {
          this.perfStatsEnabled = enable;
        },
        renderPerfStats: () => {
          return [
            m(
              '',
              `${this.perfStats.totalTracks} tracks, ` +
                `${this.perfStats.tracksOnCanvas} on canvas.`,
            ),
            m('', runningStatStr(this.perfStats.renderStats)),
          ];
        },
      }),
    );

    this.onupdate(vnode);
  }

  onupdate({dom}: m.VnodeDOM<TrackTreeViewAttrs>) {
    // Depending on the state of the filter/workspace, we sometimes have a
    // TRACK_CONTAINER_REF element and sometimes we don't (see the view
    // function). This means the DOM element could potentially appear/disappear
    // or change every update cycle. This chunk of code hooks the
    // ZonedInteractionHandler back up again if the DOM element is present,
    // otherwise it just removes it.
    const interactionTarget = findRef(dom, TRACK_CONTAINER_REF) ?? undefined;
    if (interactionTarget !== this.interactions?.target) {
      this.interactions?.[Symbol.dispose]();
      if (!interactionTarget) {
        this.interactions = undefined;
      } else {
        this.interactions = new ZonedInteractionHandler(
          toHTMLElement(interactionTarget),
        );
      }
    }

    // Cache scroll container reference
    const scrollContainerEl = findRef(dom, SCROLL_CONTAINER_REF);
    if (scrollContainerEl) {
      this.scrollContainer = toHTMLElement(scrollContainerEl);
    }

    // Handle pending scroll-to-track requests. With virtual scrolling, the
    // target track may be rendered as a spacer, so we scroll the container
    // to the track's known vertical position instead of relying on DOM.
    const scrollToId = this.trace.tracks.scrollToTrackNodeId;
    if (scrollToId !== undefined) {
      // Only clear the scroll request if we found the track in this tree.
      // This allows other TrackTreeView instances (e.g., pinned vs main) to
      // handle the scroll if the track isn't in this tree.
      if (this.scrollToTrack(scrollToId)) {
        this.trace.tracks.scrollToTrackNodeId = undefined;
      }
    }
  }

  // Returns true if the track was found and scrolled to, false otherwise.
  private scrollToTrack(trackId: string): boolean {
    if (!this.scrollContainer) return false;

    // First, try to find in rendered tracks (fast path)
    const trackView = this.renderedTracks.find((tv) => tv.node.id === trackId);
    if (trackView) {
      const targetTop = trackView.verticalBounds.top;
      const trackHeight = trackView.height;
      const viewportHeight = this.scrollContainer.clientHeight;
      const scrollTop = targetTop - (viewportHeight - trackHeight) / 2;
      this.scrollContainer.scrollTop = Math.max(0, scrollTop);
      return true;
    }

    // Track not rendered (virtual scrolling) - calculate position by walking tree
    if (!this.rootNode) return false;

    const showHeadless = SHOW_HEADLESS_TRACKS.get();
    let position: {top: number; height: number} | undefined;
    let currentTop = 0;
    for (const child of this.rootNode.children) {
      position = this.findTrackPosition(
        trackId,
        child,
        currentTop,
        showHeadless,
      );
      if (position) break;
      currentTop += this.getSubtreeHeightForNode(child, showHeadless);
    }

    if (position) {
      const viewportHeight = this.scrollContainer.clientHeight;
      const scrollTop = position.top - (viewportHeight - position.height) / 2;
      this.scrollContainer.scrollTop = Math.max(0, scrollTop);
      return true;
    }

    return false;
  }

  onremove() {
    this.interactions?.[Symbol.dispose]();
  }

  private drawCanvas(
    ctx: CanvasRenderingContext2D,
    size: Size2D,
    renderedTracks: ReadonlyArray<TrackView>,
    floatingCanvasRect: Rect2D,
    rootNode: TrackNode,
    renderer: Renderer,
  ) {
    const timelineRect = new Rect2D({
      left: TRACK_SHELL_WIDTH,
      top: 0,
      right: size.width,
      bottom: size.height,
    });

    // Always grab the latest visible window and create a timescale out of
    // it.
    const visibleWindow = this.trace.timeline.visibleWindow;
    const timescale = new TimeScale(visibleWindow, timelineRect);

    const start = performance.now();

    // Clip to the timeline area for WebGL rendering
    using _clip = renderer.clip(
      timelineRect.left,
      timelineRect.top,
      timelineRect.width,
      timelineRect.height,
    );

    this.drawGridLines(renderer, timescale, timelineRect);

    const colors: CanvasColors = {
      COLOR_BORDER,
      COLOR_BORDER_SECONDARY,
      COLOR_BACKGROUND_SECONDARY,
      COLOR_ACCENT,
      COLOR_BACKGROUND,
      COLOR_NEUTRAL,
      COLOR_TEXT,
      COLOR_TEXT_MUTED,
      COLOR_TIMELINE_OVERLAY,
    };

    // Render all track content (WebGL rectangles + Canvas 2D text)
    const tracksOnCanvas = this.drawTracks(
      renderedTracks,
      floatingCanvasRect,
      size,
      ctx,
      timelineRect,
      visibleWindow,
      colors,
      renderer,
    );

    this.drawHoveredNoteVertical(ctx, timescale, size);
    this.drawHoveredCursorVertical(ctx, timescale, size);
    this.drawNoteVerticals(ctx, timescale, size);
    this.drawAreaSelection(ctx, timescale, size);
    this.updateInteractions(timelineRect, timescale, size, renderedTracks);

    this.trace.tracks.overlays.forEach((overlay) => {
      overlay.render(ctx, timescale, size, renderedTracks, colors, rootNode);
    });

    const renderTime = performance.now() - start;
    this.updatePerfStats(renderTime, renderedTracks.length, tracksOnCanvas);
  }

  private drawGridLines(
    renderer: Renderer,
    timescale: TimeScale,
    timelineRect: Rect2D,
  ): void {
    if (timelineRect.width <= 0 || timescale.timeSpan.duration <= 0n) {
      return;
    }

    const maxMajorTicks = getMaxMajorTicks(timelineRect.width);
    const offset = this.trace.timeline.getTimeAxisOrigin();

    // Collect all major tick positions
    const tickPositions: number[] = [];
    for (const {type, time} of generateTicks(
      timescale.timeSpan.toTimeSpan(),
      maxMajorTicks,
      offset,
    )) {
      if (type === TickType.MAJOR) {
        tickPositions.push(Math.floor(timescale.timeToPx(time)));
      }
    }

    if (tickPositions.length === 0) return;

    // Create buffers for WebGL rendering
    const count = tickPositions.length;
    const starts = new Float32Array(count);
    const ends = new Float32Array(count);
    const colors = new Uint32Array(count);
    const patterns = new Uint8Array(count);
    const depths = new Uint16Array(count);
    const gridColor = cssColorToRgba(COLOR_BORDER_SECONDARY);

    for (let i = 0; i < count; i++) {
      starts[i] = tickPositions[i]!;
      ends[i] = tickPositions[i]! + 1;
      colors[i] = gridColor;
      patterns[i] = 0;
      depths[i] = 0;
    }

    // Use the slice shader to draw gridlines as 1px wide slices spanning the
    // height of the timeline. This is sort of abusing the slice renderer, but
    // it allows us to draw gridlines without needing a separate shader program,
    // and seeing as slices are just rectangles, it's a decent fit.
    renderer.drawSlices(
      {
        starts,
        ends,
        depths,
        colors,
        patterns,
        count,
      },
      {
        rowHeight: timelineRect.height,
      },
      Transform1D.Identity,
    );
  }

  // Render all tracks - WebGL rectangles and Canvas 2D content in one pass
  private drawTracks(
    renderedTracks: ReadonlyArray<TrackView>,
    floatingCanvasRect: Rect2D,
    size: Size2D,
    ctx: CanvasRenderingContext2D,
    timelineRect: Rect2D,
    visibleWindow: HighPrecisionTimeSpan,
    colors: CanvasColors,
    renderer: Renderer,
  ) {
    let tracksOnCanvas = 0;
    for (const trackView of renderedTracks) {
      const {verticalBounds} = trackView;
      if (
        floatingCanvasRect.overlaps({
          ...verticalBounds,
          left: 0,
          right: size.width,
        })
      ) {
        trackView.drawCanvas(
          ctx,
          timelineRect,
          visibleWindow,
          this.perfStatsEnabled,
          this.trackPerfStats,
          colors,
          renderer,
        );
        ++tracksOnCanvas;
      }
    }
    return tracksOnCanvas;
  }

  private updateInteractions(
    timelineRect: Rect2D,
    timescale: TimeScale,
    size: Size2D,
    renderedTracks: ReadonlyArray<TrackView>,
  ) {
    const trace = this.trace;
    const areaSelection =
      trace.selection.selection.kind === 'area' && trace.selection.selection;

    ensureExists(this.interactions).update([
      shiftDragPanInteraction(trace, timelineRect, timescale),
      areaSelection !== false && {
        id: 'start-edit',
        area: new Rect2D({
          left: timescale.timeToPx(areaSelection.start) - 5,
          right: timescale.timeToPx(areaSelection.start) + 5,
          top: 0,
          bottom: size.height,
        }),
        cursor: 'col-resize',
        drag: {
          cursorWhileDragging: 'col-resize',
          onDrag: (e) => {
            if (!this.handleDrag) {
              this.handleDrag = new InProgressHandleDrag(
                new HighPrecisionTime(areaSelection.end),
              );
            }

            this.currentSnapPoint = undefined;
            const currentTime = this.trySnapToTrack(
              timescale.pxToHpTime(e.dragCurrent.x),
              e.dragCurrent.y,
              e.altKey,
              timescale,
              renderedTracks,
            );

            this.handleDrag.currentTime = currentTime.clamp(
              trace.traceInfo.start,
              trace.traceInfo.end,
            );

            trace.timeline.selectedSpan = this.handleDrag
              .timeSpan()
              .toTimeSpan();
            this.trace.raf.scheduleCanvasRedraw();
          },
          onDragEnd: (e) => {
            this.currentSnapPoint = undefined;
            const newStartTime = this.trySnapToTrack(
              timescale.pxToHpTime(e.dragCurrent.x),
              e.dragCurrent.y,
              e.altKey,
              timescale,
              renderedTracks,
            );

            const newAreaSelection = new TimeSpan(
              Time.min(newStartTime.toTime('ceil'), areaSelection.end),
              Time.max(newStartTime.toTime('ceil'), areaSelection.end),
            ).clamp(trace.traceInfo.start, trace.traceInfo.end);

            trace.selection.selectArea({
              ...areaSelection,
              start: newAreaSelection.start,
              end: newAreaSelection.end,
            });
            trace.timeline.selectedSpan = undefined;
            this.handleDrag = undefined;
            this.currentSnapPoint = undefined;
          },
        },
      },
      areaSelection !== false && {
        id: 'end-edit',
        area: new Rect2D({
          left: timescale.timeToPx(areaSelection.end) - 5,
          right: timescale.timeToPx(areaSelection.end) + 5,
          top: 0,
          bottom: size.height,
        }),
        cursor: 'col-resize',
        drag: {
          cursorWhileDragging: 'col-resize',
          onDrag: (e) => {
            if (!this.handleDrag) {
              this.handleDrag = new InProgressHandleDrag(
                new HighPrecisionTime(areaSelection.start),
              );
            }

            this.currentSnapPoint = undefined;
            const currentTime = this.trySnapToTrack(
              timescale.pxToHpTime(e.dragCurrent.x),
              e.dragCurrent.y,
              e.altKey,
              timescale,
              renderedTracks,
            );

            this.handleDrag.currentTime = currentTime.clamp(
              trace.traceInfo.start,
              trace.traceInfo.end,
            );
            trace.timeline.selectedSpan = this.handleDrag
              .timeSpan()
              .toTimeSpan();
            this.trace.raf.scheduleCanvasRedraw();
          },
          onDragEnd: (e) => {
            this.currentSnapPoint = undefined;
            const newEndTime = this.trySnapToTrack(
              timescale.pxToHpTime(e.dragCurrent.x),
              e.dragCurrent.y,
              e.altKey,
              timescale,
              renderedTracks,
            );

            const newAreaSelection = new TimeSpan(
              Time.min(newEndTime.toTime('ceil'), areaSelection.start),
              Time.max(newEndTime.toTime('ceil'), areaSelection.start),
            ).clamp(trace.traceInfo.start, trace.traceInfo.end);
            trace.selection.selectArea({
              ...areaSelection,
              end: newAreaSelection.end,
              start: newAreaSelection.start,
            });
            trace.timeline.selectedSpan = undefined;
            this.handleDrag = undefined;
            this.currentSnapPoint = undefined;
          },
        },
      },
      {
        id: 'area-selection',
        area: timelineRect,
        onClick: () => {
          // If a track hasn't intercepted the click, treat this as a
          // deselection event.
          trace.selection.clearSelection();
        },
        drag: {
          minDistance: 1,
          cursorWhileDragging: 'crosshair',
          onDrag: (e) => {
            if (!this.areaDrag) {
              this.areaDrag = new InProgressAreaSelection(
                timescale.pxToHpTime(e.dragStart.x),
                e.dragStart.y,
              );
            }

            this.currentSnapPoint = undefined;
            const currentTime = this.trySnapToTrack(
              timescale.pxToHpTime(e.dragCurrent.x),
              e.dragCurrent.y,
              e.altKey,
              timescale,
              renderedTracks,
            );

            this.areaDrag.currentTime = currentTime;
            this.areaDrag.currentY = e.dragCurrent.y;

            this.trace.raf.scheduleCanvasRedraw();
            trace.timeline.selectedSpan = this.areaDrag
              .timeSpan()
              .toTimeSpan()
              .clamp(trace.traceInfo.start, trace.traceInfo.end);
          },
          onDragEnd: (e) => {
            if (!this.areaDrag) {
              this.areaDrag = new InProgressAreaSelection(
                timescale.pxToHpTime(e.dragStart.x),
                e.dragStart.y,
              );
            }

            this.currentSnapPoint = undefined;
            const currentTime = this.trySnapToTrack(
              timescale.pxToHpTime(e.dragCurrent.x),
              e.dragCurrent.y,
              e.altKey,
              timescale,
              renderedTracks,
            );

            this.areaDrag.currentTime = currentTime;
            this.areaDrag.currentY = e.dragCurrent.y;

            // Find the list of tracks that intersect this selection
            const trackUris = findTracksInRect(
              renderedTracks,
              this.areaDrag.rect(timescale),
              true,
            )
              .map((t) => t.uri)
              .filter((uri) => uri !== undefined);

            const timeSpan = this.areaDrag
              .timeSpan()
              .toTimeSpan()
              .clamp(trace.traceInfo.start, trace.traceInfo.end);

            trace.selection.selectArea({
              start: timeSpan.start,
              end: timeSpan.end,
              trackUris,
            });

            trace.timeline.selectedSpan = undefined;
            this.areaDrag = undefined;
            this.currentSnapPoint = undefined;
          },
        },
      },
      wheelNavigationInteraction(trace, timelineRect, timescale),
    ]);
  }

  private trySnapToTrack(
    targetTime: HighPrecisionTime,
    y: number,
    altKeyPressed: boolean,
    timescale: TimeScale,
    renderedTracks: ReadonlyArray<TrackView>,
  ): HighPrecisionTime {
    if (!this.snapEnabled || altKeyPressed) {
      return targetTime;
    }

    const trackView = findTrackAtY(renderedTracks, y);
    if (!trackView?.renderer?.track.getSnapPoint) {
      return targetTime;
    }

    const snapPoint = trackView.renderer.track.getSnapPoint(
      targetTime.toTime(),
      SNAP_THRESHOLD_PX,
      timescale,
    );

    if (snapPoint) {
      this.currentSnapPoint = snapPoint;
      return new HighPrecisionTime(snapPoint.time);
    }

    return targetTime;
  }

  private updatePerfStats(
    renderTime: number,
    totalTracks: number,
    tracksOnCanvas: number,
  ) {
    if (!this.perfStatsEnabled) return;
    this.perfStats.renderStats.addValue(renderTime);
    this.perfStats.totalTracks = totalTracks;
    this.perfStats.tracksOnCanvas = tracksOnCanvas;
  }

  private drawAreaSelection(
    ctx: CanvasRenderingContext2D,
    timescale: TimeScale,
    size: Size2D,
  ) {
    if (this.areaDrag) {
      const rect = this.areaDrag.rect(timescale);
      const snapPx = this.currentSnapPoint
        ? timescale.timeToPx(this.currentSnapPoint.time)
        : undefined;

      ctx.strokeStyle = COLOR_ACCENT;
      ctx.lineWidth = 1;
      ctx.beginPath();

      // Always draw top and bottom
      ctx.moveTo(rect.x, rect.y);
      ctx.lineTo(rect.x + rect.width, rect.y);
      ctx.moveTo(rect.x, rect.y + rect.height);
      ctx.lineTo(rect.x + rect.width, rect.y + rect.height);

      // Draw left edge if not snapped
      if (snapPx === undefined || Math.abs(snapPx - rect.x) > 1) {
        ctx.moveTo(rect.x, rect.y);
        ctx.lineTo(rect.x, rect.y + rect.height);
      }

      // Draw right edge if not snapped
      if (
        snapPx === undefined ||
        Math.abs(snapPx - (rect.x + rect.width)) > 1
      ) {
        ctx.moveTo(rect.x + rect.width, rect.y);
        ctx.lineTo(rect.x + rect.width, rect.y + rect.height);
      }

      ctx.stroke();

      // Draw full-height dashed line if snapped
      if (snapPx !== undefined) {
        ctx.setLineDash([4, 4]);
        ctx.beginPath();
        ctx.moveTo(snapPx, 0);
        ctx.lineTo(snapPx, size.height);
        ctx.stroke();
        ctx.setLineDash([]);
      }
    }

    if (this.handleDrag) {
      const rect = this.handleDrag.hBounds(timescale);
      const snapPx = this.currentSnapPoint
        ? timescale.timeToPx(this.currentSnapPoint.time)
        : undefined;

      ctx.strokeStyle = COLOR_ACCENT;
      ctx.lineWidth = 1;

      // Draw left boundary
      const leftSnapped =
        snapPx !== undefined && Math.abs(snapPx - rect.left) < 1;
      if (leftSnapped) {
        ctx.setLineDash([4, 4]);
      }
      ctx.beginPath();
      ctx.moveTo(rect.left, 0);
      ctx.lineTo(rect.left, size.height);
      ctx.stroke();
      ctx.setLineDash([]);

      // Draw right boundary
      const rightSnapped =
        snapPx !== undefined && Math.abs(snapPx - rect.right) < 1;
      if (rightSnapped) {
        ctx.setLineDash([4, 4]);
      }
      ctx.beginPath();
      ctx.moveTo(rect.right, 0);
      ctx.lineTo(rect.right, size.height);
      ctx.stroke();
      ctx.setLineDash([]);
    }

    const selection = this.trace.selection.selection;
    if (selection.kind === 'area') {
      const startPx = timescale.timeToPx(selection.start);
      const endPx = timescale.timeToPx(selection.end);

      ctx.strokeStyle = COLOR_ACCENT;
      ctx.lineWidth = 2;

      ctx.beginPath();
      ctx.moveTo(startPx, 0);
      ctx.lineTo(startPx, size.height);
      ctx.stroke();
      ctx.closePath();

      ctx.beginPath();
      ctx.moveTo(endPx, 0);
      ctx.lineTo(endPx, size.height);
      ctx.stroke();
      ctx.closePath();
    }
  }

  private drawHoveredCursorVertical(
    ctx: CanvasRenderingContext2D,
    timescale: TimeScale,
    size: Size2D,
  ) {
    if (this.trace.timeline.hoverCursorTimestamp !== undefined) {
      drawVerticalLineAtTime(
        ctx,
        timescale,
        this.trace.timeline.hoverCursorTimestamp,
        size.height,
        `#344596`,
      );
    }
  }

  private drawHoveredNoteVertical(
    ctx: CanvasRenderingContext2D,
    timescale: TimeScale,
    size: Size2D,
  ) {
    if (this.trace.timeline.hoveredNoteTimestamp !== undefined) {
      drawVerticalLineAtTime(
        ctx,
        timescale,
        this.trace.timeline.hoveredNoteTimestamp,
        size.height,
        `#aaa`,
      );
    }
  }

  private drawNoteVerticals(
    ctx: CanvasRenderingContext2D,
    timescale: TimeScale,
    size: Size2D,
  ) {
    // All marked areas should have semi-transparent vertical lines
    // marking the start and end.
    for (const note of this.trace.notes.notes.values()) {
      if (note.noteType === 'SPAN') {
        const transparentNoteColor =
          'rgba(' + hex.rgb(note.color.substr(1)).toString() + ', 0.65)';
        drawVerticalLineAtTime(
          ctx,
          timescale,
          note.start,
          size.height,
          transparentNoteColor,
          1,
        );
        drawVerticalLineAtTime(
          ctx,
          timescale,
          note.end,
          size.height,
          transparentNoteColor,
          1,
        );
      } else if (note.noteType === 'DEFAULT') {
        drawVerticalLineAtTime(
          ctx,
          timescale,
          note.timestamp,
          size.height,
          note.color,
        );
      }
    }
  }
}

/**
 * Helper function to find a single track at a given Y coordinate.
 *
 * @param renderedTracks - The list of tracks and their positions.
 * @param y - The Y coordinate to check.
 * @returns - The track at the given Y coordinate, or undefined if none found.
 */
function findTrackAtY(
  renderedTracks: ReadonlyArray<TrackView>,
  y: number,
): TrackView | undefined {
  for (const trackView of renderedTracks) {
    const {verticalBounds} = trackView;
    if (y >= verticalBounds.top && y < verticalBounds.bottom) {
      return trackView;
    }
  }
  return undefined;
}

/**
 * Returns a list of track nodes that are contained within a given set of
 * vertical bounds.
 *
 * @param renderedTracks - The list of tracks and their positions.
 * @param bounds - The bounds in which to check.
 * @returns - A list of tracks.
 */
function findTracksInRect(
  renderedTracks: ReadonlyArray<TrackView>,
  bounds: VerticalBounds,
  recurseCollapsedSummaryTracks = false,
): TrackNode[] {
  const tracks: TrackNode[] = [];
  for (const {node, verticalBounds} of renderedTracks) {
    const trackRect = new Rect2D({...verticalBounds, left: 0, right: 1});
    if (trackRect.overlaps({...bounds, left: 0, right: 1})) {
      // Recurse all child tracks if group node is collapsed and is a summary
      if (recurseCollapsedSummaryTracks && node.isSummary && node.collapsed) {
        for (const childTrack of node.flatTracks) {
          tracks.push(childTrack);
        }
      } else {
        tracks.push(node);
      }
    }
  }
  return tracks;
}

// Stores an in-progress area selection.
class InProgressAreaSelection {
  currentTime: HighPrecisionTime;
  currentY: number;

  constructor(
    readonly startTime: HighPrecisionTime,
    readonly startY: number,
  ) {
    this.currentTime = startTime;
    this.currentY = startY;
  }

  update(e: DragEvent, timescale: TimeScale) {
    this.currentTime = timescale.pxToHpTime(e.dragCurrent.x);
    this.currentY = e.dragCurrent.y;
  }

  timeSpan() {
    return HighPrecisionTimeSpan.fromHpTimes(this.startTime, this.currentTime);
  }

  rect(timescale: TimeScale) {
    const horizontal = timescale.hpTimeSpanToPxSpan(this.timeSpan());
    return Rect2D.fromPoints(
      {
        x: horizontal.left,
        y: this.startY,
      },
      {
        x: horizontal.right,
        y: this.currentY,
      },
    );
  }
}

// Stores an in-progress handle drag.
class InProgressHandleDrag {
  currentTime: HighPrecisionTime;

  constructor(readonly startTime: HighPrecisionTime) {
    this.currentTime = startTime;
  }

  timeSpan() {
    return HighPrecisionTimeSpan.fromHpTimes(this.startTime, this.currentTime);
  }

  hBounds(timescale: TimeScale): HorizontalBounds {
    const horizontal = timescale.hpTimeSpanToPxSpan(this.timeSpan());
    return new Rect2D({
      ...horizontal,
      top: 0,
      bottom: 0,
    });
  }
}
