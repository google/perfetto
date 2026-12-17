// Copyright (C) 2021 The Android Open Source Project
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

import './styles.scss';
import {removeFalsyValues} from '../../base/array_utils';
import {sqliteString} from '../../base/string_utils';
import {type duration, type time, Time} from '../../base/time';
import {createAggregationTab} from '../../components/aggregation_adapter';
import {QUERY_COUNTER_TRACK_RENDERER} from '../../components/tracks/query_counter_track';
import type {MinimapRow} from '../../public/minimap';
import type {PerfettoPlugin} from '../../public/plugin';
import type {Trace} from '../../public/trace';
import {
  CPU_FACET,
  PROCESS_FACET,
  THREAD_FACET,
} from '../../public/track';
import {
  getMachineCount,
  getThreadUriPrefix,
  getTrackName,
} from '../../public/utils';
import {TrackNode} from '../../public/workspace';
import type {Engine} from '../../trace_processor/engine';
import {
  LONG,
  LONG_NULL,
  NUM,
  NUM_NULL,
  STR_NULL,
} from '../../trace_processor/query_result';
import {escapeSearchQuery} from '../../trace_processor/query_utils';
import {SCHED_SLICE_FACET, THREAD_STATE_FACET} from './facets';

export {SCHED_SLICE_FACET, THREAD_STATE_FACET} from './facets';
import {createPerfettoTable} from '../../trace_processor/sql_utils';
import ProcessThreadGroupsPlugin from '../dev.perfetto.ProcessThreadGroups';
import ThreadPlugin from '../dev.perfetto.Thread';
import {CPUType} from './active_cpu_count';
import {uriForSchedTrack} from './common';
import {CpuSliceSelectionAggregator} from './cpu_slice_selection_aggregator';
import {
  CPU_SLICE_TRACK_RENDERER,
  registerCpuSliceTrackRenderer,
} from './cpu_slice_track';
import {ThreadStateSelectionAggregator} from './thread_state_selection_aggregator';
import {
  registerThreadStateTrackRenderer,
  THREAD_STATE_TRACK_RENDERER,
} from './thread_state_track';
import {WakerOverlay} from './waker_overlay';
import {Cpu} from '../../components/cpu';
import type {App} from '../../public/app';
import type {Setting} from '../../public/settings';
import {z} from 'zod';

function uriForThreadStateTrack(upid: number | null, utid: number): string {
  return `${getThreadUriPrefix(upid, utid)}_state`;
}

function uriForActiveCPUCountTrack(
  machineId: number,
  cpuType?: CPUType,
): string {
  const prefix =
    machineId === 0 ? `/active_cpus` : `/active_cpus_m${machineId}`;
  if (cpuType !== undefined) {
    return `${prefix}_${cpuType}`;
  } else {
    return prefix;
  }
}

export default class SchedPlugin implements PerfettoPlugin {
  static readonly id = 'dev.perfetto.Sched';
  static readonly dependencies = [ProcessThreadGroupsPlugin, ThreadPlugin];
  static taskColorModeSetting: Setting<'process' | 'priority'>;

  static onActivate(app: App) {
    SchedPlugin.taskColorModeSetting = app.settings.register({
      id: 'dev.perfetto.Sched#taskColorMode',
      name: 'Task slice color mode',
      description:
        'Color scheme used for task (CPU scheduling) slices: by process/thread or by priority (realtime & niceness).',
      schema: z.enum(['process', 'priority']),
      defaultValue: 'process',
    });

    app.commands.registerCommand({
      id: 'dev.perfetto.Sched#toggleTaskColorMode',
      name: 'Toggle task slice color mode (Process vs Priority)',
      defaultHotkey: 'Shift+C',
      callback: () => {
        const current = SchedPlugin.taskColorModeSetting.get();
        const next = current === 'process' ? 'priority' : 'process';
        SchedPlugin.taskColorModeSetting.set(next);
      },
    });
  }

  private _schedCpus: Cpu[] = [];

  get schedCpus() {
    return this._schedCpus;
  }

  async onTraceLoad(ctx: Trace): Promise<void> {
    const numMachines = await getMachineCount(ctx.engine);
    const cpus = await getSchedCpus(ctx, numMachines);
    this._schedCpus = cpus;

    const hasSched = await this.hasSched(ctx.engine);
    if (!hasSched) {
      return;
    }

    const threads = ctx.plugins.getPlugin(ThreadPlugin).getThreadMap();
    registerCpuSliceTrackRenderer(ctx, threads);
    registerThreadStateTrackRenderer(ctx);

    const resolveSchedEvents = async (
      ids: ReadonlyArray<number>,
      nodes: ReadonlyArray<TrackNode>,
    ) => {
      const trackKeyByUcpu = new Map<number, string>();
      const trackKeyByCpu = new Map<number, string>();
      for (const node of nodes) {
        const facet = node.getFacet(SCHED_SLICE_FACET);
        if (facet !== undefined) {
          if (facet.ucpu !== undefined) {
            trackKeyByUcpu.set(facet.ucpu, node.key);
          }
          trackKeyByCpu.set(facet.cpu, node.key);
        }
      }
      if (trackKeyByUcpu.size === 0 && trackKeyByCpu.size === 0) return [];
      const res = await ctx.engine.query(
        `SELECT id, cpu, ucpu FROM sched WHERE id IN (${ids.join(',')})`,
      );
      const matches = [];
      const it = res.iter({id: NUM, cpu: NUM, ucpu: NUM});
      for (; it.valid(); it.next()) {
        const trackUri =
          trackKeyByUcpu.get(it.ucpu) ?? trackKeyByCpu.get(it.cpu);
        if (trackUri !== undefined) {
          matches.push({eventId: it.id, trackUri});
        }
      }
      return matches;
    };
    ctx.selection.registerSqlSelectionResolver({
      sqlTableName: 'sched',
      resolve: resolveSchedEvents,
    });
    ctx.selection.registerSqlSelectionResolver({
      sqlTableName: 'sched_slice',
      resolve: resolveSchedEvents,
    });
    ctx.search.registerNodeSearchProvider({
      name: 'CPU sched tracks',
      async search(nodes, searchTerm, engine) {
        const trackKeyByUcpu = new Map<number, string>();
        const trackKeyByCpu = new Map<number, string>();
        for (const node of nodes) {
          const facet = node.getFacet(SCHED_SLICE_FACET);
          if (facet !== undefined) {
            if (facet.ucpu !== undefined) {
              trackKeyByUcpu.set(facet.ucpu, node.key);
            }
            trackKeyByCpu.set(facet.cpu, node.key);
          }
        }
        if (trackKeyByUcpu.size === 0 && trackKeyByCpu.size === 0) return [];

        const searchLiteral = escapeSearchQuery(searchTerm);
        const utidRes = await engine.query(`
          SELECT utid
          FROM thread
          JOIN process USING (upid)
          WHERE thread.name GLOB ${searchLiteral}
             OR process.name GLOB ${searchLiteral}
        `);
        const utids: number[] = [];
        for (const it = utidRes.iter({utid: NUM}); it.valid(); it.next()) {
          utids.push(it.utid);
        }
        if (utids.length === 0) return [];

        const res = await engine.query(`
          SELECT id, ts, cpu, ucpu
          FROM sched
          WHERE utid IN (${utids.join(',')})
          ORDER BY ts
        `);
        const matches = [];
        const it = res.iter({id: NUM, ts: LONG, cpu: NUM, ucpu: NUM});
        for (; it.valid(); it.next()) {
          const trackKey =
            trackKeyByUcpu.get(it.ucpu) ?? trackKeyByCpu.get(it.cpu);
          if (trackKey !== undefined) {
            matches.push({
              eventId: it.id,
              ts: Time.fromRaw(it.ts),
              trackKey,
            });
          }
        }
        return matches;
      },
    });
    ctx.selection.registerSqlSelectionResolver({
      sqlTableName: 'thread_state',
      resolve: async (ids, nodes) => {
        const trackKeyByUtid = new Map<number, string>();
        for (const node of nodes) {
          const facet = node.getFacet(THREAD_STATE_FACET);
          if (facet !== undefined) {
            trackKeyByUtid.set(facet.utid, node.key);
          }
        }
        if (trackKeyByUtid.size === 0) return [];
        const res = await ctx.engine.query(
          `SELECT id, utid FROM thread_state WHERE id IN (${ids.join(',')})`,
        );
        const matches = [];
        const it = res.iter({id: NUM, utid: NUM});
        for (; it.valid(); it.next()) {
          const trackUri = trackKeyByUtid.get(it.utid);
          if (trackUri !== undefined) {
            matches.push({eventId: it.id, trackUri});
          }
        }
        return matches;
      },
    });

    await this.addCpuSliceTracks(ctx, cpus);
    await this.addThreadStateTracks(ctx);
    await this.addMinimapProvider(ctx);
    this.addSchedulingSummaryTracks(ctx, cpus);

    ctx.commands.registerCommand({
      id: 'dev.perfetto.SelectAllThreadStateTracks',
      name: 'Select all thread state tracks',
      callback: () => {
        const tracks = ctx.currentWorkspace.flatTracks.filter((n) =>
          n.hasFacet(THREAD_STATE_FACET),
        );
        ctx.selection.selectArea({
          trackUris: tracks.map((t) => t.key),
          start: ctx.traceInfo.start,
          end: ctx.traceInfo.end,
        });
      },
    });

    ctx.search.registerNodeSearchProvider({
      name: 'Sched Slices',
      async search(nodes, searchTerm, engine) {
        const trackKeyByUcpu = new Map<number, string>();
        for (const node of nodes) {
          const facet = node.getFacet(SCHED_SLICE_FACET);
          if (facet !== undefined) {
            trackKeyByUcpu.set(facet.ucpu ?? facet.cpu, node.key);
          }
        }
        if (trackKeyByUcpu.size === 0) return [];

        const searchLiteral = escapeSearchQuery(searchTerm);
        const utidRes = await engine.query(`
          SELECT utid
          FROM thread
          JOIN process USING(upid)
          WHERE
            thread.name GLOB ${searchLiteral} OR
            process.name GLOB ${searchLiteral}
        `);
        const utids: number[] = [];
        for (const it = utidRes.iter({utid: NUM}); it.valid(); it.next()) {
          utids.push(it.utid);
        }
        if (utids.length === 0) return [];

        const ucpuList = Array.from(trackKeyByUcpu.keys()).join(',');
        const res = await engine.query(`
          SELECT id, ts, ucpu
          FROM non_idle_sched_slices
          WHERE ucpu IN (${ucpuList}) AND utid IN (${utids.join(',')})
          ORDER BY ts
        `);
        const matches = [];
        const it = res.iter({id: NUM, ts: LONG, ucpu: NUM});
        for (; it.valid(); it.next()) {
          const trackKey = trackKeyByUcpu.get(it.ucpu);
          if (trackKey !== undefined) {
            matches.push({
              eventId: it.id,
              ts: Time.fromRaw(it.ts),
              trackKey,
            });
          }
        }
        return matches;
      },
    });
  }

  async addCpuSliceTracks(ctx: Trace, cpus: ReadonlyArray<Cpu>): Promise<void> {
    ctx.selection.registerAreaSelectionTab(
      createAggregationTab(ctx, new CpuSliceSelectionAggregator(ctx)),
    );

    const cpuToClusterType = await this.getAndroidCpuClusterTypes(ctx.engine);

    const table = await createPerfettoTable({
      engine: ctx.engine,
      name: 'non_idle_sched_slices',
      as: `
        SELECT
          s.id,
          s.ts,
          s.dur,
          s.utid,
          IFNULL(p.pid, 0) AS pid,
          IFNULL(s.priority, 120) AS priority,
          ucpu,
          0 as depth
        FROM sched s
        LEFT JOIN thread t USING (utid)
        LEFT JOIN process p USING (upid)
        WHERE NOT s.utid IN (SELECT utid FROM thread WHERE is_idle)
      `,
    });

    const group = new TrackNode({
      name: 'CPU Scheduling',
      sortOrder: -50,
      isSummary: true,
      collapsed: false,
    });
    for (const cpu of cpus) {
      const uri = uriForSchedTrack(cpu.ucpu);
      const size = cpuToClusterType.get(cpu.cpu);
      const sizeStr = size === undefined ? `` : ` (${size})`;
      const name = `CPU ${cpu.cpu} Scheduling${sizeStr}${cpu.maybeMachineLabel()}`;

      group.addChildInOrder(
        new TrackNode({
          name,
          uri,
          renderer: CPU_SLICE_TRACK_RENDERER.bind({
            tableName: table.name,
            ucpu: cpu.ucpu,
            cpuLabel: cpu.toString(),
          }),
          facets: [
            SCHED_SLICE_FACET.bind({cpu: cpu.cpu, ucpu: cpu.ucpu}),
            CPU_FACET.bind({cpu: cpu.cpu, ucpu: cpu.ucpu}),
          ],
        }),
      );
    }
    if (group.children.length > 0) {
      ctx.defaultWorkspace.addChildInOrder(group);
    }

    ctx.tracks.registerOverlay(new WakerOverlay(ctx));
  }

  async getAndroidCpuClusterTypes(
    engine: Engine,
  ): Promise<Map<number, string>> {
    const cpuToClusterType = new Map<number, string>();
    await engine.query(`
        include perfetto module android.cpu.cluster_type;
      `);
    const result = await engine.query(`
        select cpu, cluster_type as clusterType
        from android_cpu_cluster_mapping
      `);

    const it = result.iter({
      cpu: NUM,
      clusterType: STR_NULL,
    });

    for (; it.valid(); it.next()) {
      const clusterType = it.clusterType;
      if (clusterType !== null) {
        cpuToClusterType.set(it.cpu, clusterType);
      }
    }

    return cpuToClusterType;
  }

  private async getCpus(engine: Engine): Promise<number[]> {
    const result = await engine.query(`
      SELECT ucpu
      FROM (SELECT DISTINCT ucpu FROM sched)
      JOIN cpu USING (ucpu)
      ORDER BY cpu.machine_id, cpu.cpu
    `);
    const it = result.iter({ucpu: NUM});
    const cpus: number[] = [];
    for (; it.valid(); it.next()) {
      cpus.push(it.ucpu);
    }
    return cpus;
  }

  private async addThreadStateTracks(ctx: Trace) {
    const {engine} = ctx;

    ctx.selection.registerAreaSelectionTab(
      createAggregationTab(ctx, new ThreadStateSelectionAggregator(ctx)),
    );

    const result = await engine.query(`
      include perfetto module viz.threads;
      include perfetto module viz.summary.threads;
      include perfetto module sched.states;

      select
        utid,
        t.upid,
        tid,
        t.name as threadName,
        is_main_thread as isMainThread,
        is_kernel_thread as isKernelThread
      from _threads_with_kernel_flag t
      join _sched_summary using (utid)
    `);

    const it = result.iter({
      utid: NUM,
      upid: NUM_NULL,
      tid: LONG_NULL,
      threadName: STR_NULL,
      isMainThread: NUM_NULL,
      isKernelThread: NUM,
    });
    for (; it.valid(); it.next()) {
      const {utid, upid, tid, threadName, isMainThread, isKernelThread} = it;
      const title = getTrackName({
        utid,
        tid,
        threadName,
        kind: 'ThreadStateTrack',
      });

      const uri = uriForThreadStateTrack(upid, utid);
      const group = ctx.plugins
        .getPlugin(ProcessThreadGroupsPlugin)
        .getGroupForThread(utid);
      const track = new TrackNode({
        uri,
        name: title,
        sortOrder: 10,
        chips: removeFalsyValues([
          isKernelThread === 0 && isMainThread === 1 && 'main thread',
        ]),
        renderer: THREAD_STATE_TRACK_RENDERER.bind({utid}),
        facets: [
          THREAD_STATE_FACET.bind({
            utid,
            ...(upid !== null ? {upid} : {}),
          }),
          THREAD_FACET.bind({
            utid,
            ...(upid !== null ? {upid} : {}),
            isMainThread: isMainThread === 1,
            isKernelThread: isKernelThread === 1,
          }),
          ...(upid !== null ? [PROCESS_FACET.bind({upid})] : []),
        ],
      });
      group?.addChildInOrder(track);
    }
  }

  private async addMinimapProvider(trace: Trace) {
    trace.minimap.registerContentProvider({
      priority: 2, // Higher priority than the default slices minimap
      getData: async (_, resolution) => {
        const start = trace.traceInfo.start;
        const end = trace.traceInfo.end;
        const cpus = await this.getCpus(trace.engine);
        const rows: MinimapRow[] = [];

        const intervals: bigint[] = [];
        for (let i: bigint = start; i < end; i += resolution) {
          intervals.push(i);
        }

        const values = intervals
          .map((ts, index) => `(${index}, ${ts}, ${resolution})`)
          .join();

        const intervalsTableName = '__minimap_sched_intervals';

        await trace.engine.query(`
          CREATE TABLE ${intervalsTableName} (
            id INTEGER PRIMARY KEY,
            ts INTEGER,
            dur INTEGER
          );

          INSERT INTO ${intervalsTableName} (id, ts, dur)
          values ${values}
        `);

        for (const cpu of cpus) {
          // TODO(stevegolton): Obtain source data from the track's datasets
          // instead of repeating it here?
          const schedTableName = '__sched_per_cpu';
          await using _schedTable = await createPerfettoTable({
            engine: trace.engine,
            name: schedTableName,
            as: `
              SELECT
                *
              FROM sched
              WHERE
                dur > 0 AND
                ucpu = ${cpu} AND
                NOT utid IN (SELECT utid FROM thread WHERE is_idle)
            `,
          });

          const entireQuery = `
            SELECT
              id_1 AS bucketId,
              CAST(SUM(ii.dur) AS FLOAT)/${resolution} AS load,
              intervals.ts AS ts,
              intervals.dur AS dur
            FROM _interval_intersect!((${schedTableName}, ${intervalsTableName}), ()) ii
            JOIN ${intervalsTableName} intervals ON (id_1 = intervals.id)
            GROUP BY id_1;
          `;

          const results = await trace.engine.query(entireQuery);
          const iter = results.iter({
            load: NUM,
            ts: LONG,
            dur: LONG,
          });

          const loads: {ts: time; load: number; dur: duration}[] = [];
          for (; iter.valid(); iter.next()) {
            loads.push({
              load: iter.load,
              ts: Time.fromRaw(iter.ts),
              dur: iter.dur,
            });
          }

          rows.push(loads);
        }

        return rows;
      },
    });
  }

  private async hasSched(engine: Engine): Promise<boolean> {
    const result = await engine.query(`SELECT ts FROM sched LIMIT 1`);
    return result.numRows() > 0;
  }

  private addSchedulingSummaryTracks(ctx: Trace, cpus: ReadonlyArray<Cpu>) {
    const summaryGroup = new TrackNode({name: 'Scheduler', isSummary: true});
    ctx.defaultWorkspace.addChildInOrder(summaryGroup);

    const machines = new Map<number, Cpu>();
    for (const cpu of cpus) {
      if (!machines.has(cpu.machine)) machines.set(cpu.machine, cpu);
    }

    for (const machine of machines.values()) {
      const suffix = machine.maybeMachineLabel();
      const uriSuffix = machine.machine === 0 ? '' : `_m${machine.machine}`;

      const runnableThreadCountTitle = `Runnable thread count${suffix}`;
      const runnableThreadCountUri = `/runnable_thread_count${uriSuffix}`;
      const runnableThreadCountTrackNode = new TrackNode({
        name: runnableThreadCountTitle,
        uri: runnableThreadCountUri,
        renderer: QUERY_COUNTER_TRACK_RENDERER.bind({
          sqlSource: `
            select ts, runnable_thread_count as value
            from sched_runnable_thread_count
            where machine_id = ${machine.machine}
          `,
          yRangeRounding: 'strict',
          yRange: 'viewport',
          modules: ['sched.thread_level_parallelism'],
        }),
      });
      summaryGroup.addChildLast(runnableThreadCountTrackNode);
      // This command only pins the track but the name remains for legacy reasons.
      ctx.commands.registerCommand({
        id: `dev.perfetto.Sched.AddRunnableThreadCountTrackCommand${uriSuffix}`,
        name: `Add track: ${runnableThreadCountTitle.toLowerCase()}`,
        callback: () => runnableThreadCountTrackNode.pin(),
      });

      const uninterruptibleSleepThreadCountUri = `/uninterruptible_sleep_thread_count${uriSuffix}`;
      const uninterruptibleSleepThreadCountTitle = `Uninterruptible Sleep thread count${suffix}`;
      const uninterruptibleSleepThreadCountTrackNode = new TrackNode({
        name: uninterruptibleSleepThreadCountTitle,
        uri: uninterruptibleSleepThreadCountUri,
        renderer: QUERY_COUNTER_TRACK_RENDERER.bind({
          sqlSource: `
            select ts, uninterruptible_sleep_thread_count as value
            from sched_uninterruptible_sleep_thread_count
            where machine_id = ${machine.machine}
          `,
          yRangeRounding: 'strict',
          yRange: 'viewport',
          modules: ['sched.thread_level_parallelism'],
        }),
      });
      summaryGroup.addChildLast(uninterruptibleSleepThreadCountTrackNode);
      ctx.commands.registerCommand({
        id: `dev.perfetto.Sched.AddUninterruptibleSleepThreadCountTrackCommand${uriSuffix}`,
        name: `Add track: ${uninterruptibleSleepThreadCountTitle.toLowerCase()}`,
        callback: () => uninterruptibleSleepThreadCountTrackNode.pin(),
      });

      const activeCpuCountUri = uriForActiveCPUCountTrack(machine.machine);
      const activeCpuCountTitle = `Active CPU count${suffix}`;
      const activeCpuCountTrackNode = new TrackNode({
        name: activeCpuCountTitle,
        uri: activeCpuCountUri,
        renderer: QUERY_COUNTER_TRACK_RENDERER.bind({
          sqlSource: `
            select ts, active_cpu_count as value
            from sched_active_cpu_count
            where machine_id = ${machine.machine}
          `,
          yRangeRounding: 'strict',
          yRange: 'viewport',
          modules: [
            'sched.thread_level_parallelism',
            'android.cpu.cluster_type',
          ],
        }),
      });
      summaryGroup.addChildLast(activeCpuCountTrackNode);
      ctx.commands.registerCommand({
        id: `dev.perfetto.Sched.AddActiveCPUCountTrackCommand${uriSuffix}`,
        name: `Add track: ${activeCpuCountTitle.toLowerCase()}`,
        callback: () => activeCpuCountTrackNode.pin(),
      });

      for (const cpuType of Object.values(CPUType)) {
        const activeCpuTypeCountUri = uriForActiveCPUCountTrack(
          machine.machine,
          cpuType,
        );
        const activeCpuTypeCountTitle = `Active CPU count: ${cpuType}${suffix}`;
        const activeCpuTypeCountTrackNode = new TrackNode({
          name: activeCpuTypeCountTitle,
          uri: activeCpuTypeCountUri,
          renderer: QUERY_COUNTER_TRACK_RENDERER.bind({
            sqlSource: `
              select ts, active_cpu_count as value
              from _active_cpu_count_for_cluster_type(${sqliteString(cpuType)})
              where machine_id = ${machine.machine}
            `,
            yRangeRounding: 'strict',
            yRange: 'viewport',
            modules: [
              'sched.thread_level_parallelism',
              'android.cpu.cluster_type',
            ],
          }),
        });
        activeCpuCountTrackNode.addChildLast(activeCpuTypeCountTrackNode);

        ctx.commands.registerCommand({
          id: `dev.perfetto.Sched.AddActiveCPUCountTrackCommand.${cpuType}${uriSuffix}`,
          name: `Add track: active ${cpuType} CPU count${suffix}`,
          callback: () => activeCpuTypeCountTrackNode.pin(),
        });
      }
    }
  }
}

/**
 * Get the list of unique cpus in the sched table.
 */
async function getSchedCpus(ctx: Trace, numMachines: number): Promise<Cpu[]> {
  const queryRes = await ctx.engine.query(`
    SELECT DISTINCT
      ucpu,
      cpu.machine_id AS machine_id,
      cpu.cpu AS cpu,
      machine.name AS machine_name,
      machine.label_index AS machine_label_index
    FROM sched
    JOIN cpu USING (ucpu)
    LEFT JOIN machine ON machine.id = cpu.machine_id
    ORDER BY ucpu
  `);

  const ucpus: Cpu[] = [];
  for (
    const it = queryRes.iter({
      ucpu: NUM,
      machine_id: NUM,
      cpu: NUM,
      machine_name: STR_NULL,
      machine_label_index: NUM_NULL,
    });
    it.valid();
    it.next()
  ) {
    ucpus.push(
      new Cpu(
        it.ucpu,
        it.cpu,
        it.machine_id,
        it.machine_name ?? undefined,
        it.machine_label_index ?? undefined,
        numMachines,
      ),
    );
  }

  return ucpus;
}
