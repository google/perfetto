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

import m from 'mithril';
import {z} from 'zod';
import {Icons} from '../../base/semantic_icons';
import {Duration, Time} from '../../base/time';
import {colorForPriority, colorForThread} from '../../components/colorizer';
import {SliceTrack, ColorVariant} from '../../components/tracks/slice_track';
import {LONG, NUM, NUM_NULL} from '../../trace_processor/query_result';
import type {Trace} from '../../public/trace';
import {
  defineTrackComponent,
  defineTrackRendererId,
  type TrackComponentInstance,
} from '../../public/track';
import type {ThreadMap} from '../dev.perfetto.Thread/threads';
import {SourceDataset} from '../../trace_processor/dataset';
import {RECT_PATTERN_HATCHED} from '../../base/renderer';
import {Anchor} from '../../widgets/anchor';
import {SchedSliceDetailsPanel} from './sched_details_tab';
import SchedPlugin from './index';

export const CPU_SLICE_TRACK_PARAMS_SCHEMA = z.object({
  tableName: z.string(),
  ucpu: z.number(),
  cpuLabel: z.string().optional(),
});

export type CpuSliceTrackParams = z.infer<typeof CPU_SLICE_TRACK_PARAMS_SCHEMA>;

export const CPU_SLICE_TRACK_RENDERER = defineTrackRendererId(
  'dev.perfetto.CpuSliceTrack',
  CPU_SLICE_TRACK_PARAMS_SCHEMA,
);

export function buildCpuSliceDataset(tableName: string, ucpu: number) {
  return new SourceDataset({
    src: tableName,
    schema: CPU_SLICE_SCHEMA,
    filter: {
      col: 'ucpu',
      eq: ucpu,
    },
  });
}

export function registerCpuSliceTrackRenderer(
  trace: Trace,
  threads: ThreadMap,
): void {
  if (
    trace.tracks.getTrackRenderer(CPU_SLICE_TRACK_RENDERER.id) !== undefined
  ) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<CpuSliceTrackParams>({
      id: CPU_SLICE_TRACK_RENDERER.id,
      schema: CPU_SLICE_TRACK_PARAMS_SCHEMA,
      rootTableName: 'sched_slice',
      description: (params) =>
        m('', [
          `Shows which threads were running on CPU ${params.cpuLabel ?? params.ucpu} over time.`,
          m('br'),
          m(
            Anchor,
            {
              href: 'https://perfetto.dev/docs/data-sources/cpu-scheduling',
              target: '_blank',
              icon: Icons.ExternalLink,
            },
            'Documentation',
          ),
        ]),
      createInstance: ({
        trackKey,
      }): TrackComponentInstance<CpuSliceTrackParams> => {
        let track: SliceTrack<CpuSliceRow> | undefined;

        const getOrCreateTrack = (
          params: CpuSliceTrackParams,
        ): SliceTrack<CpuSliceRow> => {
          if (track === undefined) {
            track = createCpuSliceTrack(
              trace,
              trackKey,
              params.tableName,
              params.ucpu,
              threads,
            );
          }
          return track;
        };

        return {
          render(ctx, params) {
            return getOrCreateTrack(params).render(ctx);
          },
          getHeight(params) {
            return getOrCreateTrack(params).getHeight();
          },
          getSliceVerticalBounds(depth, params) {
            return getOrCreateTrack(params).getSliceVerticalBounds(depth);
          },
          getTrackShellButtons(params) {
            return getOrCreateTrack(params).getTrackShellButtons();
          },
          onMouseMove(event, params) {
            getOrCreateTrack(params).onMouseMove(event);
          },
          onMouseClick(event, params) {
            return getOrCreateTrack(params).onMouseClick(event);
          },
          onMouseDoubleClick(event, params) {
            return getOrCreateTrack(params).onMouseDoubleClick(event);
          },
          onMouseOut(params) {
            getOrCreateTrack(params).onMouseOut();
          },
          renderTooltip(params) {
            return getOrCreateTrack(params).renderTooltip();
          },
          getSnapPoint(targetTime, thresholdPx, timescale, params) {
            return getOrCreateTrack(params).getSnapPoint(
              targetTime,
              thresholdPx,
              timescale,
            );
          },
          [Symbol.dispose]() {
            track?.[Symbol.dispose]();
          },
        };
      },
      async resolveEventBounds(eventId, params) {
        const res = await trace.engine.query(`
          SELECT ts, dur
          FROM ${params.tableName}
          WHERE id = ${eventId} AND ucpu = ${params.ucpu}
        `);
        const row = res.maybeFirstRow({ts: LONG, dur: LONG});
        if (row === undefined) return undefined;
        return {
          ts: Time.fromRaw(row.ts),
          dur: Duration.fromRaw(row.dur),
        };
      },
      async findAdjacentEvent(eventId, direction, params) {
        const windowFunc = direction === 'next' ? 'LEAD' : 'LAG';
        const res = await trace.engine.query(`
          WITH cte AS (
            SELECT
              id,
              ${windowFunc}(id) OVER (ORDER BY ts, id) AS adjacentId
            FROM ${params.tableName}
            WHERE ucpu = ${params.ucpu}
          )
          SELECT adjacentId FROM cte WHERE id = ${eventId}
        `);
        const adjacentId = res.maybeFirstRow({
          adjacentId: NUM_NULL,
        })?.adjacentId;
        return adjacentId ?? undefined;
      },
      detailsPanel() {
        return new SchedSliceDetailsPanel(trace, threads);
      },
    }),
  );
}

const MARGIN_TOP = 3;
const RECT_HEIGHT = 24;

const CPU_SLICE_SCHEMA = {
  id: NUM,
  ts: LONG,
  dur: LONG,
  utid: NUM,
  pid: LONG,
  priority: NUM,
  depth: NUM,
  ucpu: NUM,
} as const;

type CpuSliceRow = typeof CPU_SLICE_SCHEMA;

export function createCpuSliceTrack(
  trace: Trace,
  uri: string,
  tableName: string,
  ucpu: number,
  threads: ThreadMap,
): SliceTrack<CpuSliceRow> {
  return SliceTrack.create({
    trace,
    uri,
    rootTableName: 'sched_slice',

    dataset: () =>
      new SourceDataset({
        src: tableName,
        schema: CPU_SLICE_SCHEMA,
        filter: {
          col: 'ucpu',
          eq: ucpu,
        },
      }),

    sliceLayout: {
      padding: MARGIN_TOP,
      sliceHeight: RECT_HEIGHT,
    },

    getKey: () => SchedPlugin.taskColorModeSetting?.get(),

    colorizer(row) {
      if (SchedPlugin.taskColorModeSetting?.get() === 'priority') {
        return colorForPriority(row.priority);
      }
      const threadInfo = threads.get(row.utid);
      return colorForThread(threadInfo);
    },

    sliceName(row) {
      const threadInfo = threads.get(row.utid);
      if (!threadInfo) {
        return `[utid:${row.utid}]`;
      }
      if (threadInfo.pid !== undefined && threadInfo.pid !== 0n) {
        let procName = threadInfo.procName ?? '';
        if (procName.startsWith('/')) {
          procName = procName.substring(procName.lastIndexOf('/') + 1);
        }
        return `${procName} [${threadInfo.pid}]`;
      }
      return `${threadInfo.threadName} [${threadInfo.tid}]`;
    },

    sliceSubtitle(row) {
      const threadInfo = threads.get(row.utid);
      const isRealtime = row.priority < 100;
      if (!threadInfo) {
        return isRealtime ? '(RT)' : '';
      }
      if (threadInfo.pid !== undefined && threadInfo.pid !== 0n) {
        const suffix = isRealtime ? ' (RT)' : '';
        return `${threadInfo.threadName} [${threadInfo.tid}]${suffix}`;
      }
      return isRealtime ? '(RT)' : '';
    },

    slicePattern(row) {
      return row.priority < 100 ? RECT_PATTERN_HATCHED : 0;
    },

    onUpdatedSlices(slices) {
      const timeline = trace.timeline;
      const hoveredUtid = timeline.hoveredUtid;
      const hoveredPid = timeline.hoveredPid;
      const isHovering = hoveredUtid !== undefined;
      const n = slices.length;
      const variants = new Array<ColorVariant>(n);

      for (let i = 0; i < n; ++i) {
        const row = slices[i]!.row;
        const isThreadHovered = hoveredUtid === row.utid;
        const isProcessHovered = hoveredPid === row.pid;

        if (isHovering && !isThreadHovered) {
          variants[i] = isProcessHovered
            ? ColorVariant.VARIANT
            : ColorVariant.DISABLED;
        } else {
          variants[i] = ColorVariant.BASE;
        }
      }
      return variants;
    },

    onSliceOver({slice}) {
      const threadInfo = threads.get(slice.row.utid);
      trace.timeline.hoveredUtid = slice.row.utid;
      trace.timeline.hoveredPid = threadInfo?.pid;
    },

    onSliceOut() {
      trace.timeline.hoveredUtid = undefined;
      trace.timeline.hoveredPid = undefined;
    },

    tooltip(slice) {
      const threadInfo = threads.get(slice.row.utid);
      if (!threadInfo) {
        return undefined;
      }

      const tidText = `T: ${threadInfo.threadName} [${threadInfo.tid}]`;
      const countDiv =
        slice.count > 1 && m('div', `and ${slice.count - 1} other events`);

      if (threadInfo.pid !== undefined) {
        const pidText = `P: ${threadInfo.procName} [${threadInfo.pid}]`;
        return m('.tooltip', [m('div', pidText), m('div', tidText), countDiv]);
      }
      return m('.tooltip', tidText, countDiv);
    },

    detailsPanel() {
      return new SchedSliceDetailsPanel(trace, threads);
    },
  });
}
