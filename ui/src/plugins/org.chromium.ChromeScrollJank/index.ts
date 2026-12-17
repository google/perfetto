// Copyright (C) 2022 The Android Open Source Project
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
import {v4} from 'uuid';
import {z} from 'zod';
import {AsyncLazy} from '../../base/async_lazy';
import {Duration, Time} from '../../base/time';
import {ThreadSliceDetailsPanel} from '../../components/details/thread_slice_details_tab';
import {QUERY_SLICE_TRACK_RENDERER} from '../../components/tracks/query_slice_track';
import {SliceTrack} from '../../components/tracks/slice_track';
import type {PerfettoPlugin} from '../../public/plugin';
import type {Trace} from '../../public/trace';
import {
  defineTrackComponent,
  defineTrackRendererId,
  type TrackComponentInstance,
} from '../../public/track';
import {TrackNode} from '../../public/workspace';
import {SourceDataset} from '../../trace_processor/dataset';
import {
  LONG,
  LONG_NULL,
  NUM,
  NUM_NULL,
  STR,
} from '../../trace_processor/query_result';
import {escapeQuery} from '../../trace_processor/query_utils';
import {showModal} from '../../widgets/modal';
import SqlModulesPlugin from '../dev.perfetto.SqlModules';
import {createEventLatencyModel} from './event_latency_model';
import {
  EVENT_LATENCY_TRACK_RENDERER,
  registerEventLatencyTrackRenderer,
} from './event_latency_track';
import {
  FLAT_COLORED_DURATION_TRACK_RENDERER,
  registerFlatColoredDurationTrackRenderer,
} from './flat_colored_duration_track';
import {
  createFrameTimelineModel,
  type FrameTimelineModel,
} from './frame_timeline_model';
import {
  FRAME_TIMELINE_TRACK_RENDERER,
  registerFrameTimelineTrackRenderer,
} from './frame_timeline_track';
import {ScrollJankCauseMap} from './scroll_jank_cause_map';
import {
  registerScrollJankV3TrackRenderer,
  SCROLL_JANK_V3_TRACK_RENDERER,
} from './scroll_jank_v3_track';
import {createScrollTimelineModel} from './scroll_timeline_model';
import {
  registerScrollTimelineTrackRenderer,
  SCROLL_TIMELINE_TRACK_RENDERER,
} from './scroll_timeline_track';
import {createScrollTimelineV4Model} from './scroll_timeline_v4_model';
import {
  registerScrollTimelineV4TrackRenderer,
  SCROLL_TIMELINE_V4_TRACK_RENDERER,
} from './scroll_timeline_v4_track';
import {
  registerTopLevelScrollTrackRenderer,
  TOP_LEVEL_SCROLL_TRACK_RENDERER,
} from './scroll_track';
import {
  EVENT_LATENCY_TRACK,
  SCROLL_TIMELINE_TRACK,
  SCROLL_TIMELINE_V4_TRACK,
} from './tracks';

export const SCROLL_UPDATE_STEP_TRACK_PARAMS_SCHEMA = z.object({
  column: z.string(),
  stepName: z.string(),
});

export type ScrollUpdateStepTrackParams = z.infer<
  typeof SCROLL_UPDATE_STEP_TRACK_PARAMS_SCHEMA
>;

export const SCROLL_UPDATE_STEP_TRACK_RENDERER = defineTrackRendererId(
  'org.chromium.ChromeScrollJank.ScrollUpdateStepTrack',
  SCROLL_UPDATE_STEP_TRACK_PARAMS_SCHEMA,
);

function buildScrollUpdateStepSql(column: string, stepName: string): string {
  return `
    WITH slice_ids AS MATERIALIZED (
      SELECT DISTINCT ${column} AS slice_id
      FROM chrome_scroll_update_info
      WHERE ${column} IS NOT NULL
    )
    SELECT
      slice.id,
      slice.ts,
      slice.dur,
      ${escapeQuery(stepName)} AS name
    FROM slice_ids
    JOIN slice USING (slice_id)
  `;
}

function registerScrollUpdateStepTrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(SCROLL_UPDATE_STEP_TRACK_RENDERER.id) !==
    undefined
  ) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<ScrollUpdateStepTrackParams>({
      id: SCROLL_UPDATE_STEP_TRACK_RENDERER.id,
      schema: SCROLL_UPDATE_STEP_TRACK_PARAMS_SCHEMA,
      createInstance: ({
        trackKey,
      }): TrackComponentInstance<ScrollUpdateStepTrackParams> => {
        let currentParams: ScrollUpdateStepTrackParams | undefined;

        const sliceTrack = SliceTrack.create({
          trace,
          uri: trackKey,
          dataset: () =>
            new SourceDataset({
              schema: {
                id: NUM,
                ts: LONG,
                dur: LONG_NULL,
                name: STR,
              },
              src:
                currentParams !== undefined
                  ? buildScrollUpdateStepSql(
                      currentParams.column,
                      currentParams.stepName,
                    )
                  : 'SELECT 0 AS id, 0 AS ts, 0 AS dur, "" AS name WHERE 0',
            }),
          detailsPanel: () => new ThreadSliceDetailsPanel(trace),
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
          FROM (${buildScrollUpdateStepSql(params.column, params.stepName)})
          WHERE id = ${eventId}
        `);
        const row = res.maybeFirstRow({ts: LONG, dur: LONG_NULL});
        if (row === undefined) return undefined;
        return {
          ts: Time.fromRaw(row.ts),
          dur: row.dur !== null ? Duration.fromRaw(row.dur) : Duration.ZERO,
        };
      },
      async findAdjacentEvent(eventId, direction, params) {
        const windowFunc = direction === 'next' ? 'LEAD' : 'LAG';
        const res = await trace.engine.query(`
          WITH cte AS (
            SELECT
              id,
              ${windowFunc}(id) OVER (ORDER BY ts, id) AS adjacentId
            FROM (${buildScrollUpdateStepSql(params.column, params.stepName)})
          )
          SELECT adjacentId FROM cte WHERE id = ${eventId}
        `);
        const adjacentId = res.maybeFirstRow({
          adjacentId: NUM_NULL,
        })?.adjacentId;
        return adjacentId ?? undefined;
      },
      detailsPanel() {
        return new ThreadSliceDetailsPanel(trace);
      },
    }),
  );
}

export default class implements PerfettoPlugin {
  static readonly id = 'org.chromium.ChromeScrollJank';
  static readonly dependencies = [SqlModulesPlugin];

  async onTraceLoad(ctx: Trace): Promise<void> {
    registerTopLevelScrollTrackRenderer(ctx);
    registerEventLatencyTrackRenderer(ctx);
    registerScrollJankV3TrackRenderer(ctx);
    registerScrollTimelineTrackRenderer(ctx);
    registerScrollTimelineV4TrackRenderer(ctx);
    registerFlatColoredDurationTrackRenderer(ctx);
    registerScrollUpdateStepTrackRenderer(ctx);
    registerFrameTimelineTrackRenderer(ctx);

    const group = new TrackNode({
      name: 'Chrome Scroll Jank',
      sortOrder: -30,
      isSummary: true,
    });
    await this.addTopLevelScrollTrack(ctx, group);
    await this.addEventLatencyTrack(ctx, group);
    await this.addScrollJankV3ScrollTrack(ctx, group);
    await ScrollJankCauseMap.initialize(ctx.engine);
    await this.addScrollTimelineTrack(ctx, group);
    await this.addScrollTimelineV4Track(ctx, group);
    await this.addVsyncTracks(ctx, group);
    this.registerShowFrameTimelinesCommand(ctx, group);
    ctx.defaultWorkspace.addChildInOrder(group);
    group.expand();
  }

  private async addTopLevelScrollTrack(
    ctx: Trace,
    group: TrackNode,
  ): Promise<void> {
    await ctx.engine.query(`
      INCLUDE PERFETTO MODULE chrome.chrome_scrolls;
      INCLUDE PERFETTO MODULE chrome.scroll_jank.scroll_offsets;
      INCLUDE PERFETTO MODULE chrome.event_latency;
    `);

    const uri = 'org.chromium.ChromeScrollJank#toplevelScrolls';
    const title = 'Chrome Scrolls';

    const track = new TrackNode({
      uri,
      name: title,
      renderer: TOP_LEVEL_SCROLL_TRACK_RENDERER.bind({}),
    });
    group.addChildInOrder(track);
  }

  private async addEventLatencyTrack(
    ctx: Trace,
    group: TrackNode,
  ): Promise<void> {
    await createEventLatencyModel(ctx.engine);

    const track = new TrackNode({
      uri: EVENT_LATENCY_TRACK.uri,
      name: EVENT_LATENCY_TRACK.name,
      renderer: EVENT_LATENCY_TRACK_RENDERER.bind({}),
    });
    group.addChildInOrder(track);
  }

  private async addScrollJankV3ScrollTrack(
    ctx: Trace,
    group: TrackNode,
  ): Promise<void> {
    await ctx.engine.query(
      `INCLUDE PERFETTO MODULE chrome.scroll_jank.scroll_jank_intervals`,
    );

    const uri = 'org.chromium.ChromeScrollJank#scrollJankV3';
    const title = 'Chrome Scroll Janks';

    const track = new TrackNode({
      uri,
      name: title,
      renderer: SCROLL_JANK_V3_TRACK_RENDERER.bind({}),
    });
    group.addChildInOrder(track);
  }

  private async addScrollTimelineTrack(
    ctx: Trace,
    group: TrackNode,
  ): Promise<void> {
    await createScrollTimelineModel(ctx.engine);

    const track = new TrackNode({
      uri: SCROLL_TIMELINE_TRACK.uri,
      name: SCROLL_TIMELINE_TRACK.name,
      renderer: SCROLL_TIMELINE_TRACK_RENDERER.bind({}),
    });
    group.addChildInOrder(track);
  }

  private async addScrollTimelineV4Track(
    ctx: Trace,
    group: TrackNode,
  ): Promise<void> {
    await createScrollTimelineV4Model(ctx.engine);

    const track = new TrackNode({
      uri: SCROLL_TIMELINE_V4_TRACK.uri,
      name: SCROLL_TIMELINE_V4_TRACK.name,
      renderer: SCROLL_TIMELINE_V4_TRACK_RENDERER.bind({}),
    });
    group.addChildInOrder(track);
  }

  private async addVsyncTracks(ctx: Trace, group: TrackNode) {
    const vsyncTable = '_chrome_scroll_jank_plugin_vsyncs';
    await ctx.engine.query(`
      INCLUDE PERFETTO MODULE chrome.chrome_scrolls;

      CREATE PERFETTO TABLE ${vsyncTable} AS
      SELECT
        id,
        ts,
        dur,
        track_id,
        name
      FROM slice
      WHERE name = 'Extend_VSync'`);

    {
      // Add a track for the VSync slices.
      const uri = 'org.chromium.ChromeScrollJank#ChromeVsync';
      group.addChildInOrder(
        new TrackNode({
          uri,
          name: 'Chrome VSync',
          renderer: QUERY_SLICE_TRACK_RENDERER.bind({
            sqlSource: vsyncTable,
            hasId: true,
          }),
        }),
      );
    }

    {
      // Add a track which tracks the differences between VSyncs.
      const uri = 'org.chromium.ChromeScrollJank#ChromeVsyncDelta';
      group.addChildInOrder(
        new TrackNode({
          uri,
          name: 'Chrome VSync delta',
          renderer: FLAT_COLORED_DURATION_TRACK_RENDERER.bind({
            sqlSrc: `(SELECT id, ts, LEAD(ts) OVER (ORDER BY ts) - ts as dur FROM ${vsyncTable})`,
          }),
        }),
      );
    }

    {
      // Add a track which tracks the differences between inputs.
      const uri = 'org.chromium.ChromeScrollJank#ChromeInputDelta';
      group.addChildInOrder(
        new TrackNode({
          uri,
          name: 'Chrome input delta',
          renderer: FLAT_COLORED_DURATION_TRACK_RENDERER.bind({
            sqlSrc: `(SELECT
          ROW_NUMBER() OVER () AS id,
          generation_ts AS ts,
          LEAD(generation_ts) OVER (ORDER BY generation_ts) - generation_ts as dur
        FROM chrome_scroll_update_info
        WHERE generation_ts IS NOT NULL)`,
          }),
        }),
      );
    }

    {
      const steps = [
        {
          column: 'scroll_update_created_slice_id',
          name: 'Step: send event (UI, ScrollUpdate)',
        },
        {
          column: 'compositor_dispatch_slice_id',
          name: 'Step: compositor dispatch (ScrollUpdate)',
        },
        {
          column: 'compositor_resample_slice_id',
          name: 'Step: resample input',
        },
        {
          column: 'compositor_generate_compositor_frame_slice_id',
          name: 'Step: generate frame (compositor)',
        },
        {
          column: 'viz_receive_compositor_frame_slice_id',
          name: 'Step: receive frame (viz)',
        },
      ];

      for (const step of steps) {
        const uri = `org.chromium.ChromeScrollJank#chrome_scroll_update_info.${step.column}`;
        group.addChildInOrder(
          new TrackNode({
            uri,
            name: step.name,
            renderer: SCROLL_UPDATE_STEP_TRACK_RENDERER.bind({
              column: step.column,
              stepName: step.name,
            }),
          }),
        );
      }
    }
  }

  private registerShowFrameTimelinesCommand(ctx: Trace, group: TrackNode) {
    const model = new AsyncLazy<FrameTimelineModel>();
    ctx.commands.registerCommand({
      id: 'org.chromium.ChromeScrollJank#showFrameTimelines',
      name: 'Chrome Scroll Jank: Show frame timelines',
      callback: async () => {
        const result = await model.getOrCreate(() =>
          createFrameTimelineModel({
            engine: ctx.engine,
            tableName: 'org_chromium_ChromeScrollJank_frame_timelines',
          }),
        );
        if (!result.ok) {
          await showModal({
            title: 'Failed to create frame timelines track',
            icon: 'warning',
            content: m('p', result.error),
            buttons: [{text: 'OK', primary: true}],
          });
          return;
        }

        if (!result.value.hasFrameTimelines) {
          await showModal({
            title: "The trace doesn't contain any frame timelines",
            icon: 'warning',
            content: m(
              'p',
              'Please make sure that the "viz" Chrome browser tracing ' +
                'category is enabled.',
            ),
            buttons: [{text: 'OK', primary: true}],
          });
          // Don't return early. There might still be some value in visualizing
          // the frame time.
        }

        const uri = `org.chromium.ChromeScrollJank#frameTimelines_${v4()}`;
        const node = new TrackNode({
          uri,
          name: 'Frame timelines',
          removable: true,
          renderer: FRAME_TIMELINE_TRACK_RENDERER.bind({
            tableName: result.value.tableName,
          }),
        });
        group.addChildInOrder(node);
        ctx.scrollTo({track: {uri: node.key, expandGroup: true}});
      },
    });
  }
}
