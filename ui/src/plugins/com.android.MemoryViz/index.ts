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

import {z} from 'zod';
import type {PerfettoPlugin} from '../../public/plugin';
import type {Trace} from '../../public/trace';
import {
  defineTrackComponent,
  defineTrackRendererId,
  PROCESS_FACET,
  TRACK_KIND_FACET,
  type TrackComponentInstance,
} from '../../public/track';
import {TrackNode} from '../../public/workspace';
import {QUERY_COUNTER_TRACK_RENDERER} from '../../components/tracks/query_counter_track';
import {QUERY_SLICE_TRACK_RENDERER} from '../../components/tracks/query_slice_track';
import {SliceTrack} from '../../components/tracks/slice_track';
import {
  BreakdownTrackAggType,
  BreakdownTracks,
} from '../../components/tracks/breakdown_tracks';
import {getTimeSpanOfSelectionOrVisibleWindow} from '../../public/utils';
import {Duration, Time, type TimeSpan} from '../../base/time';
import {SourceDataset} from '../../trace_processor/dataset';
import {LONG, NUM, STR} from '../../trace_processor/query_result';
import {
  createPerfettoTable,
  sqlValueToSqliteString,
} from '../../trace_processor/sql_utils';
import {HSLColor} from '../../base/color';
import {createAggregationTab} from '../../components/aggregation_adapter';
import {makeColorScheme} from '../../components/colorizer';
import StandardGroupsPlugin from '../dev.perfetto.StandardGroups';
import {
  LMK_TRACK_FACET,
  LMK_TRACK_KIND,
  LmkSelectionAggregator,
} from './lmk_selection_aggregator';

const KSWAPD_COLOR = makeColorScheme(new HSLColor('#2196F3')); // Blue 500

export const KSWAPD_TRACK_PARAMS_SCHEMA = z.object({
  tableName: z.string(),
});

export type KswapdTrackParams = z.infer<typeof KSWAPD_TRACK_PARAMS_SCHEMA>;

export const KSWAPD_TRACK_RENDERER = defineTrackRendererId(
  'com.android.MemoryVizKswapdTrack',
  KSWAPD_TRACK_PARAMS_SCHEMA,
);

function registerKswapdTrackRenderer(trace: Trace): void {
  if (trace.tracks.getTrackRenderer(KSWAPD_TRACK_RENDERER.id) !== undefined) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<KswapdTrackParams>({
      id: KSWAPD_TRACK_RENDERER.id,
      schema: KSWAPD_TRACK_PARAMS_SCHEMA,
      description:
        'Shows when the background page reclaim daemon (kswapd) is running on a CPU. ',
      createInstance: ({
        trackKey,
      }): TrackComponentInstance<KswapdTrackParams> => {
        let currentParams: KswapdTrackParams | undefined;

        const sliceTrack = SliceTrack.create({
          trace,
          uri: trackKey,
          dataset: () =>
            new SourceDataset({
              src: currentParams?.tableName ?? 'memory_viz_kswapd',
              schema: {id: NUM, ts: LONG, dur: LONG, name: STR},
            }),
          colorizer: () => KSWAPD_COLOR,
        });

        return {
          render(ctx, params) {
            currentParams = params;
            return sliceTrack.render(ctx);
          },
          getHeight: () => sliceTrack.getHeight(),
          getSliceVerticalBounds: (depth) =>
            sliceTrack.getSliceVerticalBounds(depth),
          getTrackShellButtons: () => sliceTrack.getTrackShellButtons(),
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
          [Symbol.dispose]: () => sliceTrack[Symbol.dispose](),
        };
      },
      async resolveEventBounds(eventId, params) {
        const res = await trace.engine.query(`
          SELECT ts, dur FROM ${params.tableName} WHERE id = ${eventId}
        `);
        const row = res.maybeFirstRow({ts: LONG, dur: LONG});
        if (row === undefined) return undefined;
        return {
          ts: Time.fromRaw(row.ts),
          dur: Duration.fromRaw(row.dur),
        };
      },
    }),
  );
}

export default class MemoryViz implements PerfettoPlugin {
  static readonly id = 'com.android.MemoryViz';
  static readonly dependencies = [StandardGroupsPlugin];

  async onTraceLoad(ctx: Trace): Promise<void> {
    if (!(await MemoryViz.isAndroidTrace(ctx))) return;

    await ctx.engine.query(`
      INCLUDE PERFETTO MODULE intervals.overlap;
      INCLUDE PERFETTO MODULE slices.with_context;
      INCLUDE PERFETTO MODULE android.memory.lmk;
    `);

    const tracks = await Promise.all([
      this.createKswapdTrack(ctx),
      this.createDirectReclaimTracks(ctx),
      this.createMemcgReclaimTracks(ctx),
      this.createLmkTracks(ctx),
    ]);

    const activeTracks = tracks.filter((t) => t !== undefined);
    if (activeTracks.length > 0) {
      const memoryGroup = ctx.plugins
        .getPlugin(StandardGroupsPlugin)
        .getOrCreateStandardGroup(ctx.defaultWorkspace, 'MEMORY');
      for (const track of activeTracks) {
        memoryGroup.addChildInOrder(track);
      }
    }

    ctx.commands.registerCommand({
      id: `com.android.visualizeMemory`,
      name: 'Memory: Visualize (over selection)',
      callback: async () => {
        await ctx.engine.query(`
          INCLUDE PERFETTO MODULE intervals.intersect;
          INCLUDE PERFETTO MODULE android.memory.memory_breakdown;
        `);
        const window = await getTimeSpanOfSelectionOrVisibleWindow(ctx);

        const tracks = [
          ['mem.rss.file', 'RSS File'],
          ['mem.rss.shmem', 'RSS Shmem'],
          ['mem.dmabuf_rss', 'DMA buffer RSS'],
          ['mem.heap', 'Heap Size'],
          ['mem.locked', 'Locked Memory'],
          ['GPU Memory', 'GPU Memory'],
        ];

        const trackPromises: Promise<TrackNode | undefined>[] = [
          this.createRssAnonSwapTrack(ctx, window),
        ];
        trackPromises.push(
          ...tracks.map(([trackName, displayName]) =>
            this.createBreakdownTrack(ctx, window, trackName!, displayName!),
          ),
        );
        const createdTracks = await Promise.all(trackPromises);

        for (const track of createdTracks) {
          if (track) {
            ctx.defaultWorkspace.pinnedTracksNode.addChildLast(track);
          }
        }
      },
    });
  }

  private static async isAndroidTrace(ctx: Trace): Promise<boolean> {
    const result = await ctx.engine.query(`
      SELECT 1 FROM process WHERE name = 'system_server' LIMIT 1
    `);
    return result.numRows() > 0;
  }

  private async createKswapdTrack(ctx: Trace): Promise<TrackNode | undefined> {
    const tableName = 'memory_viz_kswapd';
    await createPerfettoTable({
      engine: ctx.engine,
      name: tableName,
      as: `
        SELECT
          row_number() OVER (ORDER BY ts) AS id,
          ts,
          dur,
          thread.name AS name
        FROM sched
        JOIN thread USING (utid)
        WHERE thread.name GLOB 'kswapd0*' AND dur > 0
      `,
    });

    const rowCount = await ctx.engine.query(
      `SELECT COUNT(*) AS n FROM ${tableName}`,
    );
    if (rowCount.firstRow({n: NUM}).n === 0) {
      return undefined;
    }

    registerKswapdTrackRenderer(ctx);
    return new TrackNode({
      name: 'Kswapd',
      sortOrder: 101,
      renderer: KSWAPD_TRACK_RENDERER.bind({tableName}),
    });
  }

  private async createDirectReclaimTracks(
    ctx: Trace,
  ): Promise<TrackNode | undefined> {
    const tableName = 'memory_viz_direct_reclaim';
    await createPerfettoTable({
      engine: ctx.engine,
      name: tableName,
      as: `
        SELECT id, ts, dur, name, process_name, thread_name
        FROM thread_slice
        WHERE name GLOB 'mm_vmscan_direct_reclaim' AND dur > 0
      `,
    });

    const rowCount = await ctx.engine.query(
      `SELECT COUNT(*) AS n FROM ${tableName}`,
    );
    if (rowCount.firstRow({n: NUM}).n === 0) {
      return undefined;
    }

    const breakdowns = new BreakdownTracks({
      trace: ctx,
      trackTitle: 'Direct Reclaim',
      description: `Shows synchronous page reclaim events. This usually indicates
        severe system-wide memory pressure, forcing an app's own threads
        to perform synchronous reclaim.`,
      aggregationType: BreakdownTrackAggType.COUNT,
      aggregation: {
        columns: ['process_name', 'thread_name'],
        tsCol: 'ts',
        durCol: 'dur',
        tableName,
      },
      slice: {
        columns: ['name'],
        tsCol: 'ts',
        durCol: 'dur',
        tableName,
      },
      sliceIdColumn: 'id',
      sortTracks: true,
    });

    const directReclaimNode = await breakdowns.createTracks();
    directReclaimNode.sortOrder = 102;
    return directReclaimNode;
  }

  private async createMemcgReclaimTracks(
    ctx: Trace,
  ): Promise<TrackNode | undefined> {
    const tableName = 'memory_viz_memcg_reclaim';
    await createPerfettoTable({
      engine: ctx.engine,
      name: tableName,
      as: `
        SELECT id, ts, dur, name,
        COALESCE(process_name, 'Unknown Process') AS process_name,
        COALESCE(thread_name, 'Unknown Thread') AS thread_name
        FROM thread_slice
        WHERE name GLOB 'mm_vmscan_memcg_reclaim*' AND dur > 0
      `,
    });

    const rowCount = await ctx.engine.query(
      `SELECT COUNT(*) AS n FROM ${tableName}`,
    );
    if (rowCount.firstRow({n: NUM}).n === 0) {
      return undefined;
    }

    const breakdowns = new BreakdownTracks({
      trace: ctx,
      trackTitle: 'Memory Cgroup Reclaim',
      description: `Shows memory cgroup reclaim events. This indicates
        an app is allocating past its memory budget, forcing its own threads
        to perform synchronous reclaim.`,
      aggregationType: BreakdownTrackAggType.COUNT,
      aggregation: {
        columns: ['process_name', 'thread_name'],
        tsCol: 'ts',
        durCol: 'dur',
        tableName,
      },
      slice: {
        columns: ['name'],
        tsCol: 'ts',
        durCol: 'dur',
        tableName,
      },
      sliceIdColumn: 'id',
      sortTracks: true,
    });

    const memcgReclaimNode = await breakdowns.createTracks();
    memcgReclaimNode.sortOrder = 103;
    return memcgReclaimNode;
  }

  private async createLmkTracks(ctx: Trace): Promise<TrackNode | undefined> {
    const tableName = 'memory_viz_lmk_slices';
    await createPerfettoTable({
      engine: ctx.engine,
      name: tableName,
      as: `
        SELECT
          row_number() OVER (ORDER BY ts) AS id,
          ts,
          0 AS dur,
          upid,
          pid,
          COALESCE(process_name, 'Unknown') AS name,
          oom_score_adj,
          android_oom_adj_score_to_bucket_name(oom_score_adj) AS oom_bucket,
          kill_reason
        FROM android_lmk_events
      `,
    });

    const buckets = await ctx.engine.query(`
      SELECT oom_bucket
      FROM ${tableName}
      WHERE oom_bucket IS NOT NULL
      GROUP BY oom_bucket
      ORDER BY MIN(oom_score_adj) ASC
    `);
    if (buckets.numRows() === 0) {
      return undefined;
    }

    const lmkGroup = new TrackNode({
      name: 'LMK',
      isSummary: true,
      sortOrder: 100,
      renderer: QUERY_SLICE_TRACK_RENDERER.bind({
        sqlSource: tableName,
        hasId: true,
        description:
          'Shows Android Low Memory Killer (LMK) events. ' +
          'Each event marks a process kill.',
      }),
      facets: [LMK_TRACK_FACET.bind({tableName})],
    });

    for (const it = buckets.iter({oom_bucket: STR}); it.valid(); it.next()) {
      const bucket = it.oom_bucket;
      lmkGroup.addChildInOrder(
        new TrackNode({
          name: bucket,
          renderer: QUERY_SLICE_TRACK_RENDERER.bind({
            sqlSource: `
              SELECT *
              FROM ${tableName}
              WHERE oom_bucket = ${sqlValueToSqliteString(bucket)}
            `,
            hasId: true,
            rootTableName: tableName,
            description: `Low Memory Killer events for processes in the '${bucket}' OOM adjustment bucket.`,
          }),
          facets: [
            LMK_TRACK_FACET.bind({tableName, bucket}),
            TRACK_KIND_FACET.bind({kinds: [LMK_TRACK_KIND]}),
          ],
        }),
      );
    }

    ctx.selection.registerSqlSelectionResolver({
      sqlTableName: tableName,
      resolve: async (ids, nodes) => {
        if (ids.length === 0) return [];
        const nodeByBucket = new Map<string, TrackNode>();
        for (const node of nodes) {
          const facet = node.getFacet(LMK_TRACK_FACET);
          if (facet?.tableName === tableName && facet.bucket !== undefined) {
            nodeByBucket.set(facet.bucket, node);
          }
        }
        if (nodeByBucket.size === 0) return [];
        const res = await ctx.engine.query(`
          SELECT id, oom_bucket
          FROM ${tableName}
          WHERE id IN (${ids.join(',')})
        `);
        const matches: Array<{trackUri: string; eventId: number}> = [];
        const it = res.iter({id: NUM, oom_bucket: STR});
        for (; it.valid(); it.next()) {
          const node = nodeByBucket.get(it.oom_bucket);
          if (node !== undefined) {
            matches.push({trackUri: node.key, eventId: it.id});
          }
        }
        return matches;
      },
    });

    ctx.selection.registerAreaSelectionTab(
      createAggregationTab(ctx, new LmkSelectionAggregator(ctx, tableName)),
    );

    return lmkGroup;
  }

  private createTrack(
    sqlSource: string,
    name: string,
    description: string,
    removable = true,
    sortOrder?: number,
    upid?: number,
  ): TrackNode {
    return new TrackNode({
      name,
      removable,
      sortOrder,
      renderer: QUERY_COUNTER_TRACK_RENDERER.bind({
        sqlSource,
        description,
      }),
      facets: upid !== undefined ? [PROCESS_FACET.bind({upid})] : undefined,
    });
  }

  private async createRssAnonSwapTrack(
    ctx: Trace,
    window: TimeSpan,
  ): Promise<TrackNode | undefined> {
    const sqlSource = this.getSqlSource(window, [
      `memory_track_name IN ('mem.rss.anon', 'mem.swap')`,
    ]);
    const rootNode = this.createTrack(
      sqlSource,
      'RSS Anon + Swap',
      'Sum of mem.rss.anon and mem.swap memory across all processes.',
      true,
    );

    const rssAnonNode = await this.createBreakdownTrack(
      ctx,
      window,
      'mem.rss.anon',
      'RSS Anon',
    );
    const swapNode = await this.createBreakdownTrack(
      ctx,
      window,
      'mem.swap',
      'Swap',
    );

    if (rssAnonNode) {
      rootNode.addChildLast(rssAnonNode);
    }
    if (swapNode) {
      rootNode.addChildLast(swapNode);
    }

    return rootNode;
  }

  private async createBreakdownTrack(
    ctx: Trace,
    window: TimeSpan,
    trackName: string,
    name: string,
  ): Promise<TrackNode | undefined> {
    const sqlSource = this.getSqlSource(window, [
      `memory_track_name = '${trackName}'`,
    ]);
    const breakdownNode = this.createTrack(
      sqlSource,
      name,
      `Sum of ${trackName} memory across all processes.`,
      true,
    );

    const buckets = await ctx.engine.query(`
      SELECT DISTINCT bucket
      FROM android_process_memory_intervals_by_oom_bucket
      WHERE memory_track_name = '${trackName}'
      ORDER BY bucket ASC
    `);

    for (const iter = buckets.iter({}); iter.valid(); iter.next()) {
      const bucket = iter.get('bucket') as string;
      const bucketNode = await this.createOomBucketTrack(
        ctx,
        window,
        trackName,
        bucket,
      );
      if (bucketNode) {
        breakdownNode.addChildInOrder(bucketNode);
      }
    }

    return breakdownNode;
  }

  private async createOomBucketTrack(
    ctx: Trace,
    window: TimeSpan,
    trackName: string,
    bucket: string,
  ): Promise<TrackNode | undefined> {
    const processes = await ctx.engine.query(`
      SELECT
        upid,
        pid,
        process_name,
        MAX(zygote_adjusted_value) AS max_value
      FROM android_process_memory_intervals_by_oom_bucket
      WHERE
        bucket = '${bucket}' AND
        memory_track_name = '${trackName}' AND
        ts < ${window.end} AND
        ts + dur > ${window.start}
      GROUP BY upid, pid, process_name
      HAVING max_value > 0
      ORDER BY max_value DESC
    `);

    const numProcesses = processes.numRows();
    if (numProcesses === 0) {
      return undefined;
    }

    const plural = numProcesses === 1 ? '' : 'es';
    const name = `${bucket} (${numProcesses} process${plural})`;

    const sqlSource = this.getSqlSource(window, [
      `bucket = '${bucket}'`,
      `memory_track_name = '${trackName}'`,
    ]);
    const peak = await ctx.engine.query(
      `SELECT MAX(value) AS peak FROM (${sqlSource})`,
    );
    const peakValue = peak.iter({}).get('peak') as number;

    const bucketNode = this.createTrack(
      sqlSource,
      name,
      `Sum of ${trackName} memory across all processes while in the '${
        bucket
      }' OOM bucket (0 otherwise).`,
      true,
      -peakValue, // Sort buckets in descending order of peak memory usage
    );

    for (
      const procIter = processes.iter({});
      procIter.valid();
      procIter.next()
    ) {
      const upid = procIter.get('upid') as number;
      const pid = procIter.get('pid') as number;
      const processName = procIter.get('process_name') as string;
      const processNode = this.createSingleProcessTrack(
        window,
        upid,
        pid,
        processName,
        trackName,
        bucket,
      );
      bucketNode.addChildLast(processNode);
    }
    return bucketNode;
  }

  private createSingleProcessTrack(
    window: TimeSpan,
    upid: number,
    pid: number,
    processName: string,
    trackName: string,
    bucket: string,
  ): TrackNode {
    const name = `${processName} ${pid}`;
    const sqlSource = this.getSqlSource(window, [
      `bucket = '${bucket}'`,
      `memory_track_name = '${trackName}'`,
      `upid = ${upid}`,
    ]);
    return this.createTrack(
      sqlSource,
      name,
      `Process ${processName} (${pid}) ${trackName} memory while in the '${
        bucket
      }' OOM bucket (0 otherwise).`,
      true,
      undefined,
      upid,
    );
  }

  private getSqlSource(window: TimeSpan, whereClauses: string[] = []): string {
    const whereClause =
      whereClauses.length > 0 ? `WHERE ${whereClauses.join(' AND ')}` : '';
    return `
      SELECT iss.ts, SUM(IIF(iss.interval_ends_at_ts = FALSE, m.zygote_adjusted_value, 0)) as value FROM interval_self_intersect!((
        SELECT
          id,
          MAX(ts, ${window.start}) as ts,
          MIN(ts + dur, ${window.end}) - MAX(ts, ${window.start}) as dur
        FROM android_process_memory_intervals_by_oom_bucket
        ${whereClause} AND ts < ${window.end} and ts + dur > ${window.start}
      )) iss JOIN android_process_memory_intervals_by_oom_bucket m USING(id)
      GROUP BY group_id
    `;
  }
}
