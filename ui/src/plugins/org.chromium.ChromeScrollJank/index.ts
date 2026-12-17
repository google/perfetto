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
import {AsyncLazy} from '../../base/async_lazy';
import {ThreadSliceDetailsPanel} from '../../components/details/thread_slice_details_tab';
import {
  QUERY_SLICE_TRACK_RENDERER,
  registerQuerySliceTrackRenderer,
} from '../../components/tracks/query_slice_track';
import type {TrackEventDetailsPanel} from '../../public/details_panel';
import type {PerfettoPlugin} from '../../public/plugin';
import type {Trace} from '../../public/trace';
import {TrackNode} from '../../public/workspace';
import {LONG} from '../../trace_processor/query_result';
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
import {ScrollDetailsPanel} from './scroll_details_panel';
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
  EVENT_LATENCY_TRACK,
  SCROLL_TIMELINE_TRACK,
  SCROLL_TIMELINE_V4_TRACK,
} from './tracks';

const TOP_LEVEL_SCROLL_SQL = `
  SELECT
    ROW_NUMBER() OVER (ORDER BY ts) AS id,
    id AS rawId,
    printf("Scroll %s", CAST(id AS STRING)) AS name,
    ts,
    dur
  FROM chrome_scrolls
  -- If the scroll has started before the trace started, we won't have
  -- an id for it, so skip it to ensure that we can show the remaining
  -- traces.
  WHERE id IS NOT NULL
`;

class TopLevelScrollDetailsPanel implements TrackEventDetailsPanel {
  private inner?: ScrollDetailsPanel;

  constructor(
    private readonly trace: Trace,
    private readonly eventId: number,
  ) {}

  async load(): Promise<void> {
    const res = await this.trace.engine.query(`
      SELECT rawId
      FROM (${TOP_LEVEL_SCROLL_SQL})
      WHERE id = ${this.eventId}
    `);
    const rawId =
      res.maybeFirstRow({rawId: LONG})?.rawId ?? BigInt(this.eventId);
    this.inner = new ScrollDetailsPanel(this.trace, rawId);
    await this.inner.load();
  }

  render() {
    return this.inner?.render();
  }
}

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

export default class implements PerfettoPlugin {
  static readonly id = 'org.chromium.ChromeScrollJank';
  static readonly dependencies = [SqlModulesPlugin];

  async onTraceLoad(ctx: Trace): Promise<void> {
    registerQuerySliceTrackRenderer(ctx);
    registerEventLatencyTrackRenderer(ctx);
    registerScrollJankV3TrackRenderer(ctx);
    registerScrollTimelineTrackRenderer(ctx);
    registerScrollTimelineV4TrackRenderer(ctx);
    registerFlatColoredDurationTrackRenderer(ctx);
    registerFrameTimelineTrackRenderer(ctx);

    const topLevelScrollTrackKeys = new Set<string>();
    ctx.selection.registerTrackEventDetailsPanel({
      id: 'org.chromium.ChromeScrollJank.TopLevelScrollDetails',
      name: 'Scroll Details',
      priority: 10,
      create(sel, node) {
        if (!topLevelScrollTrackKeys.has(node.key)) return undefined;
        return new TopLevelScrollDetailsPanel(ctx, sel.eventId);
      },
    });

    const scrollUpdateStepTrackKeys = new Set<string>();
    ctx.selection.registerTrackEventDetailsPanel({
      id: 'org.chromium.ChromeScrollJank.ScrollUpdateStepDetails',
      name: 'Slice Details',
      priority: 10,
      create(_sel, node) {
        if (!scrollUpdateStepTrackKeys.has(node.key)) return undefined;
        return new ThreadSliceDetailsPanel(ctx);
      },
    });

    const group = new TrackNode({
      name: 'Chrome Scroll Jank',
      sortOrder: -30,
      isSummary: true,
    });
    await this.addTopLevelScrollTrack(ctx, group, topLevelScrollTrackKeys);
    await this.addEventLatencyTrack(ctx, group);
    await this.addScrollJankV3ScrollTrack(ctx, group);
    await ScrollJankCauseMap.initialize(ctx.engine);
    await this.addScrollTimelineTrack(ctx, group);
    await this.addScrollTimelineV4Track(ctx, group);
    await this.addVsyncTracks(ctx, group, scrollUpdateStepTrackKeys);
    this.registerShowFrameTimelinesCommand(ctx, group);
    ctx.defaultWorkspace.addChildInOrder(group);
    group.expand();
  }

  private async addTopLevelScrollTrack(
    ctx: Trace,
    group: TrackNode,
    trackKeys: Set<string>,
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
      renderer: QUERY_SLICE_TRACK_RENDERER.bind({
        sqlSource: TOP_LEVEL_SCROLL_SQL,
        hasId: true,
        modules: ['chrome.chrome_scrolls'],
      }),
    });
    trackKeys.add(track.key);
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

  private async addVsyncTracks(
    ctx: Trace,
    group: TrackNode,
    scrollUpdateStepTrackKeys: Set<string>,
  ) {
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
        const track = new TrackNode({
          uri,
          name: step.name,
          renderer: QUERY_SLICE_TRACK_RENDERER.bind({
            sqlSource: buildScrollUpdateStepSql(step.column, step.name),
            hasId: true,
          }),
        });
        scrollUpdateStepTrackKeys.add(track.key);
        group.addChildInOrder(track);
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
