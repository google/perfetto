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
 * Pure, self-contained timeline component combining:
 * - TimelineHeader (axis, selection bar, notes bar with toolbar slot, tickmarks)
 * - Optional pinned TrackTree with vertical resize handle
 * - Main scrolling TrackTree
 * - Horizontal track-shell-width resize handle
 * - Shared pan/zoom, area selection, handle resizing, snapping, gridlines,
 *   notes, and hover vertical lines
 */

import './timeline.scss';
import m from 'mithril';
import {ensureExists} from '../../../base/assert';
import {classNames} from '../../../base/classnames';
import {DisposableStack} from '../../../base/disposable_stack';
import {findRef, toHTMLElement} from '../../../base/dom_utils';
import {
  type Bounds2D,
  type HorizontalBounds,
  type Point2D,
  Rect2D,
  type Size2D,
  Transform1D,
  type VerticalBounds,
} from '../../../base/geom';
import {HighPrecisionTime} from '../../../base/high_precision_time';
import {HighPrecisionTimeSpan} from '../../../base/high_precision_time_span';
import {OWNER_ATTRIBUTE} from '../../../base/owner_attribute';
import type {Renderer} from '../../../base/renderer';
import {type duration, Time, type time, TimeSpan} from '../../../base/time';
import {TimeScale} from '../../../base/time_scale';
import {drawVerticalLineAtTime} from '../../../base/vertical_line_helper';
import {
  type Zone,
  ZonedInteractionHandler,
} from '../../../base/zoned_interaction_handler';
import {ResizeHandle} from '../../../widgets/resize_handle';
import type {VirtualOverlayCanvasApi} from '../../../widgets/virtual_overlay_canvas';
import {generateTicks, getMaxMajorTicks, TickType} from '../gridline_helper';
import {
  createShiftDragPanZone,
  createWheelNavigationZone,
  defaultFormatDuration,
  defaultFormatHoverTimestamp,
  defaultFormatTickTimestamp,
  readTimelineTheme,
  TimelineHeader,
  type TimelineHeaderHighlight,
  type TimelineNote,
  type TimelineTheme,
} from './timeline_header';
import {
  DEFAULT_TRACK_SHELL_WIDTH_PX,
  type TrackTreeCanvasDrawContext,
  type TrackTreeItem,
  type TrackTreeLayoutItem,
  type TrackTreeMovePosition,
  type TrackTreeOverlayDrawContext,
  TrackTree,
  type TrackTreeVirtualization,
} from './track_tree';

export type {
  TimelineHeaderHighlight,
  TimelineNote,
  TimelineTheme,
  TrackTreeVirtualization,
};

const DEFAULT_MIN_SHELL_WIDTH_PX = 100;
const DEFAULT_MAX_SHELL_WIDTH_PX = 1000;
const SNAP_THRESHOLD_PX = 15;
const PINNED_CONTAINER_REF = 'pinned-track-container';
const MAIN_CONTAINER_REF = 'main-track-container';
const PINNED_PANE_REF = 'pinned-track-pane';

const cssColorCache = new Map<string, number>();

function cssColorToRgba(cssColor: string): number {
  const cached = cssColorCache.get(cssColor);
  if (cached !== undefined) return cached;

  const canvas = document.createElement('canvas');
  canvas.width = 1;
  canvas.height = 1;
  const ctx = canvas.getContext('2d')!;
  ctx.fillStyle = cssColor;
  ctx.fillRect(0, 0, 1, 1);
  const [r, g, b, a] = ctx.getImageData(0, 0, 1, 1).data;
  const packed = ((r! << 24) | (g! << 16) | (b! << 8) | a!) >>> 0;

  cssColorCache.set(cssColor, packed);
  return packed;
}

export type TimelinePane = 'pinned' | 'main';

export interface TimelineAreaSelection {
  readonly start: time;
  readonly end: time;
}

export interface TimelineSnapPoint {
  readonly time: time;
}

export interface TimelineApi {
  readonly redrawCanvas: () => void;
}

export interface TimelineTrackRenderContext extends TrackTreeCanvasDrawContext {
  readonly pane: TimelinePane;
  readonly visibleWindow: HighPrecisionTimeSpan;
  readonly timescale: TimeScale;
}

export interface TimelineOverlayRenderContext extends TrackTreeOverlayDrawContext {
  readonly pane: TimelinePane;
  readonly visibleWindow: HighPrecisionTimeSpan;
  readonly timescale: TimeScale;
}

export interface TimelineAreaSelectEvent {
  readonly start: time;
  readonly end: time;
  readonly pane: TimelinePane | 'header';
  readonly trackIds: ReadonlyArray<string>;
  readonly tracks: ReadonlyArray<TrackTreeLayoutItem>;
}

export interface TimelineAttrs {
  readonly className?: string;
  readonly headerClassName?: string;
  readonly pinnedClassName?: string;
  readonly scrollingClassName?: string;

  // Total time bounds used for clamping area selections and drag handles.
  readonly bounds: TimeSpan;

  // Getter returning the current visible window so canvas-only pan/zoom frames
  // can redraw without forcing a full Mithril view() pass.
  readonly getVisibleWindow: () => HighPrecisionTimeSpan;

  // Origin timestamp for aligning axis & gridline ticks. Defaults to
  // `bounds.start`.
  readonly timeAxisOrigin?: time;

  // Optional formatted start/duration labels rendered in the header's left
  // shell area.
  readonly startLabel?: string;
  readonly durationLabel?: string;

  // Optional timestamp/duration formatters (default to timecode).
  readonly formatTickTimestamp?: (
    t: time,
  ) => string | readonly [string, string];
  readonly formatHoverTimestamp?: (t: time) => string;
  readonly formatDuration?: (d: duration) => string;

  // Optional canvas color/font theme. When omitted, read from CSS variables.
  readonly theme?: TimelineTheme;

  // Tracks for the main scrolling pane and optional pinned pane.
  readonly tracks: ReadonlyArray<TrackTreeItem>;
  readonly pinnedTracks?: ReadonlyArray<TrackTreeItem>;

  // Optional toolbar rendered in the left shell of the notes header strip.
  readonly toolbar?: m.Children;

  // Content shown when `tracks` is empty (or contains only empty headless
  // wrappers).
  readonly emptyState?: m.Children;

  // Track shell width in CSS pixels. If `onShellWidthChange` is omitted,
  // dragging the vertical resize handle updates width internally.
  readonly shellWidthPx?: number;
  readonly minShellWidthPx?: number;
  readonly maxShellWidthPx?: number;
  readonly onShellWidthChange?: (widthPx: number) => void;
  readonly resizeHandleOwner?: string;

  // TrackTree options.
  readonly minTrackHeightPx?: number;
  readonly reorderable?: boolean;
  readonly reorderablePinned?: boolean;
  readonly scrollToNewPinnedTracks?: boolean;
  readonly showHeadless?: boolean;
  readonly virtualization?: TrackTreeVirtualization;
  readonly enableWebGL?: boolean;
  readonly disableCanvasRedrawOnMithrilUpdates?: boolean;

  // Canvas-hot getters (read during canvas draw, avoiding stale closures).
  readonly getAreaSelection?: () => TimelineAreaSelection | undefined;
  readonly getHeaderHighlight?: () => TimelineHeaderHighlight | undefined;
  readonly getSelectedSpan?: () => TimelineAreaSelection | undefined;
  readonly onSelectedSpanChange?: (span: TimeSpan | undefined) => void;
  readonly getHoverCursorTimestamp?: () => time | undefined;
  readonly getHoveredNoteTimestamp?: () => time | undefined;
  readonly onHoveredNoteTimestampChange?: (ts: time | undefined) => void;
  readonly getNotes?: () => Iterable<TimelineNote>;
  readonly getSelectedNoteId?: () => string | undefined;

  // Interactions & callbacks.
  readonly onSelectNote?: (id: string) => void;
  readonly onAddNote?: (timestamp: time) => void;
  readonly onPan?: (delta: number) => void;
  readonly onZoom?: (ratio: number, centerPoint: number) => void;
  readonly onSelectArea?: (event: TimelineAreaSelectEvent) => void;
  readonly onResizeArea?: (start: time, end: time) => void;
  readonly onClearSelection?: () => void;
  readonly getSnapPoint?: (
    pane: TimelinePane,
    track: TrackTreeItem,
    targetTime: time,
    thresholdPx: number,
    timescale: TimeScale,
  ) => TimelineSnapPoint | undefined;
  readonly snapEnabled?: boolean;

  // Lifecycle & rendering hooks.
  readonly onMount?: (api: TimelineApi) => Disposable | void;
  readonly onScheduleCanvasRedraw?: () => void;
  readonly onTimelineBoundsChange?: (rect: Rect2D) => void;
  readonly onRenderTickmarks?: (
    ctx: CanvasRenderingContext2D,
    size: Size2D,
  ) => void;
  readonly onBeforeRenderTracks?: (ctx: TimelineOverlayRenderContext) => void;
  readonly onRenderTrack?: (ctx: TimelineTrackRenderContext) => void;
  readonly onRenderOverlay?: (ctx: TimelineOverlayRenderContext) => void;

  // Tree-level track callbacks.
  readonly onCollapsedChanged?: (
    pane: TimelinePane,
    track: TrackTreeItem,
    collapsed: boolean,
    shiftKey: boolean,
  ) => void;
  readonly onMove?: (
    pane: TimelinePane,
    draggedTrackId: string,
    targetTrack: TrackTreeItem,
    position: TrackTreeMovePosition,
  ) => void;
  readonly onContentMouseMove?: (
    pane: TimelinePane,
    track: TrackTreeItem,
    pos: Point2D,
    contentBounds: Bounds2D,
    timescale: TimeScale,
  ) => void;
  readonly onContentMouseOut?: (
    pane: TimelinePane,
    track: TrackTreeItem,
  ) => void;
  readonly onContentClick?: (
    pane: TimelinePane,
    track: TrackTreeItem,
    pos: Point2D,
    contentBounds: Bounds2D,
    timescale: TimeScale,
  ) => boolean;
  readonly onContentDoubleClick?: (
    pane: TimelinePane,
    track: TrackTreeItem,
    pos: Point2D,
    contentBounds: Bounds2D,
    timescale: TimeScale,
  ) => boolean;
}

interface PaneFrameState {
  readonly visibleWindow: HighPrecisionTimeSpan;
  readonly timescale: TimeScale;
  readonly theme: TimelineTheme;
}

const EMPTY_NOTES: ReadonlyArray<TimelineNote> = [];

function syncInteractionHandler(
  dom: Element,
  ref: string,
  current: ZonedInteractionHandler | undefined,
): ZonedInteractionHandler | undefined {
  const target = findRef(dom, ref) ?? undefined;
  if (target === current?.target) return current;
  current?.[Symbol.dispose]();
  if (!target) return undefined;
  return new ZonedInteractionHandler(toHTMLElement(target));
}

function findTrackAtY(
  tracks: ReadonlyArray<TrackTreeLayoutItem>,
  y: number,
): TrackTreeLayoutItem | undefined {
  for (const item of tracks) {
    if (y >= item.verticalBounds.top && y < item.verticalBounds.bottom) {
      return item;
    }
  }
  return undefined;
}

function findTracksInRect(
  tracks: ReadonlyArray<TrackTreeLayoutItem>,
  bounds: VerticalBounds,
): TrackTreeLayoutItem[] {
  const result: TrackTreeLayoutItem[] = [];
  for (const item of tracks) {
    const trackRect = new Rect2D({...item.verticalBounds, left: 0, right: 1});
    if (trackRect.overlaps({...bounds, left: 0, right: 1})) {
      result.push(item);
    }
  }
  return result;
}

class InProgressAreaSelection {
  currentTime: HighPrecisionTime;
  currentY: number;

  constructor(
    readonly pane: TimelinePane,
    readonly startTime: HighPrecisionTime,
    readonly startY: number,
  ) {
    this.currentTime = startTime;
    this.currentY = startY;
  }

  timeSpan() {
    return HighPrecisionTimeSpan.fromHpTimes(this.startTime, this.currentTime);
  }

  rect(timescale: TimeScale) {
    const horizontal = timescale.hpTimeSpanToPxSpan(this.timeSpan());
    return Rect2D.fromPoints(
      {x: horizontal.left, y: this.startY},
      {x: horizontal.right, y: this.currentY},
    );
  }
}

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
    return new Rect2D({...horizontal, top: 0, bottom: 0});
  }
}

export class Timeline implements m.ClassComponent<TimelineAttrs> {
  private readonly trash = new DisposableStack();
  private dom?: Element;
  private headerApi?: VirtualOverlayCanvasApi;
  private pinnedApi?: VirtualOverlayCanvasApi;
  private mainApi?: VirtualOverlayCanvasApi;
  private pinnedInteractions?: ZonedInteractionHandler;
  private mainInteractions?: ZonedInteractionHandler;
  private internalShellWidthPx?: number;
  private pinnedTracksHeight: number | 'auto' = 'auto';
  private areaDrag?: InProgressAreaSelection;
  private handleDrag?: InProgressHandleDrag;
  private currentSnapPoint?: TimelineSnapPoint;
  private localSelectedSpan?: TimeSpan;
  private localHoveredNoteTs?: time;
  private pinnedFrame?: PaneFrameState;
  private mainFrame?: PaneFrameState;

  view({attrs}: m.CVnode<TimelineAttrs>): m.Children {
    const {
      className,
      headerClassName,
      pinnedClassName,
      scrollingClassName,
      bounds,
      getVisibleWindow,
      timeAxisOrigin = bounds.start,
      formatTickTimestamp = defaultFormatTickTimestamp,
      formatHoverTimestamp = defaultFormatHoverTimestamp,
      formatDuration = defaultFormatDuration,
      startLabel = formatHoverTimestamp(bounds.start),
      durationLabel = formatDuration(bounds.duration),
      theme,
      tracks,
      pinnedTracks = [],
      toolbar,
      emptyState,
      minShellWidthPx = DEFAULT_MIN_SHELL_WIDTH_PX,
      maxShellWidthPx = DEFAULT_MAX_SHELL_WIDTH_PX,
      minTrackHeightPx,
      reorderable = false,
      reorderablePinned = true,
      scrollToNewPinnedTracks = true,
      showHeadless,
      virtualization,
      enableWebGL = false,
      disableCanvasRedrawOnMithrilUpdates = false,
    } = attrs;

    const shellWidthPx =
      attrs.onShellWidthChange !== undefined
        ? (attrs.shellWidthPx ?? DEFAULT_TRACK_SHELL_WIDTH_PX)
        : (this.internalShellWidthPx ??
          attrs.shellWidthPx ??
          DEFAULT_TRACK_SHELL_WIDTH_PX);

    const scheduleRedraw = () => {
      if (attrs.onScheduleCanvasRedraw) {
        attrs.onScheduleCanvasRedraw();
      } else {
        this.redrawCanvas();
      }
    };

    const setSelectedSpan = (span: TimeSpan | undefined) => {
      this.localSelectedSpan = span;
      attrs.onSelectedSpanChange?.(span);
    };

    const getSelectedSpan = () =>
      attrs.getSelectedSpan ? attrs.getSelectedSpan() : this.localSelectedSpan;

    const getHoveredNoteTs = () =>
      attrs.getHoveredNoteTimestamp
        ? attrs.getHoveredNoteTimestamp()
        : this.localHoveredNoteTs;

    const getNotes = () => attrs.getNotes?.() ?? EMPTY_NOTES;
    const getSelectedNoteId = () => attrs.getSelectedNoteId?.();
    const getHoverCursorTs = () => attrs.getHoverCursorTimestamp?.();

    const getHeaderHighlight = (): TimelineHeaderHighlight | undefined => {
      if (attrs.getHeaderHighlight) return attrs.getHeaderHighlight();
      const area = attrs.getAreaSelection?.();
      if (area) return {kind: 'span', start: area.start, end: area.end};
      const selectedNoteId = getSelectedNoteId();
      if (selectedNoteId !== undefined) {
        for (const note of getNotes()) {
          if (note.kind === 'span' && note.id === selectedNoteId) {
            return {kind: 'span', start: note.start, end: note.end};
          }
        }
      }
      return undefined;
    };

    const makeTimescale = (contentBounds: Bounds2D) =>
      new TimeScale(getVisibleWindow(), {
        left: 0,
        right: contentBounds.right - contentBounds.left,
      });

    const renderPane = (
      pane: TimelinePane,
      paneTracks: ReadonlyArray<TrackTreeItem>,
      paneReorderable: boolean,
      paneScrollToNew: boolean,
      paneClassName: string | undefined,
      containerRef: string,
      paneEmptyState: m.Children | undefined,
    ) =>
      m(TrackTree, {
        tracks: paneTracks,
        className: paneClassName,
        containerRef,
        minTrackHeightPx,
        shellWidthPx,
        reorderable: paneReorderable,
        scrollToNewTracks: paneScrollToNew,
        showHeadless,
        virtualization,
        enableWebGL,
        disableCanvasRedrawOnMithrilUpdates,
        emptyState: paneEmptyState,
        onMount: (api) => {
          if (pane === 'pinned') {
            this.pinnedApi = api;
            return {
              [Symbol.dispose]: () => {
                if (this.pinnedApi === api) this.pinnedApi = undefined;
              },
            };
          }
          this.mainApi = api;
          return {
            [Symbol.dispose]: () => {
              if (this.mainApi === api) this.mainApi = undefined;
            },
          };
        },
        onRenderBackground: (overlayCtx) => {
          const {renderer, contentRect} = overlayCtx;
          const visibleWindow = getVisibleWindow();
          const timescale = new TimeScale(visibleWindow, contentRect);
          const resolvedTheme =
            theme ??
            (this.dom
              ? readTimelineTheme(this.dom)
              : readTimelineTheme(document.documentElement));
          const frame: PaneFrameState = {
            visibleWindow,
            timescale,
            theme: resolvedTheme,
          };
          if (pane === 'pinned') {
            this.pinnedFrame = frame;
          } else {
            this.mainFrame = frame;
          }
          this.drawGridLines(
            renderer,
            timescale,
            contentRect,
            timeAxisOrigin,
            resolvedTheme.borderSecondary,
          );
          attrs.onBeforeRenderTracks?.({
            ...overlayCtx,
            pane,
            visibleWindow,
            timescale,
          });
        },
        onRenderTrack: (trackCtx) => {
          const frame = pane === 'pinned' ? this.pinnedFrame : this.mainFrame;
          if (!frame) return;
          const localTimescale = new TimeScale(frame.visibleWindow, {
            left: 0,
            right: trackCtx.size.width,
          });
          attrs.onRenderTrack?.({
            ...trackCtx,
            pane,
            visibleWindow: frame.visibleWindow,
            timescale: localTimescale,
          });
        },
        onRenderForeground: (overlayCtx) => {
          const frame = pane === 'pinned' ? this.pinnedFrame : this.mainFrame;
          if (pane === 'pinned') {
            this.pinnedFrame = undefined;
          } else {
            this.mainFrame = undefined;
          }
          if (!frame) return;

          const {ctx, size, contentRect, tracks: layoutTracks} = overlayCtx;
          const {visibleWindow, timescale, theme: resolvedTheme} = frame;

          const hoveredNoteTs = getHoveredNoteTs();
          if (hoveredNoteTs !== undefined) {
            drawVerticalLineAtTime(
              ctx,
              timescale,
              hoveredNoteTs,
              size.height,
              '#aaa',
            );
          }
          const hoverCursorTs = getHoverCursorTs();
          if (hoverCursorTs !== undefined) {
            drawVerticalLineAtTime(
              ctx,
              timescale,
              hoverCursorTs,
              size.height,
              '#344596',
            );
          }
          this.drawNoteVerticals(ctx, timescale, size, getNotes());
          this.drawAreaSelection(
            pane,
            ctx,
            timescale,
            size,
            resolvedTheme.accent,
            attrs.getAreaSelection?.(),
          );
          this.updatePaneInteractions(
            pane,
            attrs,
            contentRect,
            timescale,
            size,
            layoutTracks,
            scheduleRedraw,
            setSelectedSpan,
          );
          attrs.onRenderOverlay?.({
            ...overlayCtx,
            pane,
            visibleWindow,
            timescale,
          });
        },
        onCollapsedChanged: (track, collapsed, shiftKey) =>
          attrs.onCollapsedChanged?.(pane, track, collapsed, shiftKey),
        onMove: (draggedId, targetTrack, position) =>
          attrs.onMove?.(pane, draggedId, targetTrack, position),
        onContentMouseMove: (track, pos, contentBounds) =>
          attrs.onContentMouseMove?.(
            pane,
            track,
            pos,
            contentBounds,
            makeTimescale(contentBounds),
          ),
        onContentMouseOut: (track) => attrs.onContentMouseOut?.(pane, track),
        onContentClick: (track, pos, contentBounds) =>
          attrs.onContentClick?.(
            pane,
            track,
            pos,
            contentBounds,
            makeTimescale(contentBounds),
          ) ?? false,
        onContentDoubleClick: (track, pos, contentBounds) =>
          attrs.onContentDoubleClick?.(
            pane,
            track,
            pos,
            contentBounds,
            makeTimescale(contentBounds),
          ) ?? false,
      });

    return m(
      '.pf-timeline',
      {
        className: classNames(className),
        style: {'--track-shell-width': `${shellWidthPx}px`},
      },
      m(TimelineHeader, {
        className: headerClassName,
        shellWidthPx,
        bounds,
        getVisibleWindow,
        timeAxisOrigin,
        startLabel,
        durationLabel,
        formatTickTimestamp,
        formatHoverTimestamp,
        formatDuration,
        theme,
        toolbar,
        getSelectedSpan,
        getHeaderHighlight,
        getHoverCursorTimestamp: getHoverCursorTs,
        getNotes,
        getSelectedNoteId,
        disableCanvasRedrawOnMithrilUpdates,
        onMount: (api) => {
          this.headerApi = api;
          return {
            [Symbol.dispose]: () => {
              if (this.headerApi === api) this.headerApi = undefined;
            },
          };
        },
        onScheduleCanvasRedraw: scheduleRedraw,
        onTimelineBoundsChange: attrs.onTimelineBoundsChange,
        onPan: (delta) => {
          attrs.onPan?.(delta);
          scheduleRedraw();
        },
        onZoom: (ratio, center) => {
          attrs.onZoom?.(ratio, center);
          scheduleRedraw();
        },
        onHeaderDragSpan: (span) => {
          setSelectedSpan(span);
          scheduleRedraw();
        },
        onHeaderDragEnd: (span) => {
          attrs.onSelectArea?.({
            start: span.start,
            end: span.end,
            pane: 'header',
            trackIds: [],
            tracks: [],
          });
        },
        onHoveredNoteTimestampChange: (ts) => {
          const changed = this.localHoveredNoteTs !== ts;
          this.localHoveredNoteTs = ts;
          attrs.onHoveredNoteTimestampChange?.(ts);
          if (changed) {
            if (attrs.onScheduleCanvasRedraw) {
              attrs.onScheduleCanvasRedraw();
            } else {
              // Avoid re-entering TimelineHeader while it is drawing itself.
              this.pinnedApi?.redrawCanvas();
              this.mainApi?.redrawCanvas();
            }
          }
        },
        onSelectNote: attrs.onSelectNote,
        onAddNote: attrs.onAddNote,
        onRenderTickmarks: attrs.onRenderTickmarks,
      }),
      pinnedTracks.length > 0 && [
        m(
          '.pf-timeline__pinned',
          {
            ref: PINNED_PANE_REF,
            className: classNames(pinnedClassName),
            style:
              this.pinnedTracksHeight === 'auto'
                ? {maxHeight: '40%'}
                : {height: `${this.pinnedTracksHeight}px`},
          },
          renderPane(
            'pinned',
            pinnedTracks,
            reorderablePinned,
            scrollToNewPinnedTracks,
            undefined,
            PINNED_CONTAINER_REF,
            undefined,
          ),
        ),
        m(ResizeHandle, {
          onResize: (deltaPx: number) => {
            if (this.pinnedTracksHeight === 'auto' && this.dom) {
              const pinnedEl = findRef(this.dom, PINNED_PANE_REF);
              if (pinnedEl) {
                this.pinnedTracksHeight =
                  pinnedEl.getBoundingClientRect().height;
              }
            }
            if (typeof this.pinnedTracksHeight === 'number') {
              this.pinnedTracksHeight = Math.max(
                0,
                this.pinnedTracksHeight + deltaPx,
              );
              m.redraw();
            }
          },
          ondblclick: () => {
            this.pinnedTracksHeight = 'auto';
          },
        }),
      ],
      renderPane(
        'main',
        tracks,
        reorderable,
        false,
        classNames('pf-timeline__scrolling', scrollingClassName),
        MAIN_CONTAINER_REF,
        emptyState,
      ),
      m(ResizeHandle, {
        direction: 'horizontal',
        [OWNER_ATTRIBUTE]: attrs.resizeHandleOwner,
        style: {
          position: 'absolute',
          left: `${shellWidthPx}px`,
          top: '0',
          bottom: '0',
        },
        onResizeAbsolute: (positionPx: number) => {
          const clamped = Math.max(
            minShellWidthPx,
            Math.min(maxShellWidthPx, positionPx),
          );
          if (attrs.onShellWidthChange) {
            attrs.onShellWidthChange(clamped);
          } else {
            this.internalShellWidthPx = clamped;
            m.redraw();
          }
        },
      }),
    );
  }

  oncreate({attrs, dom}: m.VnodeDOM<TimelineAttrs>) {
    this.dom = dom;
    this.syncInteractions(dom);
    const disp = attrs.onMount?.({redrawCanvas: () => this.redrawCanvas()});
    if (disp) this.trash.use(disp);
  }

  onupdate({dom}: m.VnodeDOM<TimelineAttrs>) {
    this.dom = dom;
    this.syncInteractions(dom);
  }

  onremove() {
    this.pinnedInteractions?.[Symbol.dispose]();
    this.mainInteractions?.[Symbol.dispose]();
    this.pinnedInteractions = undefined;
    this.mainInteractions = undefined;
    this.trash.dispose();
  }

  private redrawCanvas(): void {
    this.headerApi?.redrawCanvas();
    this.pinnedApi?.redrawCanvas();
    this.mainApi?.redrawCanvas();
  }

  private syncInteractions(dom: Element): void {
    this.pinnedInteractions = syncInteractionHandler(
      dom,
      PINNED_CONTAINER_REF,
      this.pinnedInteractions,
    );
    this.mainInteractions = syncInteractionHandler(
      dom,
      MAIN_CONTAINER_REF,
      this.mainInteractions,
    );
  }

  private drawGridLines(
    renderer: Renderer,
    timescale: TimeScale,
    contentRect: Rect2D,
    origin: time,
    colorCss: string,
  ): void {
    if (contentRect.width <= 0 || timescale.timeSpan.duration <= 0n) return;

    const maxMajorTicks = getMaxMajorTicks(contentRect.width);
    const tickPositions: number[] = [];
    for (const {type, time} of generateTicks(
      timescale.timeSpan.toTimeSpan(),
      maxMajorTicks,
      origin,
    )) {
      if (type === TickType.MAJOR) {
        tickPositions.push(Math.floor(timescale.timeToPx(time)));
      }
    }
    if (tickPositions.length === 0) return;

    const count = tickPositions.length;
    const starts = new Float32Array(count);
    const ends = new Float32Array(count);
    const colors = new Uint32Array(count);
    const patterns = new Uint8Array(count);
    const depths = new Uint16Array(count);
    const gridColor = cssColorToRgba(colorCss);

    for (let i = 0; i < count; i++) {
      starts[i] = tickPositions[i]!;
      ends[i] = tickPositions[i]! + 1;
      colors[i] = gridColor;
      patterns[i] = 0;
      depths[i] = 0;
    }

    renderer.drawSlices(
      {starts, ends, depths, colors, patterns, count},
      {rowHeight: contentRect.height},
      Transform1D.Identity,
    );
  }

  private drawNoteVerticals(
    ctx: CanvasRenderingContext2D,
    timescale: TimeScale,
    size: Size2D,
    notes: Iterable<TimelineNote>,
  ): void {
    for (const note of notes) {
      if (note.kind === 'span') {
        ctx.save();
        ctx.globalAlpha = 0.65;
        drawVerticalLineAtTime(
          ctx,
          timescale,
          note.start,
          size.height,
          note.color,
          1,
        );
        drawVerticalLineAtTime(
          ctx,
          timescale,
          note.end,
          size.height,
          note.color,
          1,
        );
        ctx.restore();
      } else {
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

  private drawAreaSelection(
    pane: TimelinePane,
    ctx: CanvasRenderingContext2D,
    timescale: TimeScale,
    size: Size2D,
    accentColor: string,
    areaSelection: TimelineAreaSelection | undefined,
  ): void {
    if (this.areaDrag && this.areaDrag.pane === pane) {
      const rect = this.areaDrag.rect(timescale);
      const snapPx = this.currentSnapPoint
        ? timescale.timeToPx(this.currentSnapPoint.time)
        : undefined;

      ctx.strokeStyle = accentColor;
      ctx.lineWidth = 1;
      ctx.beginPath();
      ctx.moveTo(rect.x, rect.y);
      ctx.lineTo(rect.x + rect.width, rect.y);
      ctx.moveTo(rect.x, rect.y + rect.height);
      ctx.lineTo(rect.x + rect.width, rect.y + rect.height);

      if (snapPx === undefined || Math.abs(snapPx - rect.x) > 1) {
        ctx.moveTo(rect.x, rect.y);
        ctx.lineTo(rect.x, rect.y + rect.height);
      }
      if (
        snapPx === undefined ||
        Math.abs(snapPx - (rect.x + rect.width)) > 1
      ) {
        ctx.moveTo(rect.x + rect.width, rect.y);
        ctx.lineTo(rect.x + rect.width, rect.y + rect.height);
      }
      ctx.stroke();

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

      ctx.strokeStyle = accentColor;
      ctx.lineWidth = 1;

      if (snapPx !== undefined && Math.abs(snapPx - rect.left) < 1) {
        ctx.setLineDash([4, 4]);
      }
      ctx.beginPath();
      ctx.moveTo(rect.left, 0);
      ctx.lineTo(rect.left, size.height);
      ctx.stroke();
      ctx.setLineDash([]);

      if (snapPx !== undefined && Math.abs(snapPx - rect.right) < 1) {
        ctx.setLineDash([4, 4]);
      }
      ctx.beginPath();
      ctx.moveTo(rect.right, 0);
      ctx.lineTo(rect.right, size.height);
      ctx.stroke();
      ctx.setLineDash([]);
    }

    if (areaSelection) {
      const startPx = timescale.timeToPx(areaSelection.start);
      const endPx = timescale.timeToPx(areaSelection.end);
      ctx.strokeStyle = accentColor;
      ctx.lineWidth = 2;
      ctx.beginPath();
      ctx.moveTo(startPx, 0);
      ctx.lineTo(startPx, size.height);
      ctx.moveTo(endPx, 0);
      ctx.lineTo(endPx, size.height);
      ctx.stroke();
    }
  }

  private trySnapToTrack(
    pane: TimelinePane,
    attrs: TimelineAttrs,
    targetTime: HighPrecisionTime,
    y: number,
    altKeyPressed: boolean,
    timescale: TimeScale,
    layoutTracks: ReadonlyArray<TrackTreeLayoutItem>,
  ): HighPrecisionTime {
    if (attrs.snapEnabled === false || altKeyPressed || !attrs.getSnapPoint) {
      return targetTime;
    }
    const found = findTrackAtY(layoutTracks, y);
    if (!found) return targetTime;

    const snapPoint = attrs.getSnapPoint(
      pane,
      found.track,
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

  private updatePaneInteractions(
    pane: TimelinePane,
    attrs: TimelineAttrs,
    timelineRect: Rect2D,
    timescale: TimeScale,
    size: Size2D,
    layoutTracks: ReadonlyArray<TrackTreeLayoutItem>,
    scheduleRedraw: () => void,
    setSelectedSpan: (span: TimeSpan | undefined) => void,
  ): void {
    const handler =
      pane === 'pinned' ? this.pinnedInteractions : this.mainInteractions;
    if (!handler) return;

    const {bounds} = attrs;
    const areaSelection = attrs.getAreaSelection?.();
    const onPan = (delta: number) => {
      attrs.onPan?.(delta);
      scheduleRedraw();
    };
    const onZoom = (ratio: number, center: number) => {
      attrs.onZoom?.(ratio, center);
      scheduleRedraw();
    };

    const makeHandleZone = (
      id: string,
      anchorTime: time,
      handleTime: time,
    ): Zone => ({
      id,
      area: new Rect2D({
        left: timescale.timeToPx(handleTime) - 5,
        right: timescale.timeToPx(handleTime) + 5,
        top: 0,
        bottom: size.height,
      }),
      cursor: 'col-resize',
      drag: {
        cursorWhileDragging: 'col-resize',
        onDrag: (e: {dragCurrent: Point2D; altKey: boolean}) => {
          if (!this.handleDrag) {
            this.handleDrag = new InProgressHandleDrag(
              new HighPrecisionTime(anchorTime),
            );
          }
          this.currentSnapPoint = undefined;
          const currentTime = this.trySnapToTrack(
            pane,
            attrs,
            timescale.pxToHpTime(e.dragCurrent.x),
            e.dragCurrent.y,
            e.altKey,
            timescale,
            layoutTracks,
          );
          this.handleDrag.currentTime = currentTime.clamp(
            bounds.start,
            bounds.end,
          );
          setSelectedSpan(this.handleDrag.timeSpan().toTimeSpan());
          scheduleRedraw();
        },
        onDragEnd: (e: {dragCurrent: Point2D; altKey: boolean}) => {
          this.currentSnapPoint = undefined;
          const nextTime = this.trySnapToTrack(
            pane,
            attrs,
            timescale.pxToHpTime(e.dragCurrent.x),
            e.dragCurrent.y,
            e.altKey,
            timescale,
            layoutTracks,
          );
          const span = new TimeSpan(
            Time.min(nextTime.toTime('ceil'), anchorTime),
            Time.max(nextTime.toTime('ceil'), anchorTime),
          ).clamp(bounds.start, bounds.end);
          attrs.onResizeArea?.(span.start, span.end);
          setSelectedSpan(undefined);
          this.handleDrag = undefined;
          scheduleRedraw();
        },
      },
    });

    ensureExists(handler).update([
      createShiftDragPanZone(timelineRect, timescale, onPan),
      areaSelection !== undefined &&
        makeHandleZone('start-edit', areaSelection.end, areaSelection.start),
      areaSelection !== undefined &&
        makeHandleZone('end-edit', areaSelection.start, areaSelection.end),
      {
        id: 'area-selection',
        area: timelineRect,
        onClick: () => {
          attrs.onClearSelection?.();
          scheduleRedraw();
        },
        drag: {
          minDistance: 1,
          cursorWhileDragging: 'crosshair',
          onDrag: (e) => {
            if (!this.areaDrag) {
              this.areaDrag = new InProgressAreaSelection(
                pane,
                timescale.pxToHpTime(e.dragStart.x),
                e.dragStart.y,
              );
            }
            this.currentSnapPoint = undefined;
            this.areaDrag.currentTime = this.trySnapToTrack(
              pane,
              attrs,
              timescale.pxToHpTime(e.dragCurrent.x),
              e.dragCurrent.y,
              e.altKey,
              timescale,
              layoutTracks,
            );
            this.areaDrag.currentY = e.dragCurrent.y;
            setSelectedSpan(
              this.areaDrag
                .timeSpan()
                .toTimeSpan()
                .clamp(bounds.start, bounds.end),
            );
            scheduleRedraw();
          },
          onDragEnd: (e) => {
            if (!this.areaDrag) {
              this.areaDrag = new InProgressAreaSelection(
                pane,
                timescale.pxToHpTime(e.dragStart.x),
                e.dragStart.y,
              );
            }
            this.currentSnapPoint = undefined;
            this.areaDrag.currentTime = this.trySnapToTrack(
              pane,
              attrs,
              timescale.pxToHpTime(e.dragCurrent.x),
              e.dragCurrent.y,
              e.altKey,
              timescale,
              layoutTracks,
            );
            this.areaDrag.currentY = e.dragCurrent.y;

            const hitTracks = findTracksInRect(
              layoutTracks,
              this.areaDrag.rect(timescale),
            );
            const span = this.areaDrag
              .timeSpan()
              .toTimeSpan()
              .clamp(bounds.start, bounds.end);

            attrs.onSelectArea?.({
              start: span.start,
              end: span.end,
              pane,
              trackIds: hitTracks.map((t) => t.track.id),
              tracks: hitTracks,
            });
            setSelectedSpan(undefined);
            this.areaDrag = undefined;
            scheduleRedraw();
          },
        },
      },
      createWheelNavigationZone(timelineRect, timescale, onPan, onZoom),
    ]);
  }
}
