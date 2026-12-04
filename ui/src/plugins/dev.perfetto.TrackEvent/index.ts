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

import type {Trace} from '../../public/trace';
import type {PerfettoPlugin} from '../../public/plugin';
import ProcessThreadGroupsPlugin from '../dev.perfetto.ProcessThreadGroups';
import TraceProcessorTrackPlugin from '../dev.perfetto.TraceProcessorTrack';
import {
  LONG_NULL,
  NUM,
  NUM_NULL,
  STR,
  STR_NULL,
} from '../../trace_processor/query_result';
import {TrackNode} from '../../public/workspace';
import {ensureExists, assertTrue} from '../../base/assert';
import {COUNTER_TRACK_KIND, SLICE_TRACK_KIND} from '../../public/track_kinds';
import {createTraceProcessorSliceTrack} from '../dev.perfetto.TraceProcessorTrack/trace_processor_slice_track';
import {createTraceProcessorStateTrack} from '../dev.perfetto.TraceProcessorTrack/trace_processor_state_track';
import {TraceProcessorCounterTrack} from '../dev.perfetto.TraceProcessorTrack/trace_processor_counter_track';
import {getMachineCount, getTrackName} from '../../public/utils';
import {ThreadSliceDetailsPanel} from '../../components/details/thread_slice_details_tab';
import {TREE_EXPLORER_STATE_SCHEMA} from '../../widgets/tree_explorer';
import {CallstackDetailsSection} from '../dev.perfetto.TraceProcessorTrack/callstack_details_section';
import {z} from 'zod';
import {createPerfettoTable} from '../../trace_processor/sql_utils';
import ThreadPlugin from '../dev.perfetto.Thread';
import ProcessSummaryPlugin from '../dev.perfetto.ProcessSummary';
import TrackDimensionsPlugin from '../dev.perfetto.TrackDimensions';
import {
  type CustomDimension,
  getCustomDimensionChips,
  getCustomDimensions,
  getProcessCustomDimensions,
} from '../dev.perfetto.TrackDimensions/custom_dimensions';
import {
  type Config as SliceTrackSummaryConfig,
  SLICE_TRACK_SUMMARY_KIND,
  GroupSummaryTrack,
} from '../dev.perfetto.ProcessSummary/group_summary_track';
import {TrackEventCallstackFlamegraphTab} from './track_event_callstack_flamegraph';

function createTrackEventDetailsPanel(trace: Trace) {
  return () =>
    new ThreadSliceDetailsPanel(trace, {
      rightSections: [new CallstackDetailsSection(trace)],
    });
}

export const TRACK_EVENT_PLUGIN_STATE_SCHEMA = z.object({
  areaSelectionFlamegraphState: TREE_EXPLORER_STATE_SCHEMA.optional(),
});

export default class TrackEventPlugin implements PerfettoPlugin {
  static readonly id = 'dev.perfetto.TrackEvent';
  static readonly dependencies = [
    ProcessThreadGroupsPlugin,
    TraceProcessorTrackPlugin,
    ThreadPlugin,
    ProcessSummaryPlugin,
    TrackDimensionsPlugin,
  ];

  private parentTrackNodes = new Map<string, TrackNode>();

  async onTraceLoad(ctx: Trace): Promise<void> {
    const numMachines = await getMachineCount(ctx.engine);
    const storage = ctx.registerStorage({
      id: TrackEventPlugin.id,
      schema: TRACK_EVENT_PLUGIN_STATE_SCHEMA,
      defaultValue: {},
    });

    await ctx.engine.query(`include perfetto module viz.summary.track_event;`);

    // Step 1: Materialize track metadata
    // Can be cleaned up at the end of this function as only tables and
    // immediate queries depend on this.
    await using _ = await createPerfettoTable({
      name: '__track_event_tracks',
      engine: ctx.engine,
      as: `
        with machine_cpu_counts as (
          select machine_id, count(*) as cpuCount
          from cpu
          group by machine_id
        )
        select
          g.machine_id as machineId,
          machine.name as machineName,
          machine.label_index as machineLabelIndex,
          ifnull(machine_cpu_counts.cpuCount, 0) as cpuCount,
          ifnull(g.upid, t.upid) as upid,
          g.utid,
          g.parent_id as parentId,
          g.is_counter AS isCounter,
          g.is_state AS isState,
          g.name,
          g.description,
          g.unit,
          g.y_axis_share_key as yAxisShareKey,
          g.builtin_counter_type as builtinCounterType,
          g.has_data AS hasData,
          g.has_children AS hasChildren,
          g.has_callstacks AS hasCallstacks,
          g.min_track_id as minTrackId,
          g.track_ids as trackIds,
          g.order_id as orderId,
          t.name as threadName,
          t.tid as tid,
          ifnull(p.pid, tp.pid) as pid,
          ifnull(p.name, tp.name) as processName,
          (length(g.track_ids) - length(replace(g.track_ids, ',', '')) + 1) as trackCount
        from _track_event_tracks_ordered_groups g
        left join process p using (upid)
        left join thread t using (utid)
        left join process tp on tp.upid = t.upid
        left join machine on machine.id = g.machine_id
        left join machine_cpu_counts using (machine_id)
      `,
    });

    // Step 2: Create shared depth table for slice tracks with multiple trackIds
    await createPerfettoTable({
      name: '__trackevent_track_layout_depth',
      engine: ctx.engine,
      as: `
        select id, t.minTrackId, layout_depth as depth
        from __track_event_tracks t
        join experimental_slice_layout(t.trackIds) s
        where isCounter = 0 and isState = 0 and trackCount > 1
        order by s.id
      `,
    });

    const res = await ctx.engine.query('select * from __track_event_tracks');
    const it = res.iter({
      upid: NUM_NULL,
      utid: NUM_NULL,
      parentId: NUM_NULL,
      isCounter: NUM,
      isState: NUM,
      name: STR_NULL,
      description: STR_NULL,
      unit: STR_NULL,
      yAxisShareKey: STR_NULL,
      builtinCounterType: STR_NULL,
      hasData: NUM,
      hasChildren: NUM,
      hasCallstacks: NUM,
      trackIds: STR,
      orderId: NUM,
      threadName: STR_NULL,
      tid: LONG_NULL,
      pid: LONG_NULL,
      processName: STR_NULL,
      machineId: NUM,
      machineName: STR_NULL,
      machineLabelIndex: NUM_NULL,
      cpuCount: NUM,
    });
    const processGroupsPlugin = ctx.plugins.getPlugin(
      ProcessThreadGroupsPlugin,
    );
    const trackIdToTrackNode = new Map<number, TrackNode>();

    const threads = ctx.plugins.getPlugin(ThreadPlugin).getThreadMap();
    const dimensions = ctx.plugins
      .getPlugin(TrackDimensionsPlugin)
      .getCustomDimensions();
    // Dimensions shown by each node and its ancestors, keyed like
    // trackIdToTrackNode, so children can omit the ones they inherit.
    const trackIdToShownDimensions = new Map<
      number,
      ReadonlyArray<CustomDimension>
    >();

    for (; it.valid(); it.next()) {
      const {
        upid,
        utid,
        parentId,
        isCounter,
        isState,
        name,
        description,
        unit,
        yAxisShareKey,
        builtinCounterType,
        hasData,
        hasChildren,
        hasCallstacks,
        trackIds: rawTrackIds,
        orderId,
        threadName,
        tid,
        pid,
        processName,
        machineName,
        machineLabelIndex,
        cpuCount,
      } = it;

      // Don't add track_event tracks which don't have any data and don't have
      // any children.
      if (!hasData && !hasChildren) {
        continue;
      }

      const kind = isCounter ? COUNTER_TRACK_KIND : SLICE_TRACK_KIND;
      const trackIds = rawTrackIds.split(',').map((v) => Number(v));
      const trackName = getTrackName({
        name,
        utid,
        upid,
        kind,
        threadTrack: utid !== null,
        threadName,
        processName,
        tid,
        pid,
        machineName,
        machineLabelIndex,
        numMachines,
      });
      const uri = `/track_event_${trackIds[0]}`;
      if (hasData && isCounter) {
        // Don't show any builtin counter.
        if (builtinCounterType !== null) {
          continue;
        }
        assertTrue(trackIds.length === 1);
        const trackId = trackIds[0]!;
        ctx.tracks.registerTrack({
          uri,
          description: description ?? undefined,
          tags: {
            kinds: [kind],
            trackIds: [trackIds[0]!],
            upid: upid ?? undefined,
            utid: utid ?? undefined,
            trackEvent: true,
          },
          renderer: new TraceProcessorCounterTrack({
            trace: ctx,
            uri,
            unit: unit ?? undefined,
            // We combine the yAxisShareKey with the parentId to ensure that
            // only tracks under the same parent are grouped.
            yRangeSharingKey:
              yAxisShareKey === null
                ? undefined
                : `trackEvent-${parentId}-${yAxisShareKey}`,
            trackId,
            trackName,
          }),
        });
      } else if (hasData && isState === 1) {
        ctx.tracks.registerTrack({
          uri,
          description: description ?? undefined,
          tags: {
            kinds: [kind],
            trackIds: trackIds,
            upid: upid ?? undefined,
            utid: utid ?? undefined,
            trackEvent: true,
            hasCallstacks: hasCallstacks === 1,
          },
          renderer: await createTraceProcessorStateTrack({
            trace: ctx,
            uri,
            trackId: trackIds[0]!,
            trackName,
          }),
        });
      } else if (hasData) {
        ctx.tracks.registerTrack({
          uri,
          description: description ?? undefined,
          tags: {
            kinds: [kind],
            trackIds: trackIds,
            upid: upid ?? undefined,
            utid: utid ?? undefined,
            trackEvent: true,
            hasCallstacks: hasCallstacks === 1,
          },
          renderer: await createTraceProcessorSliceTrack({
            trace: ctx,
            uri,
            trackIds,
            detailsPanel: createTrackEventDetailsPanel(ctx),
            depthTableName:
              trackIds.length > 1
                ? '__trackevent_track_layout_depth'
                : undefined,
            sliceLayout: trackIds.length > 1 ? {collapsed: true} : undefined,
          }),
        });
      } else {
        // Summary track with no data but has children - use SliceTrackSummary
        const config: SliceTrackSummaryConfig = {
          pidForColor: pid ?? 0,
          upid: upid ?? null,
          utid: utid ?? null,
        };

        const track = new GroupSummaryTrack(
          ctx,
          config,
          cpuCount,
          threads,
          false,
        );
        ctx.tracks.registerTrack({
          uri,
          description: description ?? undefined,
          tags: {
            kinds: [SLICE_TRACK_SUMMARY_KIND],
            trackIds: trackIds,
            upid: upid ?? undefined,
            utid: utid ?? undefined,
            trackEvent: true,
          },
          renderer: track,
        });
      }
      const parent = this.findParentTrackNode(
        ctx,
        processGroupsPlugin,
        trackIdToTrackNode,
        parentId ?? undefined,
        upid ?? undefined,
        utid ?? undefined,
        hasChildren,
      );
      const isGlobalRoot = parentId === null && upid === null && utid === null;
      // Tracks without a parent track live in their process group (if any),
      // which shows the dimensions of the process root tracks.
      const inheritedDimensions =
        parentId !== null
          ? (trackIdToShownDimensions.get(parentId) ?? [])
          : upid !== null
            ? getProcessCustomDimensions(dimensions, upid)
            : [];
      const ownDimensions = getCustomDimensions(dimensions, trackIds);
      const node = new TrackNode({
        name: trackName,
        sortOrder: isGlobalRoot ? 0 : orderId,
        isSummary: hasData === 0,
        uri,
        chips: getCustomDimensionChips(ownDimensions, inheritedDimensions),
      });
      parent.addChildInOrder(node);
      trackIdToTrackNode.set(trackIds[0]!, node);
      trackIdToShownDimensions.set(trackIds[0]!, [
        ...inheritedDimensions,
        ...ownDimensions,
      ]);
    }

    ctx.selection.registerAreaSelectionTab(
      new TrackEventCallstackFlamegraphTab(
        ctx,
        () => storage.get().areaSelectionFlamegraphState,
        (state) => {
          const current = storage.get();
          storage.set({
            ...current,
            areaSelectionFlamegraphState: state,
          });
        },
      ),
    );
  }

  private findParentTrackNode(
    ctx: Trace,
    processGroupsPlugin: ProcessThreadGroupsPlugin,
    trackIdToTrackNode: Map<number, TrackNode>,
    parentId: number | undefined,
    upid: number | undefined,
    utid: number | undefined,
    hasChildren: number,
  ): TrackNode {
    if (parentId !== undefined) {
      return ensureExists(trackIdToTrackNode.get(parentId));
    }
    if (utid !== undefined) {
      return ensureExists(processGroupsPlugin.getGroupForThread(utid));
    }
    if (upid !== undefined) {
      return ensureExists(processGroupsPlugin.getGroupForProcess(upid));
    }
    if (hasChildren) {
      return ctx.defaultWorkspace.tracks;
    }
    const id = `/track_event_root`;
    let node = this.parentTrackNodes.get(id);
    if (node === undefined) {
      node = new TrackNode({
        name: 'Global Track Events',
        isSummary: true,
      });
      ctx.defaultWorkspace.addChildInOrder(node);
      this.parentTrackNodes.set(id, node);
    }
    return node;
  }
}
