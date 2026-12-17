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

import m from 'mithril';
import {z} from 'zod';
import {sqliteString} from '../../base/string_utils';
import {Duration, type duration, Time} from '../../base/time';
import {SliceTrack, renderTooltip} from '../../components/tracks/slice_track';
import {DurationWidget} from '../../components/widgets/duration';
import {Timestamp} from '../../components/widgets/timestamp';
import type {TrackEventDetailsPanel} from '../../public/details_panel';
import type {Trace} from '../../public/trace';
import {
  defineTrackComponent,
  defineTrackRendererId,
  type TrackComponentInstance,
} from '../../public/track';
import {SourceDataset} from '../../trace_processor/dataset';
import {LONG, NUM, NUM_NULL, STR} from '../../trace_processor/query_result';
import {DetailsShell} from '../../widgets/details_shell';
import {GridLayout} from '../../widgets/grid_layout';
import {Section} from '../../widgets/section';
import {Tree, TreeNode} from '../../widgets/tree';

export const LOADLINE2_BREAKDOWN_TRACK_PARAMS_SCHEMA = z.object({
  src: z.string(),
  metric: z.enum(['visual', 'interactive']),
  description: z.string().optional(),
});

export type LoadLine2BreakdownTrackParams = z.infer<
  typeof LOADLINE2_BREAKDOWN_TRACK_PARAMS_SCHEMA
>;

export const LOADLINE2_BREAKDOWN_TRACK_RENDERER = defineTrackRendererId(
  'org.chromium.LoadLine2.BreakdownTrack',
  LOADLINE2_BREAKDOWN_TRACK_PARAMS_SCHEMA,
);

interface BreakdownRow {
  readonly id: number;
  readonly ts: bigint;
  readonly dur: bigint;
  readonly depth: number;
  readonly name: string;
  readonly page: string;
  readonly stage_category: string;
  readonly details: string;
}

interface StageBreakdownItem {
  readonly label: string;
  readonly dur: duration;
  readonly percentage?: number;
}

const BREAKDOWN_SCHEMA = {
  id: NUM,
  ts: LONG,
  dur: LONG,
  depth: NUM,
  name: STR,
  page: STR,
  stage_category: STR,
  details: STR,
};

function createBreakdownDetailsPanel(
  trace: Trace,
  src: string,
  metric: 'visual' | 'interactive',
  eventId: number,
  initialRow?: BreakdownRow,
): TrackEventDetailsPanel {
  let row: BreakdownRow | undefined = initialRow;
  let stageBreakdownItems: StageBreakdownItem[] = [];

  return {
    load: async () => {
      if (row === undefined) {
        const res = await trace.engine.query(`
          SELECT id, ts, dur, depth, name, page, stage_category, details
          FROM ${src}
          WHERE id = ${eventId}
        `);
        const first = res.maybeFirstRow(BREAKDOWN_SCHEMA);
        if (first === undefined) return;
        row = {
          id: first.id,
          ts: first.ts,
          dur: first.dur,
          depth: first.depth,
          name: first.name,
          page: first.page,
          stage_category: first.stage_category,
          details: first.details,
        };
      }
      if (row.stage_category !== 'top_stage') {
        return;
      }
      if (row.name === 'renderer') {
        const res = await trace.engine.query(`
          SELECT subsystem, dur, percentage
          FROM chrome_loadline2_renderer_breakdown
          WHERE page = ${sqliteString(row.page)} AND metric = '${metric}'
          ORDER BY dur DESC, subsystem;
        `);
        const items: StageBreakdownItem[] = [];
        for (
          const it = res.iter({
            subsystem: STR,
            dur: LONG,
            percentage: NUM,
          });
          it.valid();
          it.next()
        ) {
          items.push({
            label: it.subsystem,
            dur: Duration.fromRaw(it.dur),
            percentage: it.percentage,
          });
        }
        stageBreakdownItems = items;
      } else if (row.name === 'presentation') {
        const res = await trace.engine.query(`
          SELECT stage, dur
          FROM chrome_loadline2_presentation_breakdown
          WHERE page = ${sqliteString(row.page)}
            AND metric = '${metric}'
            AND stage_depth = 1
          ORDER BY ts, id;
        `);
        const items: StageBreakdownItem[] = [];
        for (
          const it = res.iter({stage: STR, dur: LONG});
          it.valid();
          it.next()
        ) {
          items.push({label: it.stage, dur: Duration.fromRaw(it.dur)});
        }
        stageBreakdownItems = items;
      }
    },
    render: () => {
      if (row === undefined) {
        return undefined;
      }
      const breakdownItems =
        stageBreakdownItems.length > 0
          ? stageBreakdownItems.map((item) =>
              m(TreeNode, {
                left: item.label,
                right:
                  item.percentage !== undefined
                    ? m(
                        'span',
                        m(DurationWidget, {trace, dur: item.dur}),
                        ` (${item.percentage.toFixed(1)}%)`,
                      )
                    : m(DurationWidget, {trace, dur: item.dur}),
              }),
            )
          : [m(TreeNode, {left: 'Summary', right: row.details})];

      return m(
        DetailsShell,
        {
          title: 'LoadLine 2 Breakdown Slice',
          description: `${row.page} • ${row.name}`,
        },
        m(
          GridLayout,
          m(
            Section,
            {title: 'Stage Details'},
            m(Tree, [
              m(TreeNode, {left: 'Name', right: row.name}),
              m(TreeNode, {left: 'Page', right: row.page}),
              m(TreeNode, {left: 'Category', right: row.stage_category}),
              m(TreeNode, {
                left: 'Start time',
                right: m(Timestamp, {trace, ts: Time.fromRaw(row.ts)}),
              }),
              m(TreeNode, {
                left: 'Duration',
                right: m(DurationWidget, {
                  trace,
                  dur: Duration.fromRaw(row.dur),
                }),
              }),
              m(TreeNode, {left: 'Depth', right: row.depth}),
            ]),
          ),
          m(
            Section,
            {title: 'Critical Path Breakdown'},
            m(Tree, breakdownItems),
          ),
        ),
      );
    },
  };
}

export function registerLoadLine2BreakdownTrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(LOADLINE2_BREAKDOWN_TRACK_RENDERER.id) !==
    undefined
  ) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<LoadLine2BreakdownTrackParams>({
      id: LOADLINE2_BREAKDOWN_TRACK_RENDERER.id,
      schema: LOADLINE2_BREAKDOWN_TRACK_PARAMS_SCHEMA,
      description: (params) => params.description,
      createInstance: ({
        trackKey,
      }): TrackComponentInstance<LoadLine2BreakdownTrackParams> => {
        let currentParams: LoadLine2BreakdownTrackParams | undefined;

        const sliceTrack = SliceTrack.create({
          trace,
          uri: trackKey,
          initialMaxDepth: 4,
          dataset: () =>
            new SourceDataset({
              src: currentParams?.src ?? '',
              schema: BREAKDOWN_SCHEMA,
            }),
          tooltip: (slice) =>
            renderTooltip(trace, slice, {
              extras: m('div', slice.row.details.replaceAll('\n', ', ')),
            }),
          detailsPanel: (row) =>
            createBreakdownDetailsPanel(
              trace,
              currentParams?.src ?? '',
              currentParams?.metric ?? 'visual',
              row.id,
              row,
            ),
        });

        return {
          render(ctx, params) {
            currentParams = params;
            return sliceTrack.render(ctx);
          },
          getHeight(_params) {
            return sliceTrack.getHeight();
          },
          getSliceVerticalBounds(depth, _params) {
            return sliceTrack.getSliceVerticalBounds(depth);
          },
          getTrackShellButtons(_params) {
            return sliceTrack.getTrackShellButtons();
          },
          onMouseMove(event, params) {
            currentParams = params;
            sliceTrack.onMouseMove(event);
          },
          onMouseClick(event, params) {
            currentParams = params;
            return sliceTrack.onMouseClick(event);
          },
          onMouseDoubleClick(event, params) {
            currentParams = params;
            return sliceTrack.onMouseDoubleClick(event);
          },
          onMouseOut(params) {
            currentParams = params;
            sliceTrack.onMouseOut();
          },
          renderTooltip(params) {
            currentParams = params;
            return sliceTrack.renderTooltip();
          },
          getSnapPoint(targetTime, thresholdPx, timescale, params) {
            currentParams = params;
            return sliceTrack.getSnapPoint(targetTime, thresholdPx, timescale);
          },
          [Symbol.dispose]() {
            sliceTrack[Symbol.dispose]();
          },
        };
      },
      async resolveEventBounds(eventId, params) {
        const res = await trace.engine.query(`
          SELECT ts, dur
          FROM ${params.src}
          WHERE id = ${eventId}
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
            FROM ${params.src}
          )
          SELECT adjacentId FROM cte WHERE id = ${eventId}
        `);
        const adjacentId = res.maybeFirstRow({
          adjacentId: NUM_NULL,
        })?.adjacentId;
        return adjacentId ?? undefined;
      },
      detailsPanel(sel, params) {
        return createBreakdownDetailsPanel(
          trace,
          params.src,
          params.metric,
          sel.eventId,
        );
      },
    }),
  );
}
