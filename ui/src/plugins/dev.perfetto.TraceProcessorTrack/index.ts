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

import m from 'mithril';
import {removeFalsyValues} from '../../base/array_utils';
import {ensureExists} from '../../base/assert';
import {AsyncDisposableStack} from '../../base/disposable_stack';
import {Time} from '../../base/time';
import {
  createAggregationTab,
  createIITable,
} from '../../components/aggregation_adapter';
import {sliceDistributionCellRenderers} from '../../components/details/slice_details';
import {openDistributionTab} from '../../components/distribution_panel';
import {
  metricsFromTableOrSubquery,
  TreeExplorerFetcher,
} from '../../components/tree_explorer_fetcher';
import {TreeExplorerPanel} from '../../components/tree_explorer_panel';
import type {MinimapRow} from '../../public/minimap';
import type {PerfettoPlugin} from '../../public/plugin';
import {areaSelectionKey, type AreaSelection} from '../../public/selection';
import type {Storage, Trace} from '../../public/trace';
import {
  PROCESS_FACET,
  THREAD_FACET,
  TP_COUNTER_FACET,
  TP_SLICE_FACET,
} from '../../public/track';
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
import {escapeSearchQuery} from '../../trace_processor/query_utils';
import {
  TREE_EXPLORER_STATE_SCHEMA,
  updateTreeExplorerState,
} from '../../widgets/tree_explorer';
import ProcessThreadGroupsPlugin from '../dev.perfetto.ProcessThreadGroups';
import StandardGroupsPlugin from '../dev.perfetto.StandardGroups';
import TrackDimensionsPlugin from '../dev.perfetto.TrackDimensions';
import {
  type CustomDimensions,
  getCustomDimensionChips,
  getCustomDimensions,
  getProcessCustomDimensions,
} from '../dev.perfetto.TrackDimensions/custom_dimensions';
import {CounterSelectionAggregator} from './counter_selection_aggregator';
import {COUNTER_TRACK_SCHEMAS} from './counter_tracks';
import {ThreadSliceAggregator} from './thread_slice_aggregator';
import {SLICE_TRACK_SCHEMAS} from './slice_tracks';
import {STATE_TRACK_SCHEMAS} from './state_tracks';
import {TraceProcessorCounterTrack} from './trace_processor_counter_track';
import {createTraceProcessorSliceTrack} from './trace_processor_slice_track';
import {createTraceProcessorStateTrack} from './trace_processor_state_track';
import type {TopLevelTrackGroup, TrackGroupSchema} from './types';
import {z} from 'zod';
import {
  createPerfettoIndex,
  createPerfettoTable,
} from '../../trace_processor/sql_utils';
import {ThreadSliceDetailsPanel} from '../../components/details/thread_slice_details_tab';
import {CallstackDetailsSection} from './callstack_details_section';
import {AsyncMemo, AtomicTaskQueue} from '../../base/async_memo';

export const TRACE_PROCESSOR_TRACK_PLUGIN_STATE_SCHEMA = z.object({
  areaSelectionFlamegraphState: TREE_EXPLORER_STATE_SCHEMA.optional(),
});

type TraceProcessorTrackPluginState = z.infer<
  typeof TRACE_PROCESSOR_TRACK_PLUGIN_STATE_SCHEMA
>;

interface SliceFlamegraphData extends AsyncDisposable {
  readonly fetcher: TreeExplorerFetcher;
}

function createDetailsPanel(trace: Trace, utid: number | null) {
  if (utid === null) {
    return undefined;
  }
  // TrackEvent can end up in this path if it's a "merged" thread track
  // with events from many different sources. In that case, show the callstack
  // panel.
  return () =>
    new ThreadSliceDetailsPanel(trace, {
      rightSections: [new CallstackDetailsSection(trace)],
    });
}

function getDimensionChips(
  dimensions: CustomDimensions,
  trackIds: ReadonlyArray<number>,
  topLevelGroup: TopLevelTrackGroup,
  upid: number | null,
): string[] {
  // Process and thread tracks live in the process group, which already shows
  // the dimensions of the process root tracks.
  const inherited =
    (topLevelGroup === 'PROCESS' || topLevelGroup === 'THREAD') && upid !== null
      ? getProcessCustomDimensions(dimensions, upid)
      : [];
  return getCustomDimensionChips(
    getCustomDimensions(dimensions, trackIds),
    inherited,
  );
}

export default class TraceProcessorTrackPlugin implements PerfettoPlugin {
  static readonly id = 'dev.perfetto.TraceProcessorTrack';
  static readonly dependencies = [
    ProcessThreadGroupsPlugin,
    StandardGroupsPlugin,
    TrackDimensionsPlugin,
  ];

  private groups = new Map<string, TrackNode>();

  async onTraceLoad(ctx: Trace): Promise<void> {
    const storage = ctx.registerStorage({
      id: TraceProcessorTrackPlugin.id,
      schema: TRACE_PROCESSOR_TRACK_PLUGIN_STATE_SCHEMA,
      defaultValue: {},
    });

    await this.addCounters(ctx);
    await this.addSlices(ctx);
    await this.addStates(ctx);
    this.addAggregations(ctx, storage);
    this.addMinimapContentProvider(ctx);
    this.addSearchProviders(ctx);
  }

  private async addCounters(ctx: Trace) {
    const numMachines = await getMachineCount(ctx.engine);
    const dimensions = ctx.plugins
      .getPlugin(TrackDimensionsPlugin)
      .getCustomDimensions();
    const result = await ctx.engine.query(`
      include perfetto module viz.threads;

      with tracks_summary as (
        select
          ct.type,
          ct.name,
          ct.id,
          ct.unit,
          ct.machine_id as machine,
          machine.label_index as machineLabelIndex,
          machine.name as machineName,
          extract_arg(ct.dimension_arg_set_id, 'utid') as utid,
          extract_arg(ct.dimension_arg_set_id, 'upid') as upid,
          extract_arg(ct.dimension_arg_set_id, 'gpu') as gpu_id,
          extract_arg(ct.source_arg_set_id, 'description') as description
        from counter_track ct
        join _counter_track_summary using (id)
        left join machine on machine.id = ct.machine_id
        order by ct.name
      )
      select
        s.*,
        thread.tid,
        thread.name as threadName,
        ifnull(p.pid, tp.pid) as pid,
        ifnull(p.name, tp.name) as processName,
        ifnull(thread.is_main_thread, 0) as isMainThread,
        ifnull(k.is_kernel_thread, 0) AS isKernelThread
      from tracks_summary s
      left join process p on s.upid = p.upid
      left join thread using (utid)
      left join _threads_with_kernel_flag k using (utid)
      left join process tp on thread.upid = tp.upid
      order by lower(s.name)
    `);

    const schemas = new Map(COUNTER_TRACK_SCHEMAS.map((x) => [x.type, x]));
    const it = result.iter({
      id: NUM,
      type: STR,
      name: STR_NULL,
      unit: STR_NULL,
      utid: NUM_NULL,
      upid: NUM_NULL,
      gpu_id: NUM_NULL,
      threadName: STR_NULL,
      processName: STR_NULL,
      tid: LONG_NULL,
      pid: LONG_NULL,
      isMainThread: NUM,
      isKernelThread: NUM,
      machine: NUM,
      machineLabelIndex: NUM_NULL,
      machineName: STR_NULL,
      description: STR_NULL,
    });
    for (; it.valid(); it.next()) {
      const {
        type,
        id: trackId,
        name,
        unit,
        utid,
        upid,
        threadName,
        processName,
        tid,
        pid,
        isMainThread,
        isKernelThread,
        machineLabelIndex,
        machineName,
        description,
      } = it;
      const schema = schemas.get(type);
      if (schema === undefined) {
        continue;
      }
      const {group, topLevelGroup} = schema;
      const trackName = getTrackName({
        name,
        tid,
        threadName,
        pid,
        processName,
        upid,
        utid,
        kind: COUNTER_TRACK_KIND,
        threadTrack: utid !== undefined,
        machineLabelIndex,
        machineName,
        numMachines,
      });
      const uri = `/counter_${trackId}`;

      const maybeDescriptionRenderer = schema.description?.({
        name: trackName ?? undefined,
        description: description ?? undefined,
      });

      ctx.tracks.registerTrack({
        uri,
        description: maybeDescriptionRenderer ?? description ?? undefined,
        tags: {
          kinds: [COUNTER_TRACK_KIND],
          trackIds: [trackId],
          type: type,
          upid: upid ?? undefined,
          utid: utid ?? undefined,
          ...(isKernelThread === 1 && {kernelThread: true}),
        },
        renderer: new TraceProcessorCounterTrack({
          trace: ctx,
          uri,
          yMode: schema.mode,
          yRangeSharingKey: schema.shareYAxis ? it.type : undefined,
          unit: schema.unit ?? unit ?? undefined,
          trackId,
          trackName,
        }),
      });
      this.addTrack(
        ctx,
        topLevelGroup,
        group,
        upid,
        utid,
        new TrackNode({
          uri,
          name: trackName,
          sortOrder: utid !== undefined || upid !== undefined ? 30 : 0,
          chips: [
            ...removeFalsyValues([
              isKernelThread === 0 && isMainThread === 1 && 'main thread',
            ]),
            ...getDimensionChips(dimensions, [trackId], topLevelGroup, upid),
          ],
          facets: [
            TP_COUNTER_FACET.bind({
              trackId,
              unit: schema.unit ?? unit ?? undefined,
            }),
            ...(upid !== null ? [PROCESS_FACET.bind({upid})] : []),
            ...(utid !== null
              ? [
                  THREAD_FACET.bind({
                    utid,
                    isMainThread: isMainThread === 1,
                    isKernelThread: isKernelThread === 1,
                  }),
                ]
              : []),
          ],
        }),
      );
    }
  }

  private async addSlices(ctx: Trace) {
    const numMachines = await getMachineCount(ctx.engine);
    const dimensions = ctx.plugins
      .getPlugin(TrackDimensionsPlugin)
      .getCustomDimensions();
    await ctx.engine.query(`
      include perfetto module viz.threads;
      include perfetto module viz.track_event_callstacks;
    `);

    // Step 1: Materialize track metadata
    // Can be cleaned up at the end of this function as only tables and
    // immediate queries depend on this.
    await using _ = await createPerfettoTable({
      name: '__tracks_to_create',
      engine: ctx.engine,
      as: `
        with
        -- A thread's 'thread_overlapping_slice' overflow tracks share the type
        -- and group_key of its 'thread_execution' track, so they combine into a
        -- single track.
        tracks as (
          select
            t.id,
            t.name,
            t.machine_id,
            extract_arg(t.dimension_arg_set_id, 'utid') as utid,
            extract_arg(t.dimension_arg_set_id, 'upid') as upid,
            extract_arg(t.dimension_arg_set_id, 'gpu') as gpu_id,
            extract_arg(t.source_arg_set_id, 'description') as description,
            iif(t.type = 'thread_overlapping_slice', 'thread_execution', t.type)
              as type,
            iif(
              t.type in ('thread_execution', 'thread_overlapping_slice'),
              'thread_' || extract_arg(t.dimension_arg_set_id, 'utid'),
              iif(t.track_group_id is null,
                  'track_' || t.id,
                  'group_' || t.track_group_id)) as group_key
          from _slice_track_summary s
          join track t using (id)
        ),
        grouped as materialized (
          select
            t.type,
            min(t.name) as name,
            lower(min(t.name)) as lower_name,
            t.utid,
            t.upid,
            t.gpu_id,
            t.machine_id,
            t.description,
            min(t.id) minTrackId,
            group_concat(t.id) as trackIds,
            count() as trackCount,
            max(cs.track_id is not null) as hasCallstacks,
            case t.type
              when 'thread_execution' then 0
              when 'art_method_tracing' then 1
              else 99
            end as track_rank
          from tracks t
          left join _track_event_tracks_with_callstacks cs on cs.track_id = t.id
          group by
            t.type,
            t.upid,
            t.utid,
            t.gpu_id,
            t.machine_id,
            t.group_key
        )
        select
          s.type,
          s.name,
          s.utid,
          ifnull(s.upid, tp.upid) as upid,
          s.gpu_id,
          s.machine_id as machine,
          machine.name as machineName,
          machine.label_index as machineLabelIndex,
          s.minTrackId as minTrackId,
          s.trackIds as trackIds,
          s.trackCount,
          __max_layout_depth(s.trackCount, s.trackIds) as maxDepth,
          thread.tid,
          thread.name as threadName,
          ifnull(p.pid, tp.pid) as pid,
          ifnull(p.name, tp.name) as processName,
          ifnull(thread.is_main_thread, 0) as isMainThread,
          ifnull(k.is_kernel_thread, 0) AS isKernelThread,
          s.description AS description,
          s.hasCallstacks,
          s.track_rank,
          s.lower_name
        from grouped s
        left join process p on s.upid = p.upid
        left join thread using (utid)
        left join _threads_with_kernel_flag k using (utid)
        left join process tp on thread.upid = tp.upid
        left join machine on machine.id = s.machine_id
        order by s.track_rank, lower_name
      `,
    });

    // Step 2: Create shared depth table by joining with
    // experimental_slice_layout
    await createPerfettoTable({
      name: '__tp_track_layout_depth',
      engine: ctx.engine,
      as: `
        select id, minTrackId, layout_depth as depth
        from __tracks_to_create t
        join experimental_slice_layout(t.trackIds) s
        where trackCount > 1
        order by s.id
      `,
    });

    // Step 3: Query materialized table and create tracks
    const result = await ctx.engine.query('select * from __tracks_to_create');

    const schemas = new Map(SLICE_TRACK_SCHEMAS.map((x) => [x.type, x]));
    const it = result.iter({
      type: STR,
      name: STR_NULL,
      utid: NUM_NULL,
      upid: NUM_NULL,
      gpu_id: NUM_NULL,
      machine: NUM,
      machineName: STR_NULL,
      machineLabelIndex: NUM_NULL,
      trackIds: STR,
      maxDepth: NUM,
      tid: LONG_NULL,
      threadName: STR_NULL,
      pid: LONG_NULL,
      processName: STR_NULL,
      isMainThread: NUM,
      isKernelThread: NUM,
      hasCallstacks: NUM,
      description: STR_NULL,
      track_rank: NUM,
      lower_name: STR_NULL,
    });
    for (; it.valid(); it.next()) {
      const {
        trackIds: rawTrackIds,
        type,
        name,
        maxDepth,
        utid,
        upid,
        threadName,
        processName,
        tid,
        pid,
        isMainThread,
        isKernelThread,
        hasCallstacks,
        machineName,
        machineLabelIndex,
        description,
      } = it;
      const schema = schemas.get(type);
      if (schema === undefined) {
        continue;
      }
      const trackIds = rawTrackIds.split(',').map((v) => Number(v));
      const {group, topLevelGroup} = schema;
      const trackName = getTrackName({
        name,
        tid,
        threadName,
        pid,
        processName,
        upid,
        utid,
        kind: SLICE_TRACK_KIND,
        threadTrack: utid !== undefined,
        machineName,
        machineLabelIndex,
        numMachines,
      });
      const uri = `/slice_${trackIds[0]}`;

      // Apply displayName function from schema if available
      const displayName = schema.displayName
        ? schema.displayName(trackName)
        : trackName;

      const maybeDescriptionRenderer = schema.description?.({
        name: trackName ?? undefined,
        description: description ?? undefined,
      });

      ctx.tracks.registerTrack({
        uri,
        description: maybeDescriptionRenderer ?? description ?? undefined,
        tags: {
          kinds: [SLICE_TRACK_KIND],
          trackIds: trackIds,
          type: type,
          upid: upid ?? undefined,
          utid: utid ?? undefined,
          ...(isKernelThread === 1 && {kernelThread: true}),
          ...(isMainThread === 1 && {isMainThread: true}),
          hasCallstacks: hasCallstacks === 1,
        },
        renderer: await createTraceProcessorSliceTrack({
          trace: ctx,
          uri,
          maxDepth,
          trackIds,
          detailsPanel: createDetailsPanel(ctx, utid),
          depthTableName:
            trackIds.length > 1 ? '__tp_track_layout_depth' : undefined,
        }),
      });
      this.addTrack(
        ctx,
        topLevelGroup,
        group,
        upid,
        utid,

        new TrackNode({
          uri,
          name: displayName,
          sortOrder: utid !== undefined || upid !== undefined ? 20 : 0,
          chips: [
            ...removeFalsyValues([
              isKernelThread === 0 && isMainThread === 1 && 'main thread',
            ]),
            ...getDimensionChips(dimensions, trackIds, topLevelGroup, upid),
          ],
          facets: [
            TP_SLICE_FACET.bind({trackIds, rootTable: 'slice'}),
            ...(upid !== null ? [PROCESS_FACET.bind({upid})] : []),
            ...(utid !== null
              ? [
                  THREAD_FACET.bind({
                    utid,
                    isMainThread: isMainThread === 1,
                    isKernelThread: isKernelThread === 1,
                  }),
                ]
              : []),
          ],
        }),
      );
    }
  }

  private async addStates(ctx: Trace) {
    const numMachines = await getMachineCount(ctx.engine);
    const dimensions = ctx.plugins
      .getPlugin(TrackDimensionsPlugin)
      .getCustomDimensions();
    const schemas = new Map(STATE_TRACK_SCHEMAS.map((x) => [x.type, x]));
    const types = STATE_TRACK_SCHEMAS.map((x) => `'${x.type}'`).join(',');
    const result = await ctx.engine.query(`
      select
        t.id,
        t.type,
        t.name,
        machine.name as machineName,
        machine.label_index as machineLabelIndex
      from track t
      left join machine on machine.id = t.machine_id
      where t.type in (${types})
        and exists (select 1 from state s where s.track_id = t.id)
      order by lower(t.name)
    `);
    const it = result.iter({
      id: NUM,
      type: STR,
      name: STR_NULL,
      machineName: STR_NULL,
      machineLabelIndex: NUM_NULL,
    });
    for (; it.valid(); it.next()) {
      const {id: trackId, type, name} = it;
      const schema = schemas.get(type);
      if (schema === undefined) {
        continue;
      }
      const {group, topLevelGroup} = schema;
      const trackName = getTrackName({
        name: name ?? `${type} ${trackId}`,
        machineName: it.machineName,
        machineLabelIndex: it.machineLabelIndex,
        numMachines,
      });
      const uri = `/state_${trackId}`;
      ctx.tracks.registerTrack({
        uri,
        tags: {
          kinds: [SLICE_TRACK_KIND],
          trackIds: [trackId],
          type,
        },
        renderer: await createTraceProcessorStateTrack({
          trace: ctx,
          uri,
          trackId,
          trackName,
        }),
      });
      this.addTrack(
        ctx,
        topLevelGroup,
        group,
        null,
        null,
        new TrackNode({
          uri,
          name: trackName,
          chips: getDimensionChips(dimensions, [trackId], topLevelGroup, null),
        }),
      );
    }
  }

  private addTrack(
    ctx: Trace,
    topLevelGroup: TopLevelTrackGroup,
    group: string | TrackGroupSchema | undefined,
    upid: number | null,
    utid: number | null,
    track: TrackNode,
  ) {
    switch (topLevelGroup) {
      case 'PROCESS': {
        const process = ensureExists(
          ctx.plugins
            .getPlugin(ProcessThreadGroupsPlugin)
            .getGroupForProcess(ensureExists(upid)),
        );
        this.getGroupByName(process, group, upid).addChildInOrder(track);
        break;
      }
      case 'THREAD': {
        const thread = ensureExists(
          ctx.plugins
            .getPlugin(ProcessThreadGroupsPlugin)
            .getGroupForThread(ensureExists(utid)),
        );
        this.getGroupByName(thread, group, utid).addChildInOrder(track);
        break;
      }
      case undefined: {
        this.getGroupByName(
          ctx.defaultWorkspace.tracks,
          group,
          upid,
        ).addChildInOrder(track);
        break;
      }
      default: {
        const standardGroupsPlugin =
          ctx.plugins.getPlugin(StandardGroupsPlugin);
        const standardGroup = standardGroupsPlugin.getOrCreateStandardGroup(
          ctx.defaultWorkspace,
          topLevelGroup,
        );

        this.getGroupByName(standardGroup, group, null).addChildInOrder(track);
        break;
      }
    }
  }

  private getGroupByName(
    node: TrackNode,
    group: string | TrackGroupSchema | undefined,
    scopeId: number | null,
  ) {
    if (group === undefined) {
      return node;
    }
    // This is potentially dangerous - ids MUST be unique within the entire
    // workspace - this seems to indicate that we could end up duplicating ids in
    // different nodes.
    const name = typeof group === 'string' ? group : group.name;
    const expanded =
      typeof group === 'string' ? false : (group.expanded ?? false);
    const groupId = `tp_group_${scopeId}_${name.toLowerCase().replace(' ', '_')}`;
    const groupNode = this.groups.get(groupId);
    if (groupNode) {
      return groupNode;
    }
    const newGroup = new TrackNode({
      uri: `/${group}`,
      isSummary: true,
      name,
      collapsed: !expanded,
    });
    node.addChildInOrder(newGroup);
    this.groups.set(groupId, newGroup);
    return newGroup;
  }

  private addAggregations(
    ctx: Trace,
    storage: Storage<TraceProcessorTrackPluginState>,
  ) {
    ctx.selection.registerAreaSelectionTab(
      createAggregationTab(ctx, new CounterSelectionAggregator()),
    );
    ctx.selection.registerAreaSelectionTab(
      createAggregationTab(ctx, new ThreadSliceAggregator(ctx)),
    );
    ctx.selection.registerAreaSelectionTab(
      this.createSliceFlameGraphPanel(ctx, storage),
    );
  }

  private createSliceFlameGraphPanel(
    trace: Trace,
    storage: Storage<TraceProcessorTrackPluginState>,
  ) {
    const queue = new AtomicTaskQueue();
    const memo = new AsyncMemo<SliceFlamegraphData | undefined>(queue);

    return {
      id: 'slice_flamegraph_selection',
      name: 'Slice Flamegraph',
      render: (selection: AreaSelection) => {
        const selectionKey = areaSelectionKey(selection);
        const {isPending, data: computed} = memo.use({
          key: {
            selection: selectionKey,
          },
          compute: () =>
            this.computeSliceFlamegraph(trace, queue, selection, storage),
        });

        // No data returned, return undefined to hide the tab.
        if (computed === undefined && !isPending) {
          return undefined;
        }
        return {
          isLoading: isPending,
          content:
            computed &&
            m(TreeExplorerPanel, {
              fetcher: computed.fetcher,
              state: storage.get().areaSelectionFlamegraphState,
              onStateChange: (state) => {
                const current = storage.get();
                storage.set({
                  ...current,
                  areaSelectionFlamegraphState: state,
                });
              },
            }),
        };
      },
    };
  }

  private async computeSliceFlamegraph(
    trace: Trace,
    queue: AtomicTaskQueue,
    currentSelection: AreaSelection,
    storage: Storage<TraceProcessorTrackPluginState>,
  ): Promise<SliceFlamegraphData | undefined> {
    const trackIds = [];
    for (const trackInfo of currentSelection.tracks) {
      if (!trackInfo?.tags?.kinds?.includes(SLICE_TRACK_KIND)) {
        continue;
      }
      if (trackInfo.tags?.trackIds === undefined) {
        continue;
      }
      trackIds.push(...trackInfo.tags.trackIds);
    }
    if (trackIds.length === 0) {
      return undefined;
    }

    const dataset = new SourceDataset({
      src: `
        select
          id,
          iif(dur = -1, trace_end() - ts, dur) as dur,
          ts,
          parent_id,
          name
        from slice
        where track_id in (${trackIds.join(',')})
      `,
      schema: {
        id: NUM,
        ts: LONG,
        dur: LONG,
        parent_id: NUM_NULL,
        name: STR_NULL,
      },
    });

    await using disposables = new AsyncDisposableStack();
    const iiTable = disposables.use(
      await createIITable(
        trace.engine,
        dataset,
        currentSelection.start,
        currentSelection.end,
      ),
    );
    // Only keep slices reachable from a root so that every remaining slice's
    // parent is also present.
    const nodesTable = disposables.use(
      await createPerfettoTable({
        engine: trace.engine,
        as: `
          GRAPH DFS TREE
            NODES ${iiTable.name}
            EDGES (
              SELECT parent_id AS src, id AS dst
              FROM ${iiTable.name}
            )
            FROM (SELECT id FROM ${iiTable.name} WHERE parent_id IS NULL)
          |> ORDER BY id
        `,
      }),
    );
    // Will be automatically cleaned up when `nodesTable` is dropped.
    await createPerfettoIndex({
      engine: trace.engine,
      on: `${nodesTable.name}(parent_id)`,
    });

    // Reuse the flamegraph's source dataset and add a time-window filter so
    // "Find matching slices" reflects the same events the user is looking at.
    const distributionDataset = new SourceDataset({
      src: `
        select * from (${dataset.query()})
        where ts < ${currentSelection.end}
          and ts + dur > ${currentSelection.start}
      `,
      schema: dataset.schema,
    });

    const metrics = metricsFromTableOrSubquery({
      tableOrSubquery: `(
        select *
        from _viz_slice_ancestor_agg!(
          (
            select s.id, s.dur
            from ${nodesTable.name} s
            left join ${nodesTable.name} t on t.parent_id = s.id
            where t.id is null
          ),
          ${nodesTable.name}
        )
      )`,
      tableMetrics: [
        {
          name: 'Duration',
          unit: 'ns',
          columnName: 'self_dur',
        },
        {
          name: 'Samples',
          unit: '',
          columnName: 'self_count',
        },
      ],
      dependencySql: 'include perfetto module viz.slices;',
      aggregatableProperties: [
        {
          name: 'simple_count',
          displayName: 'Slice Count',
          mergeAggregation: 'SUM',
          isVisible: (_) => true,
        },
      ],
      optionalActions: [
        {
          name: 'Find matching slices',
          icon: 'search',
          category: 'DRILL',
          description:
            'Open the duration distribution of all slices with this name in ' +
            'the selection.',
          execute: ({node}) => {
            if (node === undefined) return;
            openDistributionTab(trace, {
              title: `${node.name} (in selection)`,
              dataset: distributionDataset,
              filter: {col: 'name', eq: node.name},
              valueColumn: 'dur',
              idColumn: 'id',
              sqlTable: 'slice',
              displayColumns: ['ts', 'dur'],
              cellRenderers: sliceDistributionCellRenderers(trace),
            });
          },
        },
      ],
      nameColumnLabel: 'Slice Name',
    });
    const current = storage.get();
    storage.set({
      ...current,
      areaSelectionFlamegraphState: updateTreeExplorerState(
        current.areaSelectionFlamegraphState,
        metrics,
      ),
    });
    // The fetcher is created here, next to the metrics it serves, and moved
    // into the returned object: it dies with this generation, so its virtual
    // tables (which read from `nodesTable`) never outlive the tables themselves.
    const fetcher = new TreeExplorerFetcher(trace, metrics, queue);
    // Move the resources into the returned object: the implicit scope-exit
    // dispose becomes a no-op on the happy path, and cleans up if anything
    // above throws.
    const owned = disposables.move();
    return {
      fetcher,
      [Symbol.asyncDispose]: async () => {
        // Dispose the fetcher first: its virtual tables are built from the
        // tables `owned` drops. Its disposal is queued, so it lands after any
        // in-flight query against those tables.
        fetcher[Symbol.dispose]();
        await owned[Symbol.asyncDispose]();
      },
    };
  }

  private addMinimapContentProvider(ctx: Trace) {
    ctx.minimap.registerContentProvider({
      priority: 1,
      getData: async (timeSpan, resolution) => {
        const traceSpan = timeSpan.toTimeSpan();
        const sliceResult = await ctx.engine.query(`
              SELECT
                bucket,
                upid,
                SUM(utid_load) AS load
              FROM thread
              INNER JOIN (
                SELECT
                  IFNULL(CAST((ts - ${traceSpan.start}) / ${resolution} AS INT), 0) AS bucket,
                  -- Divide before summing to avoid overflowing duration totals.
                  SUM(dur / CAST(${resolution} AS FLOAT)) AS utid_load,
                  utid
                FROM slice
                INNER JOIN thread_track ON slice.track_id = thread_track.id
                GROUP BY
                  bucket,
                  utid
              ) USING(utid)
              WHERE
                upid IS NOT NULL
              GROUP BY
                bucket,
                upid;
            `);

        const slicesData = new Map<number, MinimapRow>();
        const it = sliceResult.iter({bucket: LONG, upid: NUM, load: NUM});
        for (; it.valid(); it.next()) {
          const bucket = it.bucket;
          const upid = it.upid;
          const load = it.load;

          const ts = Time.add(traceSpan.start, resolution * bucket);

          let loadArray = slicesData.get(upid);
          if (loadArray === undefined) {
            loadArray = [];
            slicesData.set(upid, loadArray);
          }
          loadArray.push({ts, dur: resolution, load});
        }

        // Sort rows to match timeline ordering using actual workspace track order
        const processGroupsPlugin = ctx.plugins.getPlugin(
          ProcessThreadGroupsPlugin,
        );
        const topLevelTracks = ctx.defaultWorkspace.children;
        const upidOrderMap = new Map<number, number>();

        // Get the position of each upid's process group in the top-level tracks
        // Only include upids that have corresponding track groups
        for (const upid of slicesData.keys()) {
          const processGroup = processGroupsPlugin.getGroupForProcess(upid);
          if (processGroup) {
            const orderIndex = topLevelTracks.indexOf(processGroup);
            if (orderIndex >= 0) {
              upidOrderMap.set(upid, orderIndex);
            }
          }
        }

        // Create rows array and sort by workspace track order
        // Only process upids that have valid track groups
        const rows: MinimapRow[] = [];
        const sortedUpids = Array.from(upidOrderMap.keys()).sort((a, b) => {
          const orderA = ensureExists(upidOrderMap.get(a));
          const orderB = ensureExists(upidOrderMap.get(b));
          return orderA - orderB;
        });

        for (const upid of sortedUpids) {
          const row = slicesData.get(upid);
          if (row) {
            rows.push(row);
          }
        }
        return rows;
      },
    });
  }

  private addSearchProviders(ctx: Trace) {
    ctx.search.registerSearchProvider({
      name: 'Slices by name',
      selectTracks(tracks) {
        return tracks
          .filter((t) => t.tags?.kinds?.includes(SLICE_TRACK_KIND))
          .filter((t) =>
            t.renderer.getDataset?.()?.implements({name: STR_NULL}),
          );
      },
      async getSearchFilter(searchTerm) {
        return {
          where: `name GLOB ${escapeSearchQuery(searchTerm)}`,
          columns: {name: STR_NULL},
        };
      },
    });

    ctx.search.registerSearchProvider({
      name: 'Slices by id',
      selectTracks(tracks) {
        return tracks
          .filter((t) => t.tags?.kinds?.includes(SLICE_TRACK_KIND))
          .filter((t) => t.renderer.getDataset?.()?.implements({id: NUM_NULL}));
      },
      async getSearchFilter(searchTerm) {
        // Attempt to parse the search term as an integer.
        const id = Number(searchTerm);

        // Note: Number.isInteger also returns false for NaN.
        if (!Number.isInteger(id)) {
          return undefined;
        }

        return {
          where: `id = ${searchTerm}`,
        };
      },
    });

    ctx.search.registerSearchProvider({
      name: 'Slice arguments',
      selectTracks(tracks) {
        return tracks
          .filter((t) => t.tags?.kinds?.includes(SLICE_TRACK_KIND))
          .filter((t) =>
            t.renderer.getDataset?.()?.implements({arg_set_id: NUM_NULL}),
          );
      },
      async getSearchFilter(searchTerm) {
        const searchLiteral = escapeSearchQuery(searchTerm);
        return {
          join: `args USING(arg_set_id)`,
          where: `
            args.string_value GLOB ${searchLiteral}
            OR
            args.key GLOB ${searchLiteral}
          `,
          columns: {arg_set_id: NUM_NULL},
        };
      },
    });

    // Facet-based search provider for pure ECS TrackNodes tagged with
    // TP_SLICE_FACET (without requiring getDataset()).
    ctx.search.registerNodeSearchProvider({
      name: 'TP slice facet tracks',
      async search(nodes, searchTerm, engine) {
        const trackKeyByTpTrackId = new Map<number, string>();
        for (const node of nodes) {
          if (node.uri !== undefined) continue;
          const facet = node.getFacet(TP_SLICE_FACET);
          if (facet !== undefined && (facet.rootTable ?? 'slice') === 'slice') {
            for (const tid of facet.trackIds) {
              trackKeyByTpTrackId.set(tid, node.key);
            }
          }
        }
        if (trackKeyByTpTrackId.size === 0) return [];

        const trackIdList = Array.from(trackKeyByTpTrackId.keys()).join(',');
        const searchLiteral = escapeSearchQuery(searchTerm);
        const parsedId = Number(searchTerm);
        const idClause = Number.isInteger(parsedId)
          ? `OR slice.id = ${parsedId}`
          : '';

        const res = await engine.query(`
          SELECT DISTINCT
            slice.id AS id,
            slice.ts AS ts,
            slice.track_id AS trackId
          FROM slice
          LEFT JOIN args USING (arg_set_id)
          WHERE slice.track_id IN (${trackIdList})
            AND (
              slice.name GLOB ${searchLiteral}
              ${idClause}
              OR args.string_value GLOB ${searchLiteral}
              OR args.key GLOB ${searchLiteral}
            )
          ORDER BY slice.ts
        `);

        const matches = [];
        const it = res.iter({id: NUM, ts: LONG, trackId: NUM});
        for (; it.valid(); it.next()) {
          const trackKey = trackKeyByTpTrackId.get(it.trackId);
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
}
