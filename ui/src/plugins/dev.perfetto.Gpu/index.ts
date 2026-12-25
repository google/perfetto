// Copyright (C) 2025 The Android Open Source Project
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
import {exists} from '../../base/utils';
import {getColorForSlice} from '../../components/colorizer';
import {ThreadSliceDetailsPanel} from '../../components/details/thread_slice_details_tab';
import {Gpu} from '../../components/gpu';
import {SliceTrack, renderTooltip} from '../../components/tracks/slice_track';
import type {PerfettoPlugin} from '../../public/plugin';
import type {Trace} from '../../public/trace';
import {COUNTER_TRACK_KIND, SLICE_TRACK_KIND} from '../../public/track_kinds';
import {getMachineCount, getTrackName} from '../../public/utils';
import {TrackNode} from '../../public/workspace';
import {SourceDataset} from '../../trace_processor/dataset';
import {
  LONG,
  LONG_NULL,
  NUM,
  NUM_NULL,
  STR,
  STR_NULL,
} from '../../trace_processor/query_result';
import {
  createPerfettoIndex,
  createPerfettoTable,
} from '../../trace_processor/sql_utils';
import ProcessThreadGroupsPlugin from '../dev.perfetto.ProcessThreadGroups';
import StandardGroupsPlugin from '../dev.perfetto.StandardGroups';
import TraceProcessorTrackPlugin from '../dev.perfetto.TraceProcessorTrack';
import {TraceProcessorCounterTrack} from '../dev.perfetto.TraceProcessorTrack/trace_processor_counter_track';
import {createTraceProcessorSliceTrack} from '../dev.perfetto.TraceProcessorTrack/trace_processor_slice_track';
import {
  type GpuDescriptorTargets,
  type GpuLogicalQueueTarget,
  loadGpuDescriptorTargets,
} from './gpu_track_targets';

// GPU frequency track that converts kHz values to Hz so that the generic
// counter renderer produces correct SI-prefixed labels (e.g. "2 GHz").
class GpuFreqTrack extends TraceProcessorCounterTrack {
  constructor(
    trace: Trace,
    uri: string,
    freqTrackId: number,
    trackName: string,
  ) {
    super({
      trace,
      uri,
      unit: 'Hz',
      trackId: freqTrackId,
      trackName,
      rootTable: 'counter',
      sqlSource: `
      select id, ts, value * 1000 as value, arg_set_id
      from counter
      where track_id = ${freqTrackId}
    `,
    });
  }
}

interface GpuCounterSchema {
  readonly type: string;
  readonly group: string | undefined;
  // Sort order for the top-level group under GPU. Groups with undefined
  // sortOrder default to 0 (top); summary-only groups use higher values.
  readonly groupSortOrder: number | undefined;
  // When set, the track is named "${gpu.displayName} ${gpuTrackName}" instead
  // of using the DB track name. This avoids redundant prefixes like
  // "GPU 0 GPU Memory" by allowing explicit control (e.g., "GPU 0 Memory").
  readonly gpuTrackName: string | undefined;
}

interface GpuSliceSchema {
  readonly type: string;
  readonly group: string | undefined;
  readonly groupSortOrder: number | undefined;
}

// Sort order base for summary-only groups (Counters, Hardware Queues, etc.)
// that should appear below leaf tracks (Frequency, Memory).
export const SUMMARY_GROUP_SORT_BASE = 1000000;

const GPU_COUNTER_SCHEMAS: ReadonlyArray<GpuCounterSchema> = [
  {
    type: 'gpu_counter',
    group: 'Counters',
    groupSortOrder: SUMMARY_GROUP_SORT_BASE,
    gpuTrackName: undefined,
  },
  {
    type: 'gpu_memory',
    group: undefined,
    groupSortOrder: undefined,
    gpuTrackName: 'Memory',
  },
  {
    type: 'virtgpu_latency',
    group: 'Virtgpu Latency',
    groupSortOrder: SUMMARY_GROUP_SORT_BASE,
    gpuTrackName: undefined,
  },
  {
    type: 'virtgpu_num_free',
    group: 'Virtgpu num_free',
    groupSortOrder: SUMMARY_GROUP_SORT_BASE,
    gpuTrackName: undefined,
  },
  {
    type: 'vulkan_device_mem_allocation',
    group: 'Vulkan Allocations',
    groupSortOrder: SUMMARY_GROUP_SORT_BASE,
    gpuTrackName: undefined,
  },
  {
    type: 'vulkan_device_mem_bind',
    group: 'Vulkan Binds',
    groupSortOrder: SUMMARY_GROUP_SORT_BASE,
    gpuTrackName: undefined,
  },
  {
    type: 'vulkan_driver_mem',
    group: 'Vulkan Driver Memory',
    groupSortOrder: SUMMARY_GROUP_SORT_BASE,
    gpuTrackName: undefined,
  },
];

const GPU_SLICE_SCHEMAS: ReadonlyArray<GpuSliceSchema> = [
  {type: 'mali_mcu_state', group: undefined, groupSortOrder: undefined},
  {
    type: 'virtgpu_queue_event',
    group: 'Virtio GPU Events',
    groupSortOrder: SUMMARY_GROUP_SORT_BASE,
  },
  {
    type: 'gpu_render_stage',
    group: 'Hardware Queues',
    groupSortOrder: SUMMARY_GROUP_SORT_BASE,
  },
  {type: 'vulkan_events', group: undefined, groupSortOrder: undefined},
  {type: 'gpu_log', group: undefined, groupSortOrder: undefined},
  {type: 'graphics_frame_event', group: undefined, groupSortOrder: undefined},
];

// Track ordering
// ---------------
// GPU tracks are sorted using TrackNode.sortOrder combined with insertion
// order (addChildInOrder inserts before the first child with a strictly
// greater sortOrder; equal values preserve insertion order).
//
// 1. GPU identity: tracks for different GPUs are separated by
//    Gpu.sortOrder (= machine * MAX_GPUS_PER_MACHINE + gpu), so GPU 0
//    appears before GPU 1, and machines sort first.
// 2. Leaf before summary: leaf tracks (Frequency, Memory) use low
//    sortOrder values (>= 0). Summary-only groups (Counters, Hardware
//    Queues, etc.) use SUMMARY_GROUP_SORT_BASE so they appear below
//    leaf tracks.
// 3. Alphabetical: SQL queries use ORDER BY lower(name) so leaf tracks
//    are iterated — and thus inserted — in alphabetical order. Custom
//    counter group nodes are assigned incrementing positive sortOrder
//    values (starting above leaf tracks) based on alphabetical group
//    name, ensuring they also appear in alphabetical order among
//    themselves.
export default class GpuPlugin implements PerfettoPlugin {
  static readonly id = 'dev.perfetto.Gpu';
  static readonly dependencies = [
    StandardGroupsPlugin,
    TraceProcessorTrackPlugin,
    ProcessThreadGroupsPlugin,
  ];

  private groups = new Map<string, TrackNode>();
  private gpuCount = 0;
  private numMachines = 0;
  private claimedLogicalQueuesTable?: string;

  getClaimedLogicalQueuesTable(): string | undefined {
    return this.claimedLogicalQueuesTable;
  }

  async onTraceLoad(ctx: Trace): Promise<void> {
    const gpuCountResult = await ctx.engine.query(`
      select count(*) as cnt from gpu
    `);
    this.gpuCount = gpuCountResult.firstRow({cnt: NUM}).cnt;
    this.numMachines = await getMachineCount(ctx.engine);
    const stagedTargets = await loadGpuDescriptorTargets(ctx, this.numMachines);

    await this.addGpuFreq(ctx, stagedTargets.targets);
    await this.addCounters(ctx, stagedTargets.targets);
    await this.addSlices(ctx, stagedTargets.targets);
    await this.addLogicalQueues(ctx, stagedTargets.targets);

    stagedTargets.completeTraceLoad();
  }

  private async addGpuFreq(ctx: Trace, gpuTargets: GpuDescriptorTargets) {
    const result = await ctx.engine.query(`
      select
        gct.id,
        gct.gpu_id as gpuId,
        gct.machine_id as machineId,
        m.name as machineName,
        m.label_index as machineLabelIndex,
        gct.ugpu,
        g.name as gpuName
      from gpu_counter_track gct
      join _counter_track_summary using (id)
      left join gpu g on gct.ugpu = g.id
      left join machine m on m.id = gct.machine_id
      where gct.name = 'gpufreq'
      order by machineId, gct.ugpu
    `);

    const tracks: Array<{
      id: number;
      gpu: Gpu;
    }> = [];
    const it = result.iter({
      id: NUM,
      gpuId: NUM,
      machineId: NUM,
      machineName: STR_NULL,
      machineLabelIndex: NUM_NULL,
      ugpu: NUM_NULL,
      gpuName: STR_NULL,
    });
    for (; it.valid(); it.next()) {
      tracks.push({
        id: it.id,
        gpu: new Gpu(
          it.ugpu ?? it.gpuId,
          it.gpuId,
          it.machineId,
          it.gpuName ?? undefined,
          it.machineName ?? undefined,
          it.machineLabelIndex ?? undefined,
          this.numMachines,
        ),
      });
    }

    if (tracks.length === 0) return;

    const unmatchedCount = tracks.filter(
      ({gpu}) => gpuTargets.getGpuNode(gpu.ugpu) === undefined,
    ).length;
    let unmatchedParent: TrackNode | undefined;
    if (unmatchedCount > 0) {
      const gpuGroup = this.getGpuGroup(ctx);
      // Only create a sub-group if there's more than one track.
      unmatchedParent =
        unmatchedCount > 1
          ? this.getGroupByName(gpuGroup, 'Frequency', null)
          : gpuGroup;
    }

    for (const {id, gpu} of tracks) {
      const gpuNode = gpuTargets.getGpuNode(gpu.ugpu);
      const uri = `/gpu_frequency_${gpu.ugpu}`;
      const name =
        gpuNode !== undefined
          ? 'Frequency'
          : `${gpu.displayName} Frequency${gpu.maybeMachineLabel()}`;
      ctx.tracks.registerTrack({
        uri,
        tags: {
          kinds: [COUNTER_TRACK_KIND],
          trackIds: [id],
        },
        renderer: new GpuFreqTrack(ctx, uri, id, name),
      });
      (gpuNode ?? unmatchedParent!).addChildInOrder(
        new TrackNode({
          uri,
          name,
          sortOrder: gpuNode !== undefined ? 0 : gpu.sortOrder,
        }),
      );
    }
  }

  private getGpuGroup(ctx: Trace): TrackNode {
    return ctx.plugins
      .getPlugin(StandardGroupsPlugin)
      .getOrCreateStandardGroup(ctx.defaultWorkspace, 'GPU');
  }

  private addToGpuGroup(
    ctx: Trace,
    gpuTargets: GpuDescriptorTargets,
    group: string | undefined,
    groupSortOrder: number | undefined,
    gpu: Gpu | null,
    track: TrackNode,
  ) {
    const gpuNode = gpu !== null ? gpuTargets.getGpuNode(gpu.ugpu) : undefined;
    if (gpu !== null && gpuNode !== undefined) {
      this.getGroupByName(
        gpuNode,
        group,
        `ugpu_${gpu.ugpu}`,
        groupSortOrder,
      ).addChildInOrder(track);
      return;
    }

    const gpuGroup = this.getGpuGroup(ctx);

    if (gpu !== null && group !== undefined && this.gpuCount > 1) {
      const parentGroup = this.getGroupByName(
        gpuGroup,
        group,
        null,
        groupSortOrder,
      );
      const gpuSubGroupName = `${gpu.displayName} ${group}${gpu.maybeMachineLabel()}`;
      const scopeId =
        gpu.machine > 0 ? `${gpu.gpu}_m${gpu.machine}` : `${gpu.gpu}`;
      const gpuSubGroup = this.getGroupByName(
        parentGroup,
        gpuSubGroupName,
        scopeId,
        gpu.sortOrder,
      );
      gpuSubGroup.addChildInOrder(track);
    } else {
      this.getGroupByName(
        gpuGroup,
        group,
        null,
        groupSortOrder,
      ).addChildInOrder(track);
    }
  }

  private getGroupByName(
    node: TrackNode,
    group: string | undefined,
    scopeId: string | null,
    sortOrder?: number,
  ): TrackNode {
    if (group === undefined) {
      return node;
    }
    const parentId = node.uri ?? 'root';
    const groupId = `gpu_group_${scopeId}_${parentId}_${group.toLowerCase().replace(' ', '_')}`;
    const groupNode = this.groups.get(groupId);
    if (groupNode) {
      return groupNode;
    }
    const uri = scopeId?.startsWith('ugpu_')
      ? `/${scopeId}_${group}`
      : `/${group}`;
    const newGroup = new TrackNode({
      uri,
      isSummary: true,
      name: group,
      collapsed: true,
      sortOrder,
    });
    node.addChildInOrder(newGroup);
    this.groups.set(groupId, newGroup);
    return newGroup;
  }

  private async addCounters(ctx: Trace, gpuTargets: GpuDescriptorTargets) {
    const counterTypes = GPU_COUNTER_SCHEMAS.map((s) => `'${s.type}'`).join(
      ',',
    );
    const result = await ctx.engine.query(`
      with tracks_summary as (
        select
          ct.type,
          ct.name,
          ct.id,
          ct.unit,
          ct.machine_id,
          extract_arg(ct.dimension_arg_set_id, 'ugpu') as ugpu,
          extract_arg(ct.dimension_arg_set_id, 'gpu') as gpu_id,
          extract_arg(ct.dimension_arg_set_id, 'gpu_domain') as gpu_domain,
          extract_arg(ct.source_arg_set_id, 'description') as description,
          g.name as gpu_name,
          m.name as machine_name,
          m.label_index as machine_label_index
        from counter_track ct
        join _counter_track_summary using (id)
        left join gpu g on extract_arg(ct.dimension_arg_set_id, 'ugpu') = g.id
        left join machine m on m.id = ct.machine_id
        where ct.type in (${counterTypes})
        order by ct.name
      )
      select * from tracks_summary
      order by lower(name)
    `);

    const schemas = new Map(GPU_COUNTER_SCHEMAS.map((x) => [x.type, x]));
    const counterTracks: Array<{
      schema: GpuCounterSchema;
      gpu: Gpu | null;
      gpuDomain: bigint | null;
      domainNode: TrackNode | undefined;
      gpuNode: TrackNode | undefined;
      trackName: string;
      baseName: string;
      uri: string;
      trackId: number;
    }> = [];
    const it = result.iter({
      id: NUM,
      type: STR,
      name: STR_NULL,
      unit: STR_NULL,
      gpu_id: NUM_NULL,
      gpu_domain: LONG_NULL,
      machine_id: NUM,
      description: STR_NULL,
      ugpu: NUM_NULL,
      gpu_name: STR_NULL,
      machine_name: STR_NULL,
      machine_label_index: NUM_NULL,
    });
    for (; it.valid(); it.next()) {
      const {
        type,
        id: trackId,
        name,
        unit,
        gpu_id: gpuId,
        gpu_domain: gpuDomain,
        machine_id: machineId,
        description,
        ugpu,
        gpu_name: gpuName,
        machine_name: machineName,
        machine_label_index: machineLabelIndex,
      } = it;
      const schema = schemas.get(type);
      if (schema === undefined) {
        continue;
      }
      const gpu =
        gpuId !== null
          ? new Gpu(
              ugpu ?? trackId,
              gpuId,
              machineId,
              gpuName ?? undefined,
              machineName ?? undefined,
              machineLabelIndex ?? undefined,
              this.numMachines,
            )
          : null;
      const domainNode =
        gpu !== null && gpuDomain !== null
          ? gpuTargets.getGpuDomainNode(gpu.ugpu, gpuDomain)
          : undefined;
      const gpuNode =
        domainNode === undefined && gpu !== null
          ? gpuTargets.getGpuNode(gpu.ugpu)
          : undefined;
      const baseName = getTrackName({name, kind: COUNTER_TRACK_KIND});
      let trackName = baseName;
      if (schema.gpuTrackName !== undefined) {
        if (domainNode !== undefined || gpuNode !== undefined) {
          trackName = schema.gpuTrackName;
        } else if (gpu !== null) {
          trackName = `${gpu.displayName} ${schema.gpuTrackName}${gpu.maybeMachineLabel()}`;
        }
      }
      const uri = `/counter_${ugpu ?? trackId}_${trackId}`;

      ctx.tracks.registerTrack({
        uri,
        description: description ?? undefined,
        tags: {
          kinds: [COUNTER_TRACK_KIND],
          trackIds: [trackId],
          type,
          name: name ?? undefined,
          unit: unit ?? undefined,
          description: description ?? undefined,
        },
        renderer: new TraceProcessorCounterTrack({
          trace: ctx,
          uri,
          unit: unit ?? undefined,
          trackId,
          trackName,
        }),
      });

      counterTracks.push({
        schema,
        gpu,
        gpuDomain,
        domainNode,
        gpuNode,
        trackName,
        baseName,
        uri,
        trackId,
      });
    }

    // Query custom counter groups.
    const groupResult = await ctx.engine.query(`
      select
        group_id as groupId,
        name as groupName,
        track_id as trackId
      from gpu_counter_group
      where name is not null
      order by lower(name), group_id
    `);

    // Map trackId -> {groupId, groupName} for custom group assignment.
    // Also collect unique groups in alphabetical order for sort ordering.
    const trackGroupMap = new Map<
      number,
      {groupId: number; groupName: string}
    >();
    const uniqueGroups = new Map<number, string>();
    const groupIt = groupResult.iter({
      groupId: NUM,
      groupName: STR_NULL,
      trackId: NUM,
    });
    for (; groupIt.valid(); groupIt.next()) {
      if (groupIt.groupName !== null) {
        // Use the first named group for each track.
        if (!trackGroupMap.has(groupIt.trackId)) {
          trackGroupMap.set(groupIt.trackId, {
            groupId: groupIt.groupId,
            groupName: groupIt.groupName,
          });
        }
        if (!uniqueGroups.has(groupIt.groupId)) {
          uniqueGroups.set(groupIt.groupId, groupIt.groupName);
        }
      }
    }

    // Assign sort orders to custom groups: alphabetical, all above leaf
    // tracks so groups appear after ungrouped counter tracks.
    const CUSTOM_GROUP_SORT_BASE = 10000;
    const sortedGroupIds = [...uniqueGroups.entries()]
      .sort((a, b) => a[1].localeCompare(b[1]))
      .map(([id]) => id);
    const groupSortOrder = new Map<number, number>();
    for (let i = 0; i < sortedGroupIds.length; i++) {
      groupSortOrder.set(sortedGroupIds[i]!, CUSTOM_GROUP_SORT_BASE + i);
    }

    // Count ungrouped tracks per type to decide if a sub-group is needed,
    // matching the Frequency pattern: only create a sub-group when
    // there are multiple tracks of the same type.
    const ungroupedCounts = new Map<string, number>();
    const perGpuUngroupedCounts = new Map<string, number>();
    for (const {schema, gpu, domainNode, gpuNode, trackId} of counterTracks) {
      const customGroup = trackGroupMap.get(trackId);
      if (schema.group !== undefined || customGroup !== undefined) {
        continue;
      }
      if (domainNode !== undefined) {
        continue;
      }
      if (gpuNode !== undefined && gpu !== null) {
        const key = `${gpu.ugpu}:${schema.type}`;
        perGpuUngroupedCounts.set(
          key,
          (perGpuUngroupedCounts.get(key) ?? 0) + 1,
        );
      } else {
        ungroupedCounts.set(
          schema.type,
          (ungroupedCounts.get(schema.type) ?? 0) + 1,
        );
      }
    }

    const addCustomCounterGroup = (
      parent: TrackNode,
      cacheScope: string | null,
      customGroup: {groupId: number; groupName: string},
      trackNode: TrackNode,
    ) => {
      const key = `gpu_custom_group_${cacheScope}_${customGroup.groupId}`;
      let groupNode = this.groups.get(key);
      if (!groupNode) {
        const uri =
          cacheScope?.startsWith('ugpu_') || cacheScope?.startsWith('domain_')
            ? `/gpu_group_${cacheScope}_${customGroup.groupId}`
            : `/gpu_group_${customGroup.groupId}`;
        groupNode = new TrackNode({
          uri,
          isSummary: true,
          name: customGroup.groupName,
          collapsed: true,
          sortOrder:
            groupSortOrder.get(customGroup.groupId) ?? CUSTOM_GROUP_SORT_BASE,
        });
        parent.addChildInOrder(groupNode);
        this.groups.set(key, groupNode);
      }
      groupNode.addChildInOrder(trackNode);
    };

    for (const {
      schema,
      gpu,
      gpuDomain,
      domainNode,
      gpuNode,
      trackName,
      baseName,
      uri,
      trackId,
    } of counterTracks) {
      const customGroup = trackGroupMap.get(trackId);
      const isCustomGpuCounter =
        customGroup !== undefined && schema.type === 'gpu_counter';
      const trackNode = new TrackNode({
        uri,
        name: trackName,
        sortOrder:
          domainNode !== undefined || gpuNode !== undefined
            ? 0
            : (gpu?.sortOrder ?? 0),
      });

      if (domainNode !== undefined) {
        if (isCustomGpuCounter) {
          addCustomCounterGroup(
            domainNode,
            `domain_${gpu!.ugpu}_${gpuDomain}`,
            customGroup,
            trackNode,
          );
        } else {
          domainNode.addChildInOrder(trackNode);
        }
        continue;
      }

      // Check if this track has a custom group assignment.
      if (isCustomGpuCounter) {
        if (gpuNode !== undefined && gpu !== null) {
          const scopeId = `ugpu_${gpu.ugpu}`;
          const countersGroup = this.getGroupByName(
            gpuNode,
            schema.group,
            scopeId,
            schema.groupSortOrder,
          );
          addCustomCounterGroup(countersGroup, scopeId, customGroup, trackNode);
          continue;
        }

        const gpuGroup = this.getGpuGroup(ctx);
        const countersGroup = this.getGroupByName(
          gpuGroup,
          schema.group,
          null,
          schema.groupSortOrder,
        );

        // Place track under its custom group within Counters.
        let parent: TrackNode;
        const scopeId =
          gpu !== null
            ? gpu.machine > 0
              ? `${gpu.gpu}_m${gpu.machine}`
              : `${gpu.gpu}`
            : null;
        if (gpu !== null && this.gpuCount > 1) {
          const gpuSubGroupName = `${gpu.displayName} ${schema.group}${gpu.maybeMachineLabel()}`;
          parent = this.getGroupByName(
            countersGroup,
            gpuSubGroupName,
            scopeId,
            gpu.sortOrder,
          );
        } else {
          parent = countersGroup;
        }

        addCustomCounterGroup(parent, scopeId, customGroup, trackNode);
        continue;
      }

      let group = schema.group;
      let groupGpu = gpu;
      if (group === undefined) {
        if (gpuNode !== undefined && gpu !== null) {
          if (
            (perGpuUngroupedCounts.get(`${gpu.ugpu}:${schema.type}`) ?? 0) > 1
          ) {
            group = schema.gpuTrackName ?? baseName;
          }
        } else if ((ungroupedCounts.get(schema.type) ?? 0) > 1) {
          // Multiple tracks of the same ungrouped type: create a sub-group
          // and add tracks directly under it without per-GPU sub-groups,
          // matching how addGpuFreq handles Frequency tracks.
          group = schema.gpuTrackName ?? baseName;
          groupGpu = null;
        }
      }
      this.addToGpuGroup(
        ctx,
        gpuTargets,
        group,
        schema.groupSortOrder,
        groupGpu,
        trackNode,
      );
    }
  }

  private async addSlices(ctx: Trace, gpuTargets: GpuDescriptorTargets) {
    const sliceTypes = GPU_SLICE_SCHEMAS.map((s) => `'${s.type}'`).join(',');

    await using _ = await createPerfettoTable({
      name: '__gpu_tracks_to_create',
      engine: ctx.engine,
      as: `
        with grouped as materialized (
          select
            t.type,
            min(t.name) as name,
            lower(min(t.name)) as lower_name,
            extract_arg(t.dimension_arg_set_id, 'ugpu') as ugpu,
            extract_arg(t.dimension_arg_set_id, 'gpu_hw_queue') as gpu_hw_queue,
            t.machine_id,
            extract_arg(t.source_arg_set_id, 'description') as description,
            min(t.id) minTrackId,
            group_concat(t.id) as trackIds,
            count() as trackCount,
            __max_layout_depth(count(), group_concat(t.id)) as maxDepth,
            extract_arg(t.dimension_arg_set_id, 'gpu') as gpu_id,
            g.name as gpu_name,
            m.name as machine_name,
            m.label_index as machine_label_index
          from _slice_track_summary s
          join track t using (id)
          left join gpu g on extract_arg(t.dimension_arg_set_id, 'ugpu') = g.id
          left join machine m on m.id = t.machine_id
          where t.type in (${sliceTypes})
          group by type, t.track_group_id, ifnull(t.track_group_id, t.id),
            extract_arg(t.dimension_arg_set_id, 'ugpu')
        )
        select * from grouped
        order by lower_name
      `,
    });

    const result = await ctx.engine.query(
      'select * from __gpu_tracks_to_create',
    );

    const schemas = new Map(GPU_SLICE_SCHEMAS.map((x) => [x.type, x]));
    const it = result.iter({
      type: STR,
      name: STR_NULL,
      gpu_id: NUM_NULL,
      gpu_hw_queue: LONG_NULL,
      machine_id: NUM,
      trackIds: STR,
      maxDepth: NUM,
      description: STR_NULL,
      ugpu: NUM_NULL,
      gpu_name: STR_NULL,
      machine_name: STR_NULL,
      machine_label_index: NUM_NULL,
    });
    for (; it.valid(); it.next()) {
      const {
        trackIds: rawTrackIds,
        type,
        name,
        maxDepth,
        description,
        gpu_id: gpuId,
        gpu_hw_queue: gpuHwQueue,
        machine_id: machineId,
        ugpu,
        gpu_name: gpuName,
        machine_name: machineName,
        machine_label_index: machineLabelIndex,
      } = it;
      const schema = schemas.get(type);
      if (schema === undefined) {
        continue;
      }
      const trackIds = rawTrackIds.split(',').map((v) => Number(v));

      if (type === 'gpu_render_stage' && ugpu !== null && gpuHwQueue !== null) {
        const queueTarget = gpuTargets.getGpuHwQueueTarget(ugpu, gpuHwQueue);
        if (queueTarget !== undefined) {
          await queueTarget.bindSliceTracks(trackIds, maxDepth, description);
          continue;
        }
      }

      const gpu =
        gpuId !== null
          ? new Gpu(
              ugpu ?? trackIds[0]!,
              gpuId,
              machineId,
              gpuName ?? undefined,
              machineName ?? undefined,
              machineLabelIndex ?? undefined,
              this.numMachines,
            )
          : null;
      const hasGpuNode =
        gpu !== null && gpuTargets.getGpuNode(gpu.ugpu) !== undefined;
      const trackName = getTrackName({name, kind: SLICE_TRACK_KIND});
      const uri = `/slice_${ugpu ?? trackIds[0]}_${trackIds[0]}`;

      ctx.tracks.registerTrack({
        uri,
        description: description ?? undefined,
        tags: {
          kinds: [SLICE_TRACK_KIND],
          trackIds,
          type,
        },
        renderer: await createTraceProcessorSliceTrack({
          trace: ctx,
          uri,
          maxDepth,
          trackIds,
        }),
      });
      this.addToGpuGroup(
        ctx,
        gpuTargets,
        schema.group,
        schema.groupSortOrder,
        gpu,
        new TrackNode({
          uri,
          name: trackName,
          sortOrder: hasGpuNode ? 0 : (gpu?.sortOrder ?? 0),
        }),
      );
    }
  }

  private async addLogicalQueues(ctx: Trace, gpuTargets: GpuDescriptorTargets) {
    if (!gpuTargets.hasLogicalQueueTargets()) {
      return;
    }

    const distinctQueues = await ctx.engine.query(`
      select
        d.upid,
        d.track_id as trackId,
        d.logical_queue_id as logicalQueueId,
        extract_arg(t.dimension_arg_set_id, 'ugpu') as ugpu
      from (
        select distinct upid, track_id, logical_queue_id
        from gpu_slice
        where upid is not null and logical_queue_id is not null
      ) d
      left join track t on t.id = d.track_id
      order by d.upid, d.track_id, d.logical_queue_id
    `);
    const it = distinctQueues.iter({
      upid: NUM,
      trackId: NUM,
      logicalQueueId: LONG,
      ugpu: NUM_NULL,
    });

    const targets: GpuLogicalQueueTarget[] = [];
    const targetIdxByTarget = new Map<GpuLogicalQueueTarget, number>();
    const claimedValues: string[] = [];
    const trackEventValues: string[] = [];
    for (; it.valid(); it.next()) {
      const target = gpuTargets.getGpuLogicalQueueTarget(
        it.upid,
        it.ugpu,
        it.logicalQueueId,
      );
      if (target === undefined) {
        continue;
      }
      let targetIdx = targetIdxByTarget.get(target);
      if (targetIdx === undefined) {
        targetIdx = targets.length;
        targets.push(target);
        targetIdxByTarget.set(target, targetIdx);
        for (const teTrackId of target.mergeableTrackEventIds) {
          trackEventValues.push(`(${targetIdx}, ${teTrackId})`);
        }
      }
      claimedValues.push(
        `(${targetIdx}, ${it.upid}, ${it.trackId}, ${it.logicalQueueId})`,
      );
    }

    if (claimedValues.length === 0) {
      return;
    }

    const claimedTable = await createPerfettoTable({
      engine: ctx.engine,
      as: `
        with c(target_idx, upid, track_id, logical_queue_id) as (
          values ${claimedValues.join(', ')}
        )
        select * from c
      `,
    });
    ctx.trash.defer(() => {
      void claimedTable[Symbol.asyncDispose]();
    });
    await createPerfettoIndex({
      engine: ctx.engine,
      on: `${claimedTable.name}(upid, track_id, logical_queue_id)`,
    });
    this.claimedLogicalQueuesTable = claimedTable.name;

    const trackEventUnionSql =
      trackEventValues.length > 0
        ? `
            union all
            select
              te.target_idx,
              0 as is_gpu,
              s.depth as orig_depth,
              s.id,
              s.ts,
              s.dur,
              s.name,
              s.category,
              extract_arg(s.arg_set_id, 'correlation_id') as correlation_id,
              s.arg_set_id,
              s.parent_id
            from (
              with te(target_idx, track_id) as (
                values ${trackEventValues.join(', ')}
              )
              select * from te
            ) te
            join slice s on s.track_id = te.track_id
          `
        : '';

    // Ordering by (target_idx, ts, dur desc, is_gpu, orig_depth, id) marks
    // target_idx as Sorted in Dataframe (enabling binary-searched eq/in filters
    // and UnionDataset merging), keeps each target's contiguous row range
    // sorted by ts for slice_mipmap, and nests GPU kernels below enclosing or
    // equal-span TrackEvent annotations even when a kernel has a lower slice id.
    const logicalSlicesTable = await createPerfettoTable({
      engine: ctx.engine,
      as: `
        with
          combined_slices as (
            select
              c.target_idx,
              1 as is_gpu,
              s.depth as orig_depth,
              s.id,
              s.ts,
              s.dur,
              s.name,
              s.category,
              extract_arg(s.arg_set_id, 'correlation_id') as correlation_id,
              s.arg_set_id,
              s.parent_id
            from gpu_slice s
            join ${claimedTable.name} c
              on c.upid = s.upid
              and c.track_id = s.track_id
              and c.logical_queue_id = s.logical_queue_id
            ${trackEventUnionSql}
          )
        select
          target_idx,
          id,
          ts,
          dur,
          internal_layout(ts, dur) over (
            partition by target_idx
            order by
              ts,
              iif(dur < 0, 9223372036854775807, dur) desc,
              is_gpu,
              orig_depth,
              id
            rows between unbounded preceding and current row
          ) as depth,
          name,
          category,
          correlation_id,
          arg_set_id,
          parent_id
        from combined_slices
        order by
          target_idx,
          ts,
          iif(dur < 0, 9223372036854775807, dur) desc,
          is_gpu,
          orig_depth,
          id
      `,
    });
    ctx.trash.defer(() => {
      void logicalSlicesTable[Symbol.asyncDispose]();
    });

    const depthRes = await ctx.engine.query(`
      select target_idx as targetIdx, max(depth) as maxDepth
      from ${logicalSlicesTable.name}
      group by target_idx
    `);
    const maxDepthByTarget = new Map<number, number>();
    for (
      const dit = depthRes.iter({targetIdx: NUM, maxDepth: NUM});
      dit.valid();
      dit.next()
    ) {
      maxDepthByTarget.set(dit.targetIdx, dit.maxDepth);
    }

    const sliceSchema = {
      target_idx: NUM,
      id: NUM,
      ts: LONG,
      dur: LONG,
      depth: NUM,
      name: STR_NULL,
      category: STR_NULL,
      correlation_id: STR_NULL,
      arg_set_id: NUM_NULL,
      parent_id: NUM_NULL,
    };

    for (let targetIdx = 0; targetIdx < targets.length; targetIdx++) {
      const target = targets[targetIdx]!;
      const maxDepth = maxDepthByTarget.get(targetIdx) ?? 0;

      target.bindLogicalQueueTrack(
        ({
          uri: targetUri,
          description,
          trackEventTrackIds,
          upid,
          utid,
          hasCallstacks,
          createDetailsPanel,
        }) => {
          const dataset = new SourceDataset({
            src: logicalSlicesTable.name,
            schema: sliceSchema,
            filter: {
              col: 'target_idx',
              eq: targetIdx,
            },
          });

          return {
            uri: targetUri,
            description: description ?? undefined,
            tags: {
              kinds: [SLICE_TRACK_KIND],
              upid,
              utid: utid ?? undefined,
              ...(trackEventTrackIds.length > 0
                ? {
                    trackIds: trackEventTrackIds,
                    trackEvent: true,
                    hasCallstacks,
                  }
                : {}),
            },
            renderer: SliceTrack.create({
              trace: ctx,
              uri: targetUri,
              dataset,
              initialMaxDepth: maxDepth,
              rootTableName: 'slice',
              sliceName: (row) => (row.name === null ? '[null]' : row.name),
              tooltip: (slice) =>
                renderTooltip(ctx, slice, {
                  title: slice.title,
                  extras:
                    exists(slice.row.category) &&
                    m('', 'Category: ', slice.row.category),
                }),
              detailsPanel: createDetailsPanel
                ? () => createDetailsPanel()
                : () => new ThreadSliceDetailsPanel(ctx),
              colorizer: (row) => {
                if (row.correlation_id) {
                  return getColorForSlice(row.correlation_id, {
                    stripTrailingDigits: false,
                  });
                }
                if (row.name) {
                  return getColorForSlice(row.name);
                }
                return getColorForSlice(`${row.id}`);
              },
            }),
          };
        },
      );
    }
  }
}
