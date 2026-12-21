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
 * Pure timeline header component rendering four stacked canvas strips:
 * - Time axis (start/duration labels + major tick timestamps)
 * - Time selection bar (span H-bar, instant marker, hover I-bar)
 * - Notes bar (toolbar slot on the left, point flags & span triangles)
 * - Tickmark bar (major ticks + caller-supplied search/overview marks)
 */

import m from 'mithril';
import {assertUnreachable, ensureExists} from '../../../base/assert';
import {canvasClip, canvasSave} from '../../../base/canvas_utils';
import {classNames} from '../../../base/classnames';
import {DisposableStack} from '../../../base/disposable_stack';
import {currentTargetOffset, toHTMLElement} from '../../../base/dom_utils';
import {Rect2D, type Size2D} from '../../../base/geom';
import type {HighPrecisionTimeSpan} from '../../../base/high_precision_time_span';
import type {MithrilEvent} from '../../../base/mithril_utils';
import {
  type duration,
  Time,
  type time,
  type TimeSpan,
} from '../../../base/time';
import {TimeScale} from '../../../base/time_scale';
import {
  type Zone,
  ZonedInteractionHandler,
} from '../../../base/zoned_interaction_handler';
import {
  VirtualOverlayCanvas,
  type VirtualOverlayCanvasApi,
  type VirtualOverlayCanvasDrawContext,
} from '../../../widgets/virtual_overlay_canvas';
import {
  generateTicks,
  getMaxMajorTicks,
  MIN_PX_PER_STEP,
  TickType,
} from '../gridline_helper';

const TIME_AXIS_HEIGHT = 22;
const TIME_SELECTION_HEIGHT = 10;
const NOTES_HEIGHT = 20;
const TICKMARK_HEIGHT = 5;

const FLAG_WIDTH = 16;
const AREA_TRIANGLE_WIDTH = 10;
const FLAG_GLYPH = '\uE153';
const WHEEL_ZOOM_SPEED = -0.02;

export interface TimelineTheme {
  readonly border: string;
  readonly borderSecondary: string;
  readonly background: string;
  readonly text: string;
  readonly textMuted: string;
  readonly accent: string;
  readonly fontCompact: string;
}

export type TimelineNote =
  | {
      readonly id: string;
      readonly kind: 'point';
      readonly timestamp: time;
      readonly color: string;
      readonly text?: string;
    }
  | {
      readonly id: string;
      readonly kind: 'span';
      readonly start: time;
      readonly end: time;
      readonly color: string;
      readonly text?: string;
    };

export type TimelineHeaderHighlight =
  | {readonly kind: 'span'; readonly start: time; readonly end: time}
  | {readonly kind: 'instant'; readonly timestamp: time};

export function readTimelineTheme(dom: Element): TimelineTheme {
  const s = getComputedStyle(dom);
  const get = (name: string, fallback: string) =>
    s.getPropertyValue(name).trim() || fallback;
  return {
    border: get('--pf-color-border', '#d4d4d4'),
    borderSecondary: get('--pf-color-border-secondary', '#e5e5e5'),
    background: get('--pf-color-background', '#ffffff'),
    text: get('--pf-color-text', '#222222'),
    textMuted: get('--pf-color-text-muted', '#666666'),
    accent: get('--pf-color-accent', '#1a73e8'),
    fontCompact: get('--pf-font-compact', 'sans-serif'),
  };
}

export function createShiftDragPanZone(
  rect: Rect2D,
  timescale: TimeScale,
  onPan: ((delta: number) => void) | undefined,
): Zone {
  return {
    id: 'drag-pan',
    area: rect,
    cursor: 'grab',
    keyModifier: 'shift',
    drag: {
      cursorWhileDragging: 'grabbing',
      onDrag: (e) => {
        onPan?.(timescale.pxToDuration(-e.deltaSinceLastEvent.x));
      },
    },
    onWheel: (e) => {
      onPan?.(timescale.pxToDuration(e.deltaY));
      return true;
    },
  };
}

export function createWheelNavigationZone(
  rect: Rect2D,
  timescale: TimeScale,
  onPan: ((delta: number) => void) | undefined,
  onZoom: ((ratio: number, centerPoint: number) => void) | undefined,
): Zone {
  return {
    id: 'mouse-wheel-navigation',
    area: rect,
    onWheel: (e) => {
      if (Math.abs(e.deltaX) > Math.abs(e.deltaY)) {
        onPan?.(timescale.pxToDuration(e.deltaX));
      } else if (e.ctrlKey && rect.width > 0) {
        const sign = e.deltaY < 0 ? -1 : 1;
        const deltaY = sign * Math.log2(1 + Math.abs(e.deltaY));
        const zoomPx = e.position.x - rect.left;
        const centerPoint = zoomPx / rect.width;
        onZoom?.(1 - deltaY * WHEEL_ZOOM_SPEED, centerPoint);
      }
    },
  };
}

export function drawMajorGridlines2D(
  ctx: CanvasRenderingContext2D,
  timescale: TimeScale,
  width: number,
  height: number,
  origin: time,
  color: string,
): void {
  const timespan = timescale.timeSpan.toTimeSpan();
  if (width <= 0 || timespan.duration <= 0n) return;
  ctx.fillStyle = color;
  const maxMajorTicks = getMaxMajorTicks(width);
  for (const {type, time} of generateTicks(timespan, maxMajorTicks, origin)) {
    if (type === TickType.MAJOR) {
      ctx.fillRect(Math.floor(timescale.timeToPx(time)), 0, 1, height);
    }
  }
}

export function defaultFormatTickTimestamp(t: time): readonly [string, string] {
  const tc = Time.toTimecode(t);
  return [tc.dhhmmss, tc.subsec('\u2009')];
}

export function defaultFormatHoverTimestamp(t: time): string {
  return Time.toTimecode(t).toString('\u2009');
}

export function defaultFormatDuration(d: duration): string {
  return Time.toTimecode(Time.fromRaw(d)).toString('\u2009');
}

export interface TimelineHeaderAttrs {
  readonly className?: string;
  readonly shellWidthPx: number;
  readonly bounds: TimeSpan;
  readonly getVisibleWindow: () => HighPrecisionTimeSpan;
  readonly timeAxisOrigin: time;
  readonly startLabel: string;
  readonly durationLabel: string;
  readonly formatTickTimestamp: (t: time) => string | readonly [string, string];
  readonly formatHoverTimestamp: (t: time) => string;
  readonly formatDuration: (d: duration) => string;
  readonly theme?: TimelineTheme;
  readonly toolbar?: m.Children;
  readonly getSelectedSpan: () =>
    {readonly start: time; readonly end: time} | undefined;
  readonly getHeaderHighlight: () => TimelineHeaderHighlight | undefined;
  readonly getHoverCursorTimestamp: () => time | undefined;
  readonly getNotes: () => Iterable<TimelineNote>;
  readonly getSelectedNoteId: () => string | undefined;
  readonly disableCanvasRedrawOnMithrilUpdates: boolean;
  readonly onMount?: (api: VirtualOverlayCanvasApi) => Disposable | void;
  readonly onScheduleCanvasRedraw: () => void;
  readonly onTimelineBoundsChange?: (rect: Rect2D) => void;
  readonly onPan?: (delta: number) => void;
  readonly onZoom?: (ratio: number, centerPoint: number) => void;
  readonly onHeaderDragSpan?: (span: TimeSpan | undefined) => void;
  readonly onHeaderDragEnd?: (span: TimeSpan) => void;
  readonly onHoveredNoteTimestampChange?: (ts: time | undefined) => void;
  readonly onSelectNote?: (id: string) => void;
  readonly onAddNote?: (timestamp: time) => void;
  readonly onRenderTickmarks?: (
    ctx: CanvasRenderingContext2D,
    size: Size2D,
  ) => void;
}

interface BBox {
  readonly x: number;
  readonly y: number;
  readonly width: number;
  readonly height: number;
}

function getNoteStart(note: TimelineNote): time {
  switch (note.kind) {
    case 'span':
      return note.start;
    case 'point':
      return note.timestamp;
    default:
      assertUnreachable(note);
  }
}

function toNoteSummary(s: string): string {
  const newlineIndex = s.indexOf('\n');
  const end = newlineIndex > 0 ? newlineIndex : s.length;
  return s.slice(0, Math.min(end, s.length, 16));
}

function drawLabelAndValue(
  ctx: CanvasRenderingContext2D,
  fontCompact: string,
  label: string,
  value: string,
  x: number,
  y: number,
): void {
  ctx.font = `bold 11px ${fontCompact}`;
  const labelWidth = ctx.measureText(label).width;
  ctx.fillText(label, x, y);
  ctx.font = `11px ${fontCompact}`;
  ctx.fillText(value, x + labelWidth, y);
}

function drawHBar(
  ctx: CanvasRenderingContext2D,
  theme: TimelineTheme,
  target: BBox,
  bounds: BBox,
  label: string,
): void {
  ctx.fillStyle = theme.textMuted;

  const xLeft = Math.floor(target.x);
  const xRight = Math.floor(target.x + target.width);
  const yMid = Math.floor(target.height / 2 + target.y);
  const xWidth = xRight - xLeft;

  ctx.beginPath();
  ctx.rect(bounds.x, bounds.y, bounds.width, bounds.height);
  ctx.clip();

  ctx.fillRect(xLeft, yMid, xWidth, 1);
  ctx.fillRect(xLeft, target.y, 1, target.height);
  ctx.fillRect(xRight, target.y, 1, target.height);

  ctx.font = `10px ${theme.fontCompact}`;
  const labelWidth = ctx.measureText(label).width;

  const visibleLeft = Math.max(xLeft, bounds.x);
  const visibleRight = Math.min(xRight, bounds.x + bounds.width);
  const visibleCenter = Math.floor((visibleLeft + visibleRight) / 2);
  let labelXLeft = Math.floor(visibleCenter - labelWidth / 2);

  if (
    labelWidth > target.width ||
    labelXLeft < bounds.x ||
    labelXLeft + labelWidth > bounds.x + bounds.width
  ) {
    if (xRight > bounds.x + bounds.width) {
      labelXLeft = xLeft - labelWidth - 3;
    } else {
      labelXLeft = xRight + 3;
    }
  }

  ctx.fillStyle = theme.background;
  ctx.fillRect(labelXLeft - 1, 0, labelWidth + 1, target.height);

  ctx.textBaseline = 'middle';
  ctx.fillStyle = theme.textMuted;
  ctx.fillText(label, labelXLeft, yMid);
}

function drawIBar(
  ctx: CanvasRenderingContext2D,
  theme: TimelineTheme,
  xPos: number,
  bounds: BBox,
  label: string,
): void {
  if (xPos < bounds.x) return;

  ctx.fillStyle = theme.textMuted;
  ctx.fillRect(xPos, 0, 1, bounds.height);

  ctx.font = `10px ${theme.fontCompact}`;
  const yMid = Math.floor(bounds.height / 2 + bounds.y);
  const labelWidth = ctx.measureText(label).width;
  const padding = 3;

  let xPosLabel: number;
  if (xPos + padding + labelWidth > bounds.width) {
    xPosLabel = xPos - padding;
    ctx.textAlign = 'right';
  } else {
    xPosLabel = xPos + padding;
    ctx.textAlign = 'left';
  }

  ctx.fillStyle = theme.background;
  ctx.fillRect(xPosLabel - 1, 0, labelWidth + 2, bounds.height);

  ctx.textBaseline = 'middle';
  ctx.fillStyle = theme.textMuted;
  ctx.fillText(label, xPosLabel, yMid);
}

function drawInstantMarker(
  ctx: CanvasRenderingContext2D,
  theme: TimelineTheme,
  x: number,
  bounds: BBox,
): void {
  const xPos = Math.floor(x);
  if (xPos < bounds.x || xPos > bounds.x + bounds.width) return;

  ctx.fillStyle = theme.text;
  const yCenter = Math.floor(bounds.height / 2 + bounds.y) + 1;
  const size = 4;

  ctx.beginPath();
  ctx.rect(bounds.x, bounds.y, bounds.width, bounds.height);
  ctx.clip();

  ctx.beginPath();
  ctx.moveTo(xPos - size, yCenter - size);
  ctx.lineTo(xPos + size, yCenter - size);
  ctx.lineTo(xPos, yCenter + size);
  ctx.closePath();
  ctx.fill();
}

function drawNoteFlag(
  ctx: CanvasRenderingContext2D,
  x: number,
  height: number,
  color: string,
  fill: boolean,
): void {
  using _ = canvasSave(ctx);
  ctx.textBaseline = 'alphabetic';
  ctx.font = '24px Material Symbols Sharp';
  ctx.fillStyle = color;
  ctx.strokeStyle = color;
  const iconPadding = 6;
  if (fill) {
    ctx.fillText(FLAG_GLYPH, x - iconPadding, height + 2);
  } else {
    ctx.strokeText(FLAG_GLYPH, x - iconPadding, height + 2.5);
  }
}

function drawAreaNoteMarker(
  ctx: CanvasRenderingContext2D,
  x: number,
  xEnd: number,
  color: string,
  fill: boolean,
): void {
  ctx.fillStyle = color;
  ctx.strokeStyle = color;
  const topOffset = 10;
  if (x >= 0) {
    ctx.beginPath();
    ctx.moveTo(x, topOffset);
    ctx.lineTo(x, topOffset + AREA_TRIANGLE_WIDTH);
    ctx.lineTo(x + AREA_TRIANGLE_WIDTH, topOffset);
    ctx.lineTo(x, topOffset);
    if (fill) ctx.fill();
    ctx.stroke();
  }
  ctx.beginPath();
  ctx.moveTo(xEnd, topOffset);
  ctx.lineTo(xEnd, topOffset + AREA_TRIANGLE_WIDTH);
  ctx.lineTo(xEnd - AREA_TRIANGLE_WIDTH, topOffset);
  ctx.lineTo(xEnd, topOffset);
  if (fill) ctx.fill();
  ctx.stroke();

  const startDraw = Math.max(x, 0);
  ctx.beginPath();
  ctx.moveTo(startDraw, topOffset);
  ctx.lineTo(xEnd, topOffset);
  ctx.stroke();
}

function hitTestNote(
  x: number,
  note: TimelineNote,
  timescale: TimeScale,
): boolean {
  const noteX = timescale.timeToPx(getNoteStart(note));
  if (note.kind === 'span') {
    const endX = timescale.timeToPx(note.end);
    return (
      (noteX <= x && x < noteX + AREA_TRIANGLE_WIDTH) ||
      (endX > x && x > endX - AREA_TRIANGLE_WIDTH)
    );
  }
  return noteX <= x && x < noteX + FLAG_WIDTH;
}

export class TimelineHeader implements m.ClassComponent<TimelineHeaderAttrs> {
  private readonly trash = new DisposableStack();
  private interactions?: ZonedInteractionHandler;
  private notesTimescale?: TimeScale;
  private hoveredNoteX: number | null = null;
  private mouseDraggingOnNotes = false;

  view({attrs}: m.CVnode<TimelineHeaderAttrs>): m.Children {
    return m(
      '.pf-timeline__header',
      {className: classNames(attrs.className)},
      m(
        VirtualOverlayCanvas,
        {
          onMount: attrs.onMount,
          disableCanvasRedrawOnMithrilUpdates:
            attrs.disableCanvasRedrawOnMithrilUpdates,
          onCanvasRedraw: (drawCtx) => {
            const rect = new Rect2D({
              left: attrs.shellWidthPx,
              right: drawCtx.virtualCanvasSize.width,
              top: 0,
              bottom: 0,
            });
            attrs.onTimelineBoundsChange?.(rect);
            this.drawCanvas(drawCtx, attrs);
          },
        },
        m('', {style: {height: `${TIME_AXIS_HEIGHT}px`}}),
        m('', {style: {height: `${TIME_SELECTION_HEIGHT}px`}}),
        m(
          '',
          {
            style: {height: `${NOTES_HEIGHT}px`},
            onmousedown: () => {
              this.mouseDraggingOnNotes = false;
            },
            onclick: (e: MouseEvent) => {
              if (!this.mouseDraggingOnNotes) {
                const x = currentTargetOffset(e).x - attrs.shellWidthPx;
                this.handleNotesClick(x, attrs);
                e.stopPropagation();
              }
            },
            onmousemove: (e: MithrilEvent<MouseEvent>) => {
              e.redraw = false;
              this.mouseDraggingOnNotes = true;
              this.hoveredNoteX = currentTargetOffset(e).x - attrs.shellWidthPx;
              attrs.onScheduleCanvasRedraw();
            },
            onmouseenter: (e: MithrilEvent<MouseEvent>) => {
              e.redraw = false;
              this.hoveredNoteX = currentTargetOffset(e).x - attrs.shellWidthPx;
              attrs.onScheduleCanvasRedraw();
            },
            onmouseout: () => {
              this.hoveredNoteX = null;
              attrs.onHoveredNoteTimestampChange?.(undefined);
              attrs.onScheduleCanvasRedraw();
            },
          },
          attrs.toolbar,
        ),
        m('', {style: {height: `${TICKMARK_HEIGHT}px`}}),
      ),
    );
  }

  oncreate({dom}: m.VnodeDOM<TimelineHeaderAttrs>) {
    this.interactions = new ZonedInteractionHandler(toHTMLElement(dom));
    this.trash.use(this.interactions);
  }

  onremove() {
    this.trash.dispose();
  }

  private handleNotesClick(x: number, attrs: TimelineHeaderAttrs): void {
    const timescale = this.notesTimescale;
    if (!timescale || x < 0) return;

    if (this.hoveredNoteX !== null) {
      for (const note of attrs.getNotes()) {
        if (hitTestNote(this.hoveredNoteX, note, timescale)) {
          attrs.onSelectNote?.(note.id);
          return;
        }
      }
    }
    const timestamp = timescale.pxToHpTime(x).toTime();
    attrs.onAddNote?.(timestamp);
  }

  private drawCanvas(
    {ctx, dom, virtualCanvasSize}: VirtualOverlayCanvasDrawContext,
    attrs: TimelineHeaderAttrs,
  ): void {
    const theme = attrs.theme ?? readTimelineTheme(dom);
    const {shellWidthPx, bounds} = attrs;
    const contentWidth = virtualCanvasSize.width - shellWidthPx;
    const visibleWindow = attrs.getVisibleWindow();
    const localTimescale = new TimeScale(visibleWindow, {
      left: 0,
      right: contentWidth,
    });
    this.notesTimescale = localTimescale;

    let top = 0;

    // 1. Time axis strip.
    {
      using _ = canvasSave(ctx);
      ctx.translate(0, top);
      ctx.textAlign = 'left';
      ctx.fillStyle = theme.textMuted;
      drawLabelAndValue(
        ctx,
        theme.fontCompact,
        'Start: ',
        attrs.startLabel,
        6,
        10,
      );
      drawLabelAndValue(
        ctx,
        theme.fontCompact,
        'Duration: ',
        attrs.durationLabel,
        6,
        20,
      );
      ctx.translate(shellWidthPx, 0);
      canvasClip(ctx, 0, 0, contentWidth, TIME_AXIS_HEIGHT);
      this.drawTimeAxis(ctx, theme, localTimescale, contentWidth, attrs);
    }
    top += TIME_AXIS_HEIGHT;

    // 2. Time selection strip.
    {
      using _ = canvasSave(ctx);
      ctx.translate(shellWidthPx, top);
      canvasClip(ctx, 0, 0, contentWidth, TIME_SELECTION_HEIGHT);
      this.drawTimeSelection(ctx, theme, localTimescale, contentWidth, attrs);
    }
    top += TIME_SELECTION_HEIGHT;

    // 3. Notes strip.
    {
      using _ = canvasSave(ctx);
      ctx.translate(shellWidthPx, top);
      canvasClip(ctx, 0, 0, contentWidth, NOTES_HEIGHT);
      this.drawNotes(
        ctx,
        theme,
        visibleWindow,
        localTimescale,
        contentWidth,
        attrs,
      );
    }
    top += NOTES_HEIGHT;

    // 4. Tickmark strip.
    {
      using _ = canvasSave(ctx);
      ctx.translate(shellWidthPx, top);
      canvasClip(ctx, 0, 0, contentWidth, TICKMARK_HEIGHT);
      drawMajorGridlines2D(
        ctx,
        localTimescale,
        contentWidth,
        TICKMARK_HEIGHT,
        attrs.timeAxisOrigin,
        theme.border,
      );
      attrs.onRenderTickmarks?.(ctx, {
        width: contentWidth,
        height: TICKMARK_HEIGHT,
      });
    }

    const timelineRect = new Rect2D({
      left: shellWidthPx,
      top: 0,
      right: virtualCanvasSize.width,
      bottom: virtualCanvasSize.height,
    });
    const fullTimescale = new TimeScale(visibleWindow, timelineRect);

    ensureExists(this.interactions).update([
      createShiftDragPanZone(timelineRect, fullTimescale, attrs.onPan),
      createWheelNavigationZone(
        timelineRect,
        fullTimescale,
        attrs.onPan,
        attrs.onZoom,
      ),
      {
        id: 'area-selection',
        area: timelineRect,
        drag: {
          minDistance: 1,
          cursorWhileDragging: 'text',
          onDrag: (e) => {
            const dragRect = Rect2D.fromPoints(e.dragStart, e.dragCurrent);
            const span = fullTimescale
              .pxSpanToHpTimeSpan(dragRect)
              .toTimeSpan()
              .clamp(bounds.start, bounds.end);
            attrs.onHeaderDragSpan?.(span);
          },
          onDragEnd: (e) => {
            const dragRect = Rect2D.fromPoints(e.dragStart, e.dragCurrent);
            const span = fullTimescale
              .pxSpanToHpTimeSpan(dragRect)
              .toTimeSpan()
              .clamp(bounds.start, bounds.end);
            attrs.onHeaderDragEnd?.(span);
            attrs.onHeaderDragSpan?.(undefined);
          },
        },
      },
    ]);
  }

  private drawTimeAxis(
    ctx: CanvasRenderingContext2D,
    theme: TimelineTheme,
    timescale: TimeScale,
    width: number,
    attrs: TimelineHeaderAttrs,
  ): void {
    const timespan = timescale.timeSpan.toTimeSpan();
    if (width <= 0 || timespan.duration <= 0n) return;
    const maxMajorTicks = getMaxMajorTicks(width);
    for (const {type, time} of generateTicks(
      timespan,
      maxMajorTicks,
      attrs.timeAxisOrigin,
    )) {
      if (type !== TickType.MAJOR) continue;
      const position = Math.floor(timescale.timeToPx(time));
      ctx.fillStyle = theme.border;
      ctx.fillRect(position, 0, 1, TIME_AXIS_HEIGHT);
      ctx.fillStyle = theme.textMuted;
      const formatted = attrs.formatTickTimestamp(time);
      if (typeof formatted === 'string') {
        ctx.font = `11px ${theme.fontCompact}`;
        ctx.fillText(formatted, position + 5, 10, MIN_PX_PER_STEP);
      } else {
        ctx.font = `11px ${theme.fontCompact}`;
        ctx.fillText(formatted[0], position + 5, 10, MIN_PX_PER_STEP);
        ctx.font = `10.5px ${theme.fontCompact}`;
        ctx.fillText(formatted[1], position + 5, 20, MIN_PX_PER_STEP);
      }
    }
  }

  private drawTimeSelection(
    ctx: CanvasRenderingContext2D,
    theme: TimelineTheme,
    timescale: TimeScale,
    width: number,
    attrs: TimelineHeaderAttrs,
  ): void {
    drawMajorGridlines2D(
      ctx,
      timescale,
      width,
      TIME_SELECTION_HEIGHT,
      attrs.timeAxisOrigin,
      theme.border,
    );

    const bounds: BBox = {x: 0, y: 0, width, height: TIME_SELECTION_HEIGHT};
    const drawSpan = (start: time, end: time) => {
      using _ = canvasSave(ctx);
      const xLeft = timescale.timeToPx(start);
      const xRight = timescale.timeToPx(end);
      const label = attrs.formatDuration(Time.diff(end, start));
      drawHBar(
        ctx,
        theme,
        {x: xLeft, y: 0, width: xRight - xLeft, height: TIME_SELECTION_HEIGHT},
        bounds,
        label,
      );
    };

    const localSpan = attrs.getSelectedSpan();
    if (localSpan !== undefined) {
      drawSpan(
        Time.min(localSpan.start, localSpan.end),
        Time.max(localSpan.start, localSpan.end),
      );
    } else {
      const highlight = attrs.getHeaderHighlight();
      if (highlight?.kind === 'span') {
        const start = Time.min(highlight.start, highlight.end);
        const end = Time.max(highlight.start, highlight.end);
        if (end > start) {
          drawSpan(start, end);
        }
      } else if (highlight?.kind === 'instant') {
        using _ = canvasSave(ctx);
        drawInstantMarker(
          ctx,
          theme,
          timescale.timeToPx(highlight.timestamp),
          bounds,
        );
      }
    }

    const hoverTs = attrs.getHoverCursorTimestamp();
    if (hoverTs !== undefined) {
      using _ = canvasSave(ctx);
      const xPos = Math.floor(timescale.timeToPx(hoverTs));
      if (xPos >= 0 && xPos <= width) {
        drawIBar(ctx, theme, xPos, bounds, attrs.formatHoverTimestamp(hoverTs));
      } else {
        ctx.font = `10px ${theme.fontCompact}`;
        ctx.textBaseline = 'middle';
        const yMid = Math.floor(TIME_SELECTION_HEIGHT / 2);
        let label: string;
        let textX: number;
        if (xPos < 0) {
          const dist = Time.sub(timescale.timeSpan.start.toTime(), hoverTs);
          label = `← ${attrs.formatDuration(dist)}`;
          textX = 0;
        } else {
          const dist = Time.sub(hoverTs, timescale.timeSpan.end.toTime());
          label = `${attrs.formatDuration(dist)} →`;
          textX = width - ctx.measureText(label).width;
        }
        const labelWidth = ctx.measureText(label).width;
        ctx.fillStyle = theme.background;
        ctx.fillRect(textX - 1, 0, labelWidth + 2, TIME_SELECTION_HEIGHT);
        ctx.fillStyle = theme.text;
        ctx.fillText(label, textX, yMid);
      }
    }
  }

  private drawNotes(
    ctx: CanvasRenderingContext2D,
    theme: TimelineTheme,
    visibleWindow: HighPrecisionTimeSpan,
    timescale: TimeScale,
    width: number,
    attrs: TimelineHeaderAttrs,
  ): void {
    drawMajorGridlines2D(
      ctx,
      timescale,
      width,
      NOTES_HEIGHT,
      attrs.timeAxisOrigin,
      theme.border,
    );

    ctx.textBaseline = 'bottom';
    ctx.font = '10px Helvetica';
    const selectedNoteId = attrs.getSelectedNoteId();
    let anyHovered = false;

    for (const note of attrs.getNotes()) {
      if (
        (note.kind === 'point' && !visibleWindow.contains(note.timestamp)) ||
        (note.kind === 'span' && !visibleWindow.overlaps(note.start, note.end))
      ) {
        continue;
      }

      if (
        this.hoveredNoteX !== null &&
        hitTestNote(this.hoveredNoteX, note, timescale)
      ) {
        anyHovered = true;
      }

      const isSelected = selectedNoteId === note.id;
      const left = Math.floor(timescale.timeToPx(getNoteStart(note)));

      if (note.kind === 'span') {
        drawAreaNoteMarker(
          ctx,
          left,
          Math.floor(timescale.timeToPx(note.end)),
          note.color,
          isSelected,
        );
      } else {
        drawNoteFlag(ctx, left, NOTES_HEIGHT, note.color, isSelected);
      }

      if (note.text) {
        const summary = toNoteSummary(note.text);
        const measured = ctx.measureText(summary);
        ctx.fillStyle = 'rgba(255, 255, 255, 0.8)';
        ctx.fillRect(
          left + FLAG_WIDTH + 2,
          NOTES_HEIGHT + 2,
          measured.width + 2,
          -12,
        );
        ctx.fillStyle = '#3c4b5d';
        ctx.fillText(summary, left + FLAG_WIDTH + 3, NOTES_HEIGHT + 1);
      }
    }

    if (anyHovered) {
      attrs.onHoveredNoteTimestampChange?.(undefined);
    } else if (this.hoveredNoteX !== null) {
      const timestamp = timescale.pxToHpTime(this.hoveredNoteX).toTime();
      if (visibleWindow.contains(timestamp)) {
        attrs.onHoveredNoteTimestampChange?.(timestamp);
        const left = Math.floor(timescale.timeToPx(timestamp));
        drawNoteFlag(ctx, left, NOTES_HEIGHT, '#aaa', true);
      }
    }
  }
}
