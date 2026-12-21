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

// Component harness fixtures for TimelineHeader. Only bundled into the
// component harness (ui/build --enable-component-harness), never shipped.

import m from 'mithril';
import {HighPrecisionTime} from '../../../base/high_precision_time';
import {HighPrecisionTimeSpan} from '../../../base/high_precision_time_span';
import {Time, TimeSpan} from '../../../base/time';
import {
  type FixtureArgs,
  type FixtureModule,
  record,
} from '../../../component_harness/registry';
import {Button} from '../../../widgets/button';
import type {VirtualOverlayCanvasApi} from '../../../widgets/virtual_overlay_canvas';
import {
  createNotesStrip,
  createNotesStripState,
  createTickmarkStrip,
  createTimeAxisStrip,
  createTimeSelectionStrip,
  defaultFormatDuration,
  defaultFormatHoverTimestamp,
  TimelineHeader,
  type TimelineNote,
  type TimelineSpan,
} from './timeline_header';

const MS = 1_000_000n;
const NOTE_COLORS = ['#e15759', '#59a14f', '#f28e2b', '#4e79a7'];

export default {
  default_strips: (args: FixtureArgs) => {
    const bounds = new TimeSpan(Time.ZERO, Time.fromRaw(2_000n * MS));
    let visibleWindow = new HighPrecisionTimeSpan(
      HighPrecisionTime.ZERO,
      1_000_000_000,
    );
    let selectedSpan: TimelineSpan | undefined;
    let selectedNoteId: string | undefined;
    let nextNoteNum = 3;
    const notesState = createNotesStripState();
    let headerApi: VirtualOverlayCanvasApi | undefined;
    const notes: TimelineNote[] = [
      {
        id: 'n1',
        kind: 'point',
        timestamp: Time.fromRaw(180n * MS),
        color: '#e15759',
        text: 'Start',
      },
      {
        id: 'n2',
        kind: 'span',
        start: Time.fromRaw(480n * MS),
        end: Time.fromRaw(700n * MS),
        color: '#59a14f',
        text: 'Span note',
      },
    ];

    const redraw = () => headerApi?.redrawCanvas();

    return {
      view: () =>
        m(
          '',
          {
            style: {
              'width': args.width ?? '900px',
              'border': '1px solid var(--pf-color-border)',
              'background': 'var(--pf-color-background)',
              '--track-shell-width': '220px',
            } as Partial<CSSStyleDeclaration>,
          },
          m(TimelineHeader, {
            shellWidthPx: 220,
            bounds,
            getVisibleWindow: () => visibleWindow,
            onMount: (api) => {
              headerApi = api;
            },
            onPan: (delta) => {
              const nextStart = Math.max(
                0,
                Math.min(
                  Number(bounds.duration) - visibleWindow.duration,
                  visibleWindow.start.toNumber() + delta,
                ),
              );
              visibleWindow = new HighPrecisionTimeSpan(
                new HighPrecisionTime(
                  Time.fromRaw(BigInt(Math.round(nextStart))),
                ),
                visibleWindow.duration,
              );
              redraw();
            },
            onZoom: (ratio, centerPoint) => {
              const nextDur = Math.max(
                1_000_000,
                Math.min(
                  Number(bounds.duration),
                  visibleWindow.duration * ratio,
                ),
              );
              const center =
                visibleWindow.start.toNumber() +
                visibleWindow.duration * centerPoint;
              const nextStart = Math.max(
                0,
                Math.min(
                  Number(bounds.duration) - nextDur,
                  center - nextDur * centerPoint,
                ),
              );
              visibleWindow = new HighPrecisionTimeSpan(
                new HighPrecisionTime(
                  Time.fromRaw(BigInt(Math.round(nextStart))),
                ),
                nextDur,
              );
              redraw();
            },
            onHeaderDragSpan: (span) => {
              selectedSpan = span;
              redraw();
            },
            onHeaderDragEnd: (span) => {
              record({
                type: 'dragSpan',
                start: Number(span.start),
                end: Number(span.end),
              });
            },
            strips: [
              createTimeAxisStrip({
                timeAxisOrigin: bounds.start,
                startLabel: defaultFormatHoverTimestamp(bounds.start),
                durationLabel: defaultFormatDuration(bounds.duration),
              }),
              createTimeSelectionStrip({
                timeAxisOrigin: bounds.start,
                getSelectedSpan: () => selectedSpan,
                getHeaderHighlight: () => ({
                  kind: 'span',
                  start: Time.fromRaw(220n * MS),
                  end: Time.fromRaw(410n * MS),
                }),
              }),
              createNotesStrip({
                timeAxisOrigin: bounds.start,
                state: notesState,
                getNotes: () => notes,
                getSelectedNoteId: () => selectedNoteId,
                onScheduleCanvasRedraw: redraw,
                onSelectNote: (id) => {
                  selectedNoteId = id;
                  record({type: 'selectNote', id});
                  redraw();
                },
                onAddNote: (timestamp) => {
                  const id = `n${nextNoteNum++}`;
                  notes.push({
                    id,
                    kind: 'point',
                    timestamp,
                    color: NOTE_COLORS[notes.length % NOTE_COLORS.length]!,
                  });
                  selectedNoteId = id;
                  record({type: 'addNote', id});
                  redraw();
                },
                toolbar: m(
                  '',
                  {
                    style: {
                      width: '220px',
                      display: 'flex',
                      alignItems: 'center',
                      paddingInline: '4px',
                      gap: '4px',
                    },
                  },
                  m(Button, {
                    icon: 'refresh',
                    title: 'Reset zoom',
                    onclick: () => {
                      visibleWindow = new HighPrecisionTimeSpan(
                        HighPrecisionTime.ZERO,
                        1_000_000_000,
                      );
                      redraw();
                    },
                  }),
                  m(
                    'span',
                    {
                      style: {
                        fontSize: '11px',
                        color: 'var(--pf-color-text-muted)',
                      },
                    },
                    'Toolbar slot',
                  ),
                ),
              }),
              createTickmarkStrip({
                timeAxisOrigin: bounds.start,
                onRenderTickmarks: (ctx, size) => {
                  ctx.fillStyle = '#fadb14';
                  ctx.fillRect(size.width * 0.25, 0, 3, size.height);
                  ctx.fillRect(size.width * 0.72, 0, 3, size.height);
                },
              }),
            ],
          }),
        ),
    };
  },

  axis_only: (args: FixtureArgs) => {
    const bounds = new TimeSpan(Time.ZERO, Time.fromRaw(1_000n * MS));
    const visibleWindow = new HighPrecisionTimeSpan(
      HighPrecisionTime.ZERO,
      1_000_000_000,
    );
    return {
      view: () =>
        m(
          '',
          {
            style: {
              width: args.width ?? '760px',
              border: '1px solid var(--pf-color-border)',
              background: 'var(--pf-color-background)',
            },
          },
          m(TimelineHeader, {
            shellWidthPx: 180,
            bounds,
            getVisibleWindow: () => visibleWindow,
            strips: [
              createTimeAxisStrip({
                timeAxisOrigin: bounds.start,
                startLabel: '0s',
                durationLabel: '1s',
              }),
            ],
          }),
        ),
    };
  },
} satisfies FixtureModule;
