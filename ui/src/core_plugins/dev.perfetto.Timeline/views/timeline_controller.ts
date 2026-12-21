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
 * Pure controller that coordinates a TimelineHeader and one or more TrackTree
 * panes (e.g. 'pinned' and 'main'): shared canvas redraws, vertical gridlines,
 * note and hover-cursor vertical lines, area selection & handle dragging,
 * edge snapping, and per-pane ZonedInteractionHandler zones.
 */

import {ensureExists} from '../../../base/assert';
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
import type {Renderer} from '../../../base/renderer';
import {Time, type time, TimeSpan} from '../../../base/time';
import {TimeScale} from '../../../base/time_scale';
import {drawVerticalLineAtTime} from '../../../base/vertical_line_helper';
import {
  type Zone,
  ZonedInteractionHandler,
} from '../../../base/zoned_interaction_handler';
import type {VirtualOverlayCanvasApi} from '../../../widgets/virtual_overlay_canvas';
import {generateTicks, getMaxMajorTicks, TickType} from '../gridline_helper';
import {
  createNotesStripState,
  createShiftDragPanZone,
  createWheelNavigationZone,
  type NotesStripState,
  readTimelineTheme,
  type TimelineHeaderAttrs,
  type TimelineHeaderHighlight,
  type TimelineNote,
  type TimelineSpan,
  type TimelineTheme,
} from './timeline_header';
import type {
  TrackTreeAttrs,
  TrackTreeCanvasDrawContext,
  TrackTreeItem,
  TrackTreeLayoutItem,
  TrackTreeOverlayDrawContext,
} from './track_tree';

const SNAP_THRESHOLD_PX = 15;
const EMPTY_NOTES: ReadonlyArray<TimelineNote> = [];
const PANE_REFS: Readonly<Record<TimelinePane, string>> = {
  pinned: 'pinned-track-container',
  main: 'main-track-container',
};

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

export interface TimelineSnapPoint {
  readonly time: time;
}

export interface TimelineAreaSelectEvent {
  readonly start: time;
  readonly end: time;
  readonly pane: TimelinePane | 'header';
  readonly trackIds: ReadonlyArray<string>;
  readonly tracks: ReadonlyArray<TrackTreeLayoutItem>;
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

export interface TimelineControllerOptions {
  readonly bounds: TimeSpan;
  readonly getVisibleWindow: () => HighPrecisionTimeSpan;
  readonly timeAxisOrigin?: time;
  readonly theme?: TimelineTheme;
  readonly getAreaSelection?: () => TimelineSpan | undefined;
  readonly getSelectedSpan?: () => TimelineSpan | undefined;
  readonly onSelectedSpanChange?: (span: TimeSpan | undefined) => void;
  readonly getHoverCursorTimestamp?: () => time | undefined;
  readonly getHoveredNoteTimestamp?: () => time | undefined;
  readonly onHoveredNoteTimestampChange?: (ts: time | undefined) => void;
  readonly getNotes?: () => Iterable<TimelineNote>;
  readonly getSelectedNoteId?: () => string | undefined;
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
  readonly onScheduleCanvasRedraw?: () => void;
  readonly onTimelineBoundsChange?: (rect: Rect2D) => void;
  readonly disableCanvasRedrawOnMithrilUpdates?: boolean;
}

export interface TimelinePaneHooks {
  readonly onBeforeRenderTracks?: (ctx: TimelineOverlayRenderContext) => void;
  readonly onRenderTrack?: (ctx: TimelineTrackRenderContext) => void;
  readonly onRenderOverlay?: (ctx: TimelineOverlayRenderContext) => void;
}

export type TimelineHeaderBindings = Pick<
  TimelineHeaderAttrs,
  | 'bounds'
  | 'getVisibleWindow'
  | 'theme'
  | 'disableCanvasRedrawOnMithrilUpdates'
  | 'onMount'
  | 'onTimelineBoundsChange'
  | 'onPan'
  | 'onZoom'
  | 'onHeaderDragSpan'
  | 'onHeaderDragEnd'
>;

export type TimelinePaneBindings = Pick<
  TrackTreeAttrs,
  | 'containerRef'
  | 'disableCanvasRedrawOnMithrilUpdates'
  | 'onMount'
  | 'onRenderBackground'
  | 'onRenderTrack'
  | 'onRenderForeground'
>;

interface PaneFrameState {
  readonly visibleWindow: HighPrecisionTimeSpan;
  readonly timescale: TimeScale;
  readonly theme: TimelineTheme;
}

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

export class TimelineController implements Disposable {
  readonly notesStripState: NotesStripState = createNotesStripState();

  private opts?: TimelineControllerOptions;
  private dom?: Element;
  private headerApi?: VirtualOverlayCanvasApi;
  private readonly paneApis = new Map<TimelinePane, VirtualOverlayCanvasApi>();
  private readonly paneInteractions = new Map<
    TimelinePane,
    ZonedInteractionHandler
  >();
  private readonly paneFrames = new Map<TimelinePane, PaneFrameState>();
  private areaDrag?: InProgressAreaSelection;
  private handleDrag?: InProgressHandleDrag;
  private currentSnapPoint?: TimelineSnapPoint;
  private localSelectedSpan?: TimeSpan;
  private localHoveredNoteTs?: time;

  constructor(opts?: TimelineControllerOptions) {
    this.opts = opts;
  }

  // Update the current frame's options (call once per Mithril `view()`).
  update(opts: TimelineControllerOptions): void {
    this.opts = opts;
  }

  // Attach/sync per-pane ZonedInteractionHandlers against the root DOM element
  // containing the TrackTree panes (call from `oncreate` and `onupdate`).
  syncInteractions(dom: Element): void {
    this.dom = dom;
    for (const pane of ['pinned', 'main'] as const) {
      const next = syncInteractionHandler(
        dom,
        PANE_REFS[pane],
        this.paneInteractions.get(pane),
      );
      if (next) {
        this.paneInteractions.set(pane, next);
      } else {
        this.paneInteractions.delete(pane);
      }
    }
  }

  [Symbol.dispose](): void {
    for (const handler of this.paneInteractions.values()) {
      handler[Symbol.dispose]();
    }
    this.paneInteractions.clear();
    this.paneApis.clear();
    this.paneFrames.clear();
    this.headerApi = undefined;
    this.dom = undefined;
  }

  readonly redrawCanvas = (): void => {
    this.headerApi?.redrawCanvas();
    for (const api of this.paneApis.values()) {
      api.redrawCanvas();
    }
  };

  readonly scheduleRedraw = (): void => {
    if (this.opts?.onScheduleCanvasRedraw) {
      this.opts.onScheduleCanvasRedraw();
    } else {
      this.redrawCanvas();
    }
  };

  makeTimescale(contentBounds: Bounds2D): TimeScale {
    const opts = ensureExists(this.opts);
    return new TimeScale(opts.getVisibleWindow(), {
      left: 0,
      right: contentBounds.right - contentBounds.left,
    });
  }

  readonly getSelectedSpan = (): TimelineSpan | undefined =>
    this.opts?.getSelectedSpan
      ? this.opts.getSelectedSpan()
      : this.localSelectedSpan;

  readonly getHoveredNoteTimestamp = (): time | undefined =>
    this.opts?.getHoveredNoteTimestamp
      ? this.opts.getHoveredNoteTimestamp()
      : this.localHoveredNoteTs;

  readonly setHoveredNoteTimestamp = (ts: time | undefined): void => {
    const changed = this.localHoveredNoteTs !== ts;
    this.localHoveredNoteTs = ts;
    this.opts?.onHoveredNoteTimestampChange?.(ts);
    if (changed) {
      if (this.opts?.onScheduleCanvasRedraw) {
        this.opts.onScheduleCanvasRedraw();
      } else {
        // Avoid re-entering TimelineHeader while it is drawing itself.
        for (const api of this.paneApis.values()) {
          api.redrawCanvas();
        }
      }
    }
  };

  readonly getHeaderHighlight = (): TimelineHeaderHighlight | undefined => {
    const opts = this.opts;
    if (!opts) return undefined;
    const area = opts.getAreaSelection?.();
    if (area) return {kind: 'span', start: area.start, end: area.end};
    const selectedNoteId = opts.getSelectedNoteId?.();
    if (selectedNoteId !== undefined) {
      for (const note of opts.getNotes?.() ?? EMPTY_NOTES) {
        if (note.kind === 'span' && note.id === selectedNoteId) {
          return {kind: 'span', start: note.start, end: note.end};
        }
      }
    }
    return undefined;
  };

  headerBindings(): TimelineHeaderBindings {
    const opts = ensureExists(this.opts);
    return {
      bounds: opts.bounds,
      getVisibleWindow: opts.getVisibleWindow,
      theme: opts.theme,
      disableCanvasRedrawOnMithrilUpdates:
        opts.disableCanvasRedrawOnMithrilUpdates,
      onMount: (api) => {
        this.headerApi = api;
        return {
          [Symbol.dispose]: () => {
            if (this.headerApi === api) this.headerApi = undefined;
          },
        };
      },
      onTimelineBoundsChange: opts.onTimelineBoundsChange,
      onPan: (delta) => {
        this.opts?.onPan?.(delta);
        this.scheduleRedraw();
      },
      onZoom: (ratio, center) => {
        this.opts?.onZoom?.(ratio, center);
        this.scheduleRedraw();
      },
      onHeaderDragSpan: (span) => {
        this.setSelectedSpan(span);
        this.scheduleRedraw();
      },
      onHeaderDragEnd: (span) => {
        this.opts?.onSelectArea?.({
          start: span.start,
          end: span.end,
          pane: 'header',
          trackIds: [],
          tracks: [],
        });
      },
    };
  }

  paneBindings(
    pane: TimelinePane,
    hooks?: TimelinePaneHooks,
  ): TimelinePaneBindings {
    const opts = ensureExists(this.opts);
    return {
      containerRef: PANE_REFS[pane],
      disableCanvasRedrawOnMithrilUpdates:
        opts.disableCanvasRedrawOnMithrilUpdates,
      onMount: (api) => {
        this.paneApis.set(pane, api);
        return {
          [Symbol.dispose]: () => {
            if (this.paneApis.get(pane) === api) {
              this.paneApis.delete(pane);
            }
          },
        };
      },
      onRenderBackground: (overlayCtx) => {
        const cur = ensureExists(this.opts);
        const {renderer, contentRect} = overlayCtx;
        const visibleWindow = cur.getVisibleWindow();
        const timescale = new TimeScale(visibleWindow, contentRect);
        const resolvedTheme =
          cur.theme ?? readTimelineTheme(this.dom ?? document.documentElement);
        this.paneFrames.set(pane, {
          visibleWindow,
          timescale,
          theme: resolvedTheme,
        });
        this.drawGridLines(
          renderer,
          timescale,
          contentRect,
          cur.timeAxisOrigin ?? cur.bounds.start,
          resolvedTheme.borderSecondary,
        );
        hooks?.onBeforeRenderTracks?.({
          ...overlayCtx,
          pane,
          visibleWindow,
          timescale,
        });
      },
      onRenderTrack: (trackCtx) => {
        const frame = this.paneFrames.get(pane);
        if (!frame) return;
        const localTimescale = new TimeScale(frame.visibleWindow, {
          left: 0,
          right: trackCtx.size.width,
        });
        hooks?.onRenderTrack?.({
          ...trackCtx,
          pane,
          visibleWindow: frame.visibleWindow,
          timescale: localTimescale,
        });
      },
      onRenderForeground: (overlayCtx) => {
        const frame = this.paneFrames.get(pane);
        this.paneFrames.delete(pane);
        if (!frame) return;
        const cur = ensureExists(this.opts);
        const {ctx, size, contentRect, tracks: layoutTracks} = overlayCtx;
        const {visibleWindow, timescale, theme: resolvedTheme} = frame;

        const hoveredNoteTs = this.getHoveredNoteTimestamp();
        if (hoveredNoteTs !== undefined) {
          drawVerticalLineAtTime(
            ctx,
            timescale,
            hoveredNoteTs,
            size.height,
            '#aaa',
          );
        }
        const hoverCursorTs = cur.getHoverCursorTimestamp?.();
        if (hoverCursorTs !== undefined) {
          drawVerticalLineAtTime(
            ctx,
            timescale,
            hoverCursorTs,
            size.height,
            '#344596',
          );
        }
        this.drawNoteVerticals(
          ctx,
          timescale,
          size,
          cur.getNotes?.() ?? EMPTY_NOTES,
        );
        this.drawAreaSelection(
          pane,
          ctx,
          timescale,
          size,
          resolvedTheme.accent,
          cur.getAreaSelection?.(),
        );
        this.updatePaneInteractions(
          pane,
          cur,
          contentRect,
          timescale,
          size,
          layoutTracks,
        );
        hooks?.onRenderOverlay?.({
          ...overlayCtx,
          pane,
          visibleWindow,
          timescale,
        });
      },
    };
  }

  private setSelectedSpan(span: TimeSpan | undefined): void {
    this.localSelectedSpan = span;
    this.opts?.onSelectedSpanChange?.(span);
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
    areaSelection: TimelineSpan | undefined,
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
    targetTime: HighPrecisionTime,
    y: number,
    altKeyPressed: boolean,
    timescale: TimeScale,
    layoutTracks: ReadonlyArray<TrackTreeLayoutItem>,
  ): HighPrecisionTime {
    const opts = this.opts;
    if (
      !opts ||
      opts.snapEnabled === false ||
      altKeyPressed ||
      !opts.getSnapPoint
    ) {
      return targetTime;
    }
    const found = findTrackAtY(layoutTracks, y);
    if (!found) return targetTime;

    const snapPoint = opts.getSnapPoint(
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
    opts: TimelineControllerOptions,
    timelineRect: Rect2D,
    timescale: TimeScale,
    size: Size2D,
    layoutTracks: ReadonlyArray<TrackTreeLayoutItem>,
  ): void {
    const handler = this.paneInteractions.get(pane);
    if (!handler) return;

    const {bounds} = opts;
    const areaSelection = opts.getAreaSelection?.();
    const onPan = (delta: number) => {
      this.opts?.onPan?.(delta);
      this.scheduleRedraw();
    };
    const onZoom = (ratio: number, center: number) => {
      this.opts?.onZoom?.(ratio, center);
      this.scheduleRedraw();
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
          this.setSelectedSpan(this.handleDrag.timeSpan().toTimeSpan());
          this.scheduleRedraw();
        },
        onDragEnd: (e: {dragCurrent: Point2D; altKey: boolean}) => {
          this.currentSnapPoint = undefined;
          const nextTime = this.trySnapToTrack(
            pane,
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
          this.opts?.onResizeArea?.(span.start, span.end);
          this.setSelectedSpan(undefined);
          this.handleDrag = undefined;
          this.scheduleRedraw();
        },
      },
    });

    handler.update([
      createShiftDragPanZone(timelineRect, timescale, onPan),
      areaSelection !== undefined &&
        makeHandleZone('start-edit', areaSelection.end, areaSelection.start),
      areaSelection !== undefined &&
        makeHandleZone('end-edit', areaSelection.start, areaSelection.end),
      {
        id: 'area-selection',
        area: timelineRect,
        onClick: () => {
          this.opts?.onClearSelection?.();
          this.scheduleRedraw();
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
              timescale.pxToHpTime(e.dragCurrent.x),
              e.dragCurrent.y,
              e.altKey,
              timescale,
              layoutTracks,
            );
            this.areaDrag.currentY = e.dragCurrent.y;
            this.setSelectedSpan(
              this.areaDrag
                .timeSpan()
                .toTimeSpan()
                .clamp(bounds.start, bounds.end),
            );
            this.scheduleRedraw();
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

            this.opts?.onSelectArea?.({
              start: span.start,
              end: span.end,
              pane,
              trackIds: hitTracks.map((t) => t.track.id),
              tracks: hitTracks,
            });
            this.setSelectedSpan(undefined);
            this.areaDrag = undefined;
            this.scheduleRedraw();
          },
        },
      },
      createWheelNavigationZone(timelineRect, timescale, onPan, onZoom),
    ]);
  }
}
