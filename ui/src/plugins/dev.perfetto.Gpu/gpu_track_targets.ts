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

import {ThreadSliceDetailsPanel} from '../../components/details/thread_slice_details_tab';
import type {TrackEventDetailsPanel} from '../../public/details_panel';
import type {Trace} from '../../public/trace';
import type {Track} from '../../public/track';
import {SLICE_TRACK_KIND} from '../../public/track_kinds';
import {getTrackName} from '../../public/utils';
import {TrackNode} from '../../public/workspace';
import {
  LONG_NULL,
  NUM,
  NUM_NULL,
  STR,
  STR_NULL,
} from '../../trace_processor/query_result';
import ProcessThreadGroupsPlugin from '../dev.perfetto.ProcessThreadGroups';
import StandardGroupsPlugin from '../dev.perfetto.StandardGroups';
import {CallstackDetailsSection} from '../dev.perfetto.TraceProcessorTrack/callstack_details_section';
import {createTraceProcessorSliceTrack} from '../dev.perfetto.TraceProcessorTrack/trace_processor_slice_track';

export interface GpuDescriptorDimensions {
  readonly ugpu: number | null;
  readonly gpuDomain: bigint | null;
  readonly gpuHwQueue: bigint | null;
  readonly gpuLogicalQueue: bigint | null;
}

export interface GpuHwQueueTarget {
  bindSliceTracks(
    gpuTrackIds: ReadonlyArray<number>,
    maxDepth: number,
    gpuDescription: string | null,
  ): Promise<void> | void;
}

export interface GpuLogicalQueueBindContext {
  readonly uri: string;
  readonly description: string | null;
  readonly trackEventTrackIds: ReadonlyArray<number>;
  readonly upid: number;
  readonly utid: number | null;
  readonly hasCallstacks: boolean;
  readonly createDetailsPanel?: () => TrackEventDetailsPanel;
}

export interface GpuLogicalQueueTarget {
  readonly mergeableTrackEventIds: ReadonlyArray<number>;
  bindLogicalQueueTrack(
    createTrack: (bindCtx: GpuLogicalQueueBindContext) => Track,
  ): void;
}

export interface GpuDescriptorTargets<
  TNode = TrackNode,
  THwQueue = GpuHwQueueTarget,
  TLogicalQueue = GpuLogicalQueueTarget,
> {
  getGpuNode(ugpu: number): TNode | undefined;
  getGpuDomainNode(ugpu: number, gpuDomain: bigint): TNode | undefined;
  getGpuHwQueueTarget(ugpu: number, gpuHwQueue: bigint): THwQueue | undefined;
  hasLogicalQueueTargets(): boolean;
  getGpuLogicalQueueTarget(
    upid: number,
    ugpu: number | null,
    gpuLogicalQueue: bigint,
  ): TLogicalQueue | undefined;
}

export interface StagedGpuDescriptorTargets {
  readonly targets: GpuDescriptorTargets;
  completeTraceLoad(): void;
}

function addUniqueCandidate<K, T>(
  map: Map<K, T | null>,
  key: K,
  value: T,
): void {
  map.set(key, map.has(key) ? null : value);
}

interface ScopedSlot<T> {
  global?: T | null;
  scoped?: T | null;
}

function addCandidate<T>(
  map: Map<string, ScopedSlot<T>>,
  key: string,
  value: T,
  isGlobal: boolean,
): void {
  let slot = map.get(key);
  if (slot === undefined) {
    slot = {};
    map.set(key, slot);
  }
  if (isGlobal) {
    slot.global = slot.global === undefined ? value : null;
  } else {
    slot.scoped = slot.scoped === undefined ? value : null;
  }
}

function resolveCandidate<T>(
  map: Map<string, ScopedSlot<T>>,
  key: string,
): T | undefined {
  const slot = map.get(key);
  if (slot === undefined) {
    return undefined;
  }
  if (slot.global !== undefined) {
    return slot.global ?? undefined;
  }
  return slot.scoped ?? undefined;
}

export class GpuDescriptorTargetsBuilder<
  TNode = TrackNode,
  THwQueue = GpuHwQueueTarget,
  TLogicalQueue = GpuLogicalQueueTarget,
> {
  private readonly dimsByTrackId = new Map<number, GpuDescriptorDimensions>();
  private readonly gpuNodes = new Map<number, TNode | null>();
  private readonly domainNodes = new Map<string, ScopedSlot<TNode>>();
  private readonly hwQueueTargets = new Map<string, ScopedSlot<THwQueue>>();
  private readonly logicalQueueTargets = new Map<
    string,
    TLogicalQueue | null
  >();

  addTrack(args: {
    readonly trackId: number;
    readonly trackIds?: ReadonlyArray<number>;
    readonly parentId: number | null;
    readonly upid: number | null;
    readonly utid: number | null;
    readonly dims: GpuDescriptorDimensions;
    readonly node: TNode;
    readonly createHwQueueTarget: () => THwQueue;
    readonly createLogicalQueueTarget?: () => TLogicalQueue;
  }): void {
    const {
      trackId,
      trackIds,
      parentId,
      upid,
      utid,
      dims,
      node,
      createHwQueueTarget,
      createLogicalQueueTarget,
    } = args;
    this.dimsByTrackId.set(trackId, dims);
    if (trackIds !== undefined) {
      for (const id of trackIds) {
        this.dimsByTrackId.set(id, dims);
      }
    }

    const parentDims =
      parentId !== null ? this.dimsByTrackId.get(parentId) : undefined;
    const isGlobal = upid === null && utid === null;

    if (dims.gpuLogicalQueue !== null) {
      if (
        createLogicalQueueTarget !== undefined &&
        upid !== null &&
        utid === null &&
        (parentDims?.gpuLogicalQueue !== dims.gpuLogicalQueue ||
          parentDims?.ugpu !== dims.ugpu)
      ) {
        const gpuPart = dims.ugpu !== null ? `${dims.ugpu}` : '*';
        addUniqueCandidate(
          this.logicalQueueTargets,
          `${upid}:${gpuPart}:${dims.gpuLogicalQueue}`,
          createLogicalQueueTarget(),
        );
      }
      return;
    }

    if (dims.ugpu === null) {
      return;
    }

    if (dims.gpuHwQueue !== null) {
      if (
        parentDims?.ugpu !== dims.ugpu ||
        parentDims?.gpuHwQueue !== dims.gpuHwQueue
      ) {
        addCandidate(
          this.hwQueueTargets,
          `${dims.ugpu}:${dims.gpuHwQueue}`,
          createHwQueueTarget(),
          isGlobal,
        );
      }
    } else if (dims.gpuDomain !== null) {
      if (
        parentDims?.ugpu !== dims.ugpu ||
        parentDims?.gpuDomain !== dims.gpuDomain
      ) {
        addCandidate(
          this.domainNodes,
          `${dims.ugpu}:${dims.gpuDomain}`,
          node,
          isGlobal,
        );
      }
    } else if (isGlobal && parentDims?.ugpu !== dims.ugpu) {
      addUniqueCandidate(this.gpuNodes, dims.ugpu, node);
    }
  }

  build(): GpuDescriptorTargets<TNode, THwQueue, TLogicalQueue> {
    const {gpuNodes, domainNodes, hwQueueTargets, logicalQueueTargets} = this;
    const hasLogicalQueues = [...logicalQueueTargets.values()].some(
      (v) => v !== null,
    );
    return {
      getGpuNode(ugpu: number): TNode | undefined {
        return gpuNodes.get(ugpu) ?? undefined;
      },
      getGpuDomainNode(ugpu: number, gpuDomain: bigint): TNode | undefined {
        return resolveCandidate(domainNodes, `${ugpu}:${gpuDomain}`);
      },
      getGpuHwQueueTarget(
        ugpu: number,
        gpuHwQueue: bigint,
      ): THwQueue | undefined {
        return resolveCandidate(hwQueueTargets, `${ugpu}:${gpuHwQueue}`);
      },
      hasLogicalQueueTargets(): boolean {
        return hasLogicalQueues;
      },
      getGpuLogicalQueueTarget(
        upid: number,
        ugpu: number | null,
        gpuLogicalQueue: bigint,
      ): TLogicalQueue | undefined {
        if (ugpu !== null) {
          const exactKey = `${upid}:${ugpu}:${gpuLogicalQueue}`;
          if (logicalQueueTargets.has(exactKey)) {
            return logicalQueueTargets.get(exactKey) ?? undefined;
          }
        }
        return (
          logicalQueueTargets.get(`${upid}:*:${gpuLogicalQueue}`) ?? undefined
        );
      },
    };
  }
}

interface RawGpuDescriptorRow {
  readonly minTrackId: number;
  readonly trackIds: ReadonlyArray<number>;
  readonly parentId: number | null;
  readonly orderId: number;
  readonly upid: number | null;
  readonly utid: number | null;
  readonly name: string | null;
  readonly description: string | null;
  readonly isCounter: boolean;
  readonly isState: boolean;
  readonly hasData: boolean;
  readonly hasChildren: boolean;
  readonly hasCallstacks: boolean;
  readonly threadName: string | null;
  readonly tid: bigint | null;
  readonly pid: bigint | null;
  readonly processName: string | null;
  readonly machineName: string | null;
  readonly machineLabelIndex: number | null;
  readonly ugpu: number | null;
  readonly gpuDomain: bigint | null;
  readonly gpuHwQueue: bigint | null;
  readonly gpuLogicalQueue: bigint | null;
}

function sortRowsTopologically(
  rows: ReadonlyArray<RawGpuDescriptorRow>,
): RawGpuDescriptorRow[] {
  const byTrackId = new Map<number, RawGpuDescriptorRow>();
  for (const row of rows) {
    for (const id of row.trackIds) {
      byTrackId.set(id, row);
    }
  }
  const visited = new Set<number>();
  const visiting = new Set<number>();
  const ordered: RawGpuDescriptorRow[] = [];
  const visit = (row: RawGpuDescriptorRow) => {
    if (visited.has(row.minTrackId) || visiting.has(row.minTrackId)) {
      return;
    }
    visiting.add(row.minTrackId);
    if (row.parentId !== null) {
      const parent = byTrackId.get(row.parentId);
      if (parent !== undefined) {
        visit(parent);
      }
    }
    visiting.delete(row.minTrackId);
    visited.add(row.minTrackId);
    ordered.push(row);
  };
  for (const row of rows) {
    visit(row);
  }
  return ordered;
}

export async function loadGpuDescriptorTargets(
  ctx: Trace,
  numMachines: number,
): Promise<StagedGpuDescriptorTargets> {
  const builder = new GpuDescriptorTargetsBuilder();
  const hasAnyGpuDims = await ctx.engine.query(`
    select 1
    from args
    where key in ('ugpu', 'gpu_domain', 'gpu_hw_queue', 'gpu_logical_queue')
    limit 1
  `);
  if (hasAnyGpuDims.numRows() === 0) {
    return {
      targets: builder.build(),
      completeTraceLoad: () => {},
    };
  }

  await ctx.engine.query(`include perfetto module viz.summary.track_event;`);
  const res = await ctx.engine.query(`
    select
      g.min_track_id as minTrackId,
      g.track_ids as rawTrackIds,
      g.parent_id as parentId,
      g.order_id as orderId,
      ifnull(g.upid, th.upid) as upid,
      g.utid,
      g.name,
      g.description,
      g.is_counter as isCounter,
      g.is_state as isState,
      g.has_data as hasData,
      g.has_children as hasChildren,
      g.has_callstacks as hasCallstacks,
      th.name as threadName,
      th.tid as tid,
      ifnull(p.pid, tp.pid) as pid,
      ifnull(p.name, tp.name) as processName,
      m.name as machineName,
      m.label_index as machineLabelIndex,
      extract_arg(t.dimension_arg_set_id, 'ugpu') as ugpu,
      extract_arg(t.dimension_arg_set_id, 'gpu_domain') as gpuDomain,
      extract_arg(t.dimension_arg_set_id, 'gpu_hw_queue') as gpuHwQueue,
      extract_arg(t.dimension_arg_set_id, 'gpu_logical_queue') as gpuLogicalQueue
    from _track_event_tracks_ordered_groups g
    join track t on t.id = g.min_track_id
    left join process p on p.upid = g.upid
    left join thread th on th.utid = g.utid
    left join process tp on tp.upid = th.upid
    left join machine m on m.id = g.machine_id
    where
      t.dimension_arg_set_id is not null
      and ifnull(extract_arg(t.source_arg_set_id, 'is_root_in_scope'), 0) = 0
      and (
        ugpu is not null
        or gpuDomain is not null
        or gpuHwQueue is not null
        or gpuLogicalQueue is not null
      )
    order by minTrackId
  `);

  const rawRows: RawGpuDescriptorRow[] = [];
  const it = res.iter({
    minTrackId: NUM,
    rawTrackIds: STR,
    parentId: NUM_NULL,
    orderId: NUM,
    upid: NUM_NULL,
    utid: NUM_NULL,
    name: STR_NULL,
    description: STR_NULL,
    isCounter: NUM,
    isState: NUM,
    hasData: NUM,
    hasChildren: NUM,
    hasCallstacks: NUM,
    threadName: STR_NULL,
    tid: LONG_NULL,
    pid: LONG_NULL,
    processName: STR_NULL,
    machineName: STR_NULL,
    machineLabelIndex: NUM_NULL,
    ugpu: NUM_NULL,
    gpuDomain: LONG_NULL,
    gpuHwQueue: LONG_NULL,
    gpuLogicalQueue: LONG_NULL,
  });
  for (; it.valid(); it.next()) {
    rawRows.push({
      minTrackId: it.minTrackId,
      trackIds: it.rawTrackIds.split(',').map((v) => Number(v)),
      parentId: it.parentId,
      orderId: it.orderId,
      upid: it.upid,
      utid: it.utid,
      name: it.name,
      description: it.description,
      isCounter: Boolean(it.isCounter),
      isState: it.isState === 1,
      hasData: Boolean(it.hasData),
      hasChildren: Boolean(it.hasChildren),
      hasCallstacks: it.hasCallstacks === 1,
      threadName: it.threadName,
      tid: it.tid,
      pid: it.pid,
      processName: it.processName,
      machineName: it.machineName,
      machineLabelIndex: it.machineLabelIndex,
      ugpu: it.ugpu,
      gpuDomain: it.gpuDomain,
      gpuHwQueue: it.gpuHwQueue,
      gpuLogicalQueue: it.gpuLogicalQueue,
    });
  }

  if (rawRows.length === 0) {
    return {
      targets: builder.build(),
      completeTraceLoad: () => {},
    };
  }

  const createDetailsPanel = () =>
    new ThreadSliceDetailsPanel(ctx, {
      rightSections: [new CallstackDetailsSection(ctx)],
    });

  interface StagedEntry {
    readonly row: RawGpuDescriptorRow;
    readonly uri: string;
    readonly trackName: string;
    readonly stagingNode: TrackNode;
    mergedTrack?: Track;
    readonly extraChildTracks: Track[];
    materializedNode?: TrackNode;
  }

  const stagedEntries: StagedEntry[] = [];
  const entryByTrackId = new Map<number, StagedEntry>();
  for (const row of sortRowsTopologically(rawRows)) {
    const uri = `/track_event_${row.trackIds[0]}`;
    const canMerge = !row.isCounter && !row.isState;
    const trackName = getTrackName({
      name: row.name,
      utid: row.utid,
      upid: row.upid,
      kind: SLICE_TRACK_KIND,
      threadTrack: row.utid !== null,
      threadName: row.threadName,
      processName: row.processName,
      tid: row.tid,
      pid: row.pid,
      machineName: row.machineName,
      machineLabelIndex: row.machineLabelIndex,
      numMachines,
    });
    const stagingNode = new TrackNode({
      uri: `/gpu_staging_${row.minTrackId}`,
    });
    const entry: StagedEntry = {
      row,
      uri,
      trackName,
      stagingNode,
      extraChildTracks: [],
    };
    stagedEntries.push(entry);
    for (const id of row.trackIds) {
      entryByTrackId.set(id, entry);
    }
    builder.addTrack({
      trackId: row.minTrackId,
      trackIds: row.trackIds,
      parentId: row.parentId,
      upid: row.upid,
      utid: row.utid,
      dims: {
        ugpu: row.ugpu,
        gpuDomain: row.gpuDomain,
        gpuHwQueue: row.gpuHwQueue,
        gpuLogicalQueue: row.gpuLogicalQueue,
      },
      node: stagingNode,
      createHwQueueTarget: () => ({
        bindSliceTracks: async (gpuTrackIds, maxDepth, gpuDescription) => {
          if (!canMerge || entry.mergedTrack !== undefined) {
            const childUri = `/gpu_hw_queue_${row.ugpu}_${row.minTrackId}_${gpuTrackIds[0]}`;
            const childTrack: Track = {
              uri: childUri,
              description: gpuDescription ?? undefined,
              tags: {
                kinds: [SLICE_TRACK_KIND],
                trackIds: gpuTrackIds,
                type: 'gpu_render_stage',
                upid: row.upid ?? undefined,
                utid: row.utid ?? undefined,
              },
              renderer: await createTraceProcessorSliceTrack({
                trace: ctx,
                uri: childUri,
                maxDepth,
                trackIds: gpuTrackIds,
              }),
            };
            ctx.tracks.registerTrack(childTrack);
            entry.extraChildTracks.push(childTrack);
            return;
          }

          const mergedTrackIds = row.hasData
            ? [...row.trackIds, ...gpuTrackIds]
            : gpuTrackIds;
          entry.mergedTrack = {
            uri,
            description: row.description ?? gpuDescription ?? undefined,
            tags: {
              kinds: [SLICE_TRACK_KIND],
              trackIds: mergedTrackIds,
              type: 'gpu_render_stage',
              upid: row.upid ?? undefined,
              utid: row.utid ?? undefined,
              ...(row.hasData
                ? {trackEvent: true, hasCallstacks: row.hasCallstacks}
                : {}),
            },
            renderer: await createTraceProcessorSliceTrack({
              trace: ctx,
              uri,
              maxDepth: row.hasData ? undefined : maxDepth,
              trackIds: mergedTrackIds,
              detailsPanel:
                row.hasData || row.hasCallstacks
                  ? createDetailsPanel
                  : undefined,
            }),
          };
        },
      }),
      createLogicalQueueTarget: () => {
        let childSeq = 0;
        const canMergeOnce = () => canMerge && entry.mergedTrack === undefined;
        return {
          get mergeableTrackEventIds(): ReadonlyArray<number> {
            return canMergeOnce() && row.hasData ? row.trackIds : [];
          },
          bindLogicalQueueTrack: (createTrack) => {
            if (!canMergeOnce()) {
              const childUri = `/gpu_logical_queue_${row.upid ?? 0}_${row.minTrackId}_${childSeq++}`;
              const childTrack = createTrack({
                uri: childUri,
                description: null,
                trackEventTrackIds: [],
                upid: row.upid ?? 0,
                utid: row.utid,
                hasCallstacks: false,
              });
              ctx.tracks.registerTrack(childTrack);
              entry.extraChildTracks.push(childTrack);
              return;
            }
            entry.mergedTrack = createTrack({
              uri,
              description: row.description,
              trackEventTrackIds: row.hasData ? row.trackIds : [],
              upid: row.upid ?? 0,
              utid: row.utid,
              hasCallstacks: row.hasCallstacks,
              createDetailsPanel:
                row.hasData || row.hasCallstacks
                  ? createDetailsPanel
                  : undefined,
            });
          },
        };
      },
    });
  }

  const processGroups = ctx.plugins.getPlugin(ProcessThreadGroupsPlugin);
  const standardGroups = ctx.plugins.getPlugin(StandardGroupsPlugin);

  const hasDirectGpuContent = (entry: StagedEntry): boolean =>
    entry.mergedTrack !== undefined ||
    entry.extraChildTracks.length > 0 ||
    entry.stagingNode.children.length > 0;

  const attachStagedContent = (
    entry: StagedEntry,
    targetNode: TrackNode,
    childName: string,
  ) => {
    for (const child of [...entry.stagingNode.children]) {
      targetNode.addChildInOrder(child);
    }
    for (const extraTrack of entry.extraChildTracks) {
      targetNode.addChildInOrder(
        new TrackNode({
          uri: extraTrack.uri,
          name: childName,
        }),
      );
    }
  };

  const parentTrackEventUri = (parentId: number): string => {
    const parentEntry = entryByTrackId.get(parentId);
    return parentEntry !== undefined
      ? parentEntry.uri
      : `/track_event_${parentId}`;
  };

  const ensureEntryNode = (entry: StagedEntry): TrackNode | undefined => {
    if (entry.materializedNode !== undefined) {
      return entry.materializedNode;
    }
    const {row} = entry;
    if (entry.mergedTrack !== undefined) {
      ctx.tracks.registerTrack(entry.mergedTrack, {overwrite: true});
    }
    const existingNode = ctx.defaultWorkspace.getTrackByUri(entry.uri);
    if (existingNode !== undefined) {
      if (entry.mergedTrack !== undefined) {
        existingNode.isSummary = false;
      }
      attachStagedContent(entry, existingNode, existingNode.name);
      entry.materializedNode = existingNode;
      return existingNode;
    }

    let parent: TrackNode | undefined;
    const isGroup =
      entry.mergedTrack === undefined || entry.stagingNode.children.length > 0;
    const isGlobalRoot =
      row.parentId === null && row.upid === null && row.utid === null;
    if (row.parentId !== null) {
      const parentEntry = entryByTrackId.get(row.parentId);
      parent =
        ctx.defaultWorkspace.getTrackByUri(parentTrackEventUri(row.parentId)) ??
        (parentEntry !== undefined ? ensureEntryNode(parentEntry) : undefined);
    } else if (row.utid !== null) {
      parent = processGroups.getGroupForThread(row.utid);
    } else if (row.upid !== null) {
      parent = processGroups.getGroupForProcess(row.upid);
    } else {
      parent = isGroup
        ? ctx.defaultWorkspace.tracks
        : standardGroups.getOrCreateStandardGroup(ctx.defaultWorkspace, 'GPU');
    }
    if (parent === undefined) {
      return undefined;
    }

    const node = new TrackNode({
      uri: entry.mergedTrack?.uri,
      name: entry.trackName,
      sortOrder: isGlobalRoot && isGroup ? 0 : row.orderId,
      isSummary: entry.mergedTrack === undefined,
    });
    attachStagedContent(entry, node, entry.trackName);
    parent.addChildInOrder(node);
    entry.materializedNode = node;
    return node;
  };

  return {
    targets: builder.build(),
    completeTraceLoad: () => {
      for (const entry of stagedEntries) {
        const {row} = entry;
        if (
          row.parentId === null &&
          !row.hasData &&
          !row.hasChildren &&
          hasDirectGpuContent(entry)
        ) {
          ensureEntryNode(entry);
        }
      }

      ctx.onTraceReady.addListener(() => {
        for (const entry of stagedEntries) {
          if (hasDirectGpuContent(entry)) {
            ensureEntryNode(entry);
          }
        }
        for (let i = stagedEntries.length - 1; i >= 0; i--) {
          const {row, uri, materializedNode} = stagedEntries[i]!;
          if (materializedNode !== undefined) {
            continue;
          }
          const threadGroup =
            row.utid !== null
              ? processGroups.getGroupForThread(row.utid)
              : undefined;
          const processGroup =
            row.upid !== null
              ? processGroups.getGroupForProcess(row.upid)
              : undefined;
          let cur =
            ctx.defaultWorkspace.getTrackByUri(uri) ??
            (row.parentId !== null
              ? ctx.defaultWorkspace.getTrackByUri(
                  parentTrackEventUri(row.parentId),
                )
              : undefined);
          while (cur !== undefined && !cur.hasChildren) {
            const isEmptyTrackEventSummary =
              cur.isSummary && cur.uri?.startsWith('/track_event_') === true;
            const isEmptyOwnerGroup =
              cur === threadGroup || cur === processGroup;
            if (!isEmptyTrackEventSummary && !isEmptyOwnerGroup) {
              break;
            }
            const next = cur.parent;
            cur.remove();
            cur = next;
          }
        }
      });
    },
  };
}
