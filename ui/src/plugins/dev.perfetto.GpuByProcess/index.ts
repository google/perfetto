// Copyright (C) 2023 The Android Open Source Project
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
import {AsyncDisposableStack} from '../../base/disposable_stack';
import {Time} from '../../base/time';
import {
  LONG,
  NUM,
  NUM_NULL,
  STR,
  STR_NULL,
} from '../../trace_processor/query_result';
import type {Engine} from '../../trace_processor/engine';
import {createPerfettoTable} from '../../trace_processor/sql_utils';
import type {Trace} from '../../public/trace';
import type {PerfettoPlugin} from '../../public/plugin';
import {
  defineTrackComponent,
  defineTrackRendererId,
  PROCESS_FACET,
  TRACK_KIND_FACET,
  type TrackComponentInstance,
} from '../../public/track';
import {SLICE_TRACK_KIND} from '../../public/track_kinds';
import {TrackNode} from '../../public/workspace';
import {SliceTrack} from '../../components/tracks/slice_track';
import {SourceDataset} from '../../trace_processor/dataset';
import {ThreadSliceDetailsPanel} from '../../components/details/thread_slice_details_tab';
import {Gpu} from '../../components/gpu';
import {getMachineCount} from '../../public/utils';
import ProcessThreadGroupsPlugin from '../dev.perfetto.ProcessThreadGroups';

export const GPU_BY_PROCESS_TRACK_PARAMS_SCHEMA = z.object({
  tableName: z.string(),
});

export type GpuByProcessTrackParams = z.infer<
  typeof GPU_BY_PROCESS_TRACK_PARAMS_SCHEMA
>;

export const GPU_BY_PROCESS_TRACK_RENDERER = defineTrackRendererId(
  'dev.perfetto.GpuByProcessTrack',
  GPU_BY_PROCESS_TRACK_PARAMS_SCHEMA,
);

const GPU_SLICE_SCHEMA = {
  id: NUM,
  name: STR,
  ts: LONG,
  dur: LONG,
  depth: NUM,
};

function registerGpuByProcessTrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(GPU_BY_PROCESS_TRACK_RENDERER.id) !==
    undefined
  ) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<GpuByProcessTrackParams>({
      id: GPU_BY_PROCESS_TRACK_RENDERER.id,
      schema: GPU_BY_PROCESS_TRACK_PARAMS_SCHEMA,
      rootTableName: 'gpu_slice',
      createInstance: ({
        trackKey,
      }): TrackComponentInstance<GpuByProcessTrackParams> => {
        let currentParams: GpuByProcessTrackParams | undefined;
        let sliceTrack: SliceTrack<typeof GPU_SLICE_SCHEMA> | undefined;

        const getOrCreateTrack = (
          params: GpuByProcessTrackParams,
        ): SliceTrack<typeof GPU_SLICE_SCHEMA> => {
          currentParams = params;
          if (sliceTrack === undefined) {
            sliceTrack = SliceTrack.create({
              trace,
              uri: trackKey,
              rootTableName: 'gpu_slice',
              dataset: () =>
                new SourceDataset({
                  src: (currentParams ?? params).tableName,
                  schema: GPU_SLICE_SCHEMA,
                }),
              detailsPanel: () => new ThreadSliceDetailsPanel(trace),
            });
          }
          return sliceTrack;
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
            sliceTrack?.[Symbol.dispose]();
          },
        };
      },
      async resolveEventBounds(eventId, params) {
        const res = await trace.engine.query(`
          SELECT ts, dur
          FROM ${params.tableName}
          WHERE id = ${eventId}
        `);
        const row = res.maybeFirstRow({ts: LONG, dur: LONG});
        if (row === undefined) return undefined;
        return {ts: Time.fromRaw(row.ts), dur: row.dur};
      },
      async findAdjacentEvent(eventId, direction, params) {
        const windowFunc = direction === 'next' ? 'LEAD' : 'LAG';
        const res = await trace.engine.query(`
          WITH cte AS (
            SELECT
              id,
              ${windowFunc}(id) OVER (ORDER BY ts, id) AS adjacentId
            FROM ${params.tableName}
          )
          SELECT adjacentId FROM cte WHERE id = ${eventId}
        `);
        return (
          res.maybeFirstRow({adjacentId: NUM_NULL})?.adjacentId ?? undefined
        );
      },
      detailsPanel() {
        return new ThreadSliceDetailsPanel(trace);
      },
    }),
  );
}

function getProcessDisplayName(
  name: string | null,
  pid: number | null,
): string {
  if (name != null) {
    return name;
  } else if (pid != null) {
    return `Process ${pid}`;
  }
  return 'Unknown';
}

interface PathPart {
  // Display name shown in the workspace tree.
  name: string;
  // Sort order within the immediate parent.
  sortOrder: number;
  // Stable key used to dedupe groups (combined with upid + ancestors).
  key: string;
}

// gpu_slice columns the leaves partition on, with the device/stream launch
// args extracted once rather than per slice in every leaf query. Only integer
// args identify a CUDA/HIP stream; other values (e.g. Kineto's string stream
// names) count as absent, which also keeps each column single-typed.
async function createGpuSliceTable(engine: Engine) {
  return createPerfettoTable({
    engine,
    as: `
      SELECT
        id,
        name,
        ts,
        dur,
        track_id,
        upid,
        hw_queue_id,
        context_id,
        iif(typeof(device) = 'integer', device, NULL) AS device,
        iif(typeof(stream) = 'integer', stream, NULL) AS stream
      FROM (
        SELECT
          id,
          name,
          ts,
          dur,
          track_id,
          upid,
          hw_queue_id,
          context_id,
          extract_arg(arg_set_id, 'device') AS device,
          extract_arg(arg_set_id, 'stream') AS stream
        FROM gpu_slice
        WHERE upid IS NOT NULL
      )
    `,
  });
}

// A GPU-by-process leaf can combine slices from multiple global GPU hardware
// queue tracks. Slice depths are local to each global track, so using them
// directly allows unrelated slices at the same depth to overlap in the merged
// leaf. Relayout all source tracks together and use the resulting shared depth.
//
// experimental_slice_layout currently accepts track IDs rather than an
// arbitrary slice query. It can therefore reserve rows for slices on source
// tracks that the leaf filters out, but the result is always collision-free.
// Keeping that conservative whitespace is preferable to rendering overlapping
// slices. Leaves over the same source tracks share one layout table.
//
// ORDER BY ts is required because SliceTrack's __intrinsic_slice_mipmap
// operator runs a galloping binary search (slice_mipmap_operator.cc) that
// assumes the per-depth timestamps array is sorted. The filter unions events
// across multiple raw track_ids (e.g. Channel #1 + Channel #2 for the same
// stream), and without an explicit ORDER BY SQLite's row order is unspecified,
// causing the mipmap to silently skip out-of-order rows.
async function createLeafTable(
  engine: Engine,
  sliceTable: string,
  whereClause: string,
  layoutByTrackIds: Map<string, string>,
  trash: AsyncDisposableStack,
): Promise<string> {
  const {trackIds} = (
    await engine.query(`
      SELECT COALESCE(group_concat(track_id), '') AS trackIds
      FROM (
        SELECT DISTINCT track_id
        FROM ${sliceTable}
        WHERE ${whereClause}
        ORDER BY track_id
      )
    `)
  ).firstRow({trackIds: STR});
  let layoutTable = layoutByTrackIds.get(trackIds);
  if (layoutTable === undefined) {
    const table = trash.use(
      await createPerfettoTable({
        engine,
        as: `
          SELECT id, layout_depth AS depth
          FROM experimental_slice_layout('${trackIds}')
        `,
      }),
    );
    layoutTable = table.name;
    layoutByTrackIds.set(trackIds, layoutTable);
  }
  // Materialized: SliceTrack re-runs its dataset query inside every render
  // query, once per visible slice, so the dataset must be a plain table rather
  // than a filter + relayout over the GPU slices.
  const leafTable = await createPerfettoTable({
    engine,
    as: `
      SELECT id, name, ts, dur, depth
      FROM ${sliceTable}
      JOIN ${layoutTable} USING (id)
      WHERE ${whereClause}
      ORDER BY ts
    `,
  });
  return leafTable.name;
}

interface LeafTrack {
  // The owning process.
  upid: number;
  pid: number | null;
  processName: string | null;
  // Ordered groups from outermost (under the per-process "GPU" node) to
  // innermost (parent of the leaf track). May be empty.
  pathParts: PathPart[];
  // Leaf track display name.
  leafName: string;
  // Sort order of the leaf within its immediate parent.
  leafSortOrder: number;
  // Stable URI suffix appended after the per-process URI prefix.
  uriSuffix: string;
  // Filter over the GPU slice table selecting this leaf's slices.
  whereClause: string;
}

// CUDA / HIP: events that carry both a "device" and "stream" launch arg get
// nested under "Device #N -> Context #N -> Stream #N", with the leaf track
// holding the actual slices. Other APIs can be added by writing a similar
// discovery function and adding it to discoverApiTracks() below.
//
// Notes on per-sequence scoping:
//   * device, stream and the gpu_slice.context_id (which is the
//     InternedGraphicsContext IID) are all per-process. Two processes can
//     reuse the same numeric values for distinct logical entities; including
//     upid in every URI / partition key keeps them disambiguated.
async function discoverCudaHipTracks(
  ctx: Trace,
  sliceTable: string,
): Promise<LeafTrack[]> {
  // Pick up the API name (CUDA / HIP / OPEN_CL / VULKAN / ...) from
  // gpu_context so we can label the per-process top group with the right
  // API. gpu_context is populated from InternedGraphicsContext.api, which
  // both the CUDA and HIP injection producers set. The view lives in the
  // std.gpu.context perfetto SQL module and must be included before use.
  const result = await ctx.engine.query(`
    INCLUDE PERFETTO MODULE std.gpu.context;
    SELECT
      s.upid AS upid,
      s.device AS device,
      s.context_id AS context,
      s.stream AS stream,
      gc.api AS api,
      p.pid AS pid,
      p.name AS process_name
    FROM ${sliceTable} s
    JOIN process p USING (upid)
    LEFT JOIN gpu_context gc ON gc.context_id = s.context_id
    WHERE s.context_id IS NOT NULL
      AND s.device IS NOT NULL
      AND s.stream IS NOT NULL
    GROUP BY s.upid, s.device, s.context_id, s.stream
    ORDER BY s.upid, s.device, s.context_id, s.stream
  `);

  const it = result.iter({
    upid: NUM,
    device: NUM,
    context: NUM,
    stream: NUM,
    api: STR_NULL,
    pid: NUM_NULL,
    process_name: STR_NULL,
  });

  interface Raw {
    upid: number;
    device: number;
    context: number;
    stream: number;
    api: string | null;
    pid: number | null;
    processName: string | null;
  }
  const raws: Raw[] = [];
  // Hierarchy collapse: skip the Device level if the process only ever
  // touched a single device, and skip the Context level for any
  // particular (process, device) where only a single context is used.
  // Stream is always shown as the leaf.
  const devicesByUpid = new Map<number, Set<number>>();
  const contextsByUpidDevice = new Map<string, Set<number>>();
  for (; it.valid(); it.next()) {
    raws.push({
      upid: it.upid,
      device: it.device,
      context: it.context,
      stream: it.stream,
      api: it.api,
      pid: it.pid,
      processName: it.process_name,
    });
    const dSet = devicesByUpid.get(it.upid) ?? new Set<number>();
    dSet.add(it.device);
    devicesByUpid.set(it.upid, dSet);
    const ctxKey = `${it.upid}#${it.device}`;
    const cSet = contextsByUpidDevice.get(ctxKey) ?? new Set<number>();
    cSet.add(it.context);
    contextsByUpidDevice.set(ctxKey, cSet);
  }

  return raws.map((r) => {
    // The top API group is named after the actual API on the slices'
    // graphics context (e.g. "CUDA" for cuda-injection traces, "HIP" for
    // hip-injection traces). Slices for which the API couldn't be
    // resolved fall back to a generic "GPU" label. Different APIs within
    // the same process get separate sibling groups via the path key.
    const apiName = r.api ?? 'GPU';
    const apiKey = `api_${apiName.toLowerCase()}`;
    const pathParts: PathPart[] = [{name: apiName, sortOrder: 0, key: apiKey}];
    if ((devicesByUpid.get(r.upid)?.size ?? 0) > 1) {
      pathParts.push({
        name: `Device #${r.device}`,
        sortOrder: r.device,
        key: `${apiKey}_device_${r.device}`,
      });
    }
    const contextsForDevice =
      contextsByUpidDevice.get(`${r.upid}#${r.device}`)?.size ?? 0;
    if (contextsForDevice > 1) {
      pathParts.push({
        name: `Context #${r.context}`,
        sortOrder: r.context,
        key: `${apiKey}_device_${r.device}_context_${r.context}`,
      });
    }
    const whereClause =
      `upid = ${r.upid}` +
      ` AND device = ${r.device}` +
      ` AND context_id = ${r.context}` +
      ` AND stream = ${r.stream}`;
    return {
      upid: r.upid,
      pid: r.pid,
      processName: r.processName,
      pathParts,
      leafName: `Stream #${r.stream}`,
      leafSortOrder: r.stream,
      uriSuffix: `${apiKey}_d${r.device}_c${r.context}_s${r.stream}`,
      whereClause,
    };
  });
}

// Fallback: events that are not classified by any API-specific discovery
// (i.e. lack the device + stream launch args used by CUDA/HIP). Each
// (process, hw_queue_id) tuple gets one leaf track named after the global
// hw queue track ("Channel #1", "Channel #2", ...). When a process spans
// multiple GPUs, those leaves are nested under per-GPU sub-groups.
async function discoverFallbackTracks(
  ctx: Trace,
  sliceTable: string,
  numMachines: number,
): Promise<LeafTrack[]> {
  const result = await ctx.engine.query(`
    SELECT
      s.upid AS upid,
      s.hw_queue_id AS hw_queue_id,
      MIN(t.name) AS track_name,
      extract_arg(t.dimension_arg_set_id, 'ugpu') AS ugpu,
      extract_arg(t.dimension_arg_set_id, 'gpu') AS gpu_id,
      t.machine_id AS machine_id,
      g.name AS gpu_name,
      m.name AS machine_name,
      m.label_index AS machine_label_index,
      p.pid AS pid,
      p.name AS process_name
    FROM ${sliceTable} s
    JOIN gpu_track t ON s.track_id = t.id
    JOIN process p USING (upid)
    LEFT JOIN gpu g ON extract_arg(t.dimension_arg_set_id, 'ugpu') = g.id
    LEFT JOIN machine m ON m.id = t.machine_id
    WHERE s.hw_queue_id IS NOT NULL
      AND (s.device IS NULL OR s.stream IS NULL)
    GROUP BY s.upid, s.hw_queue_id
    ORDER BY s.upid, ugpu, s.hw_queue_id
  `);

  const it = result.iter({
    upid: NUM,
    hw_queue_id: NUM,
    track_name: STR,
    ugpu: NUM_NULL,
    gpu_id: NUM_NULL,
    machine_id: NUM,
    gpu_name: STR_NULL,
    machine_name: STR_NULL,
    machine_label_index: NUM_NULL,
    pid: NUM_NULL,
    process_name: STR_NULL,
  });

  interface FallbackRow {
    upid: number;
    pid: number | null;
    processName: string | null;
    hwqId: number;
    trackName: string;
    gpu: Gpu | null;
  }

  const rows: FallbackRow[] = [];
  const ugpusByUpid = new Map<number, Set<number>>();
  for (; it.valid(); it.next()) {
    const gpu =
      it.gpu_id !== null
        ? new Gpu(
            it.ugpu ?? it.gpu_id,
            it.gpu_id,
            it.machine_id,
            it.gpu_name ?? undefined,
            it.machine_name ?? undefined,
            it.machine_label_index ?? undefined,
            numMachines,
          )
        : null;
    rows.push({
      upid: it.upid,
      pid: it.pid,
      processName: it.process_name,
      hwqId: it.hw_queue_id,
      trackName: it.track_name,
      gpu,
    });
    if (gpu !== null) {
      let set = ugpusByUpid.get(it.upid);
      if (set === undefined) {
        set = new Set<number>();
        ugpusByUpid.set(it.upid, set);
      }
      set.add(gpu.ugpu);
    }
  }

  return rows.map((row) => {
    const pathParts: PathPart[] = [];
    const distinctGpus = ugpusByUpid.get(row.upid)?.size ?? 0;
    if (row.gpu !== null && distinctGpus > 1) {
      pathParts.push({
        name: `${row.gpu.displayName}${row.gpu.maybeMachineLabel()}`,
        sortOrder: row.gpu.sortOrder,
        key: `gpu_${row.gpu.ugpu}`,
      });
    }
    const whereClause =
      `upid = ${row.upid}` +
      ` AND hw_queue_id = ${row.hwqId}` +
      ` AND (device IS NULL OR stream IS NULL)`;
    return {
      upid: row.upid,
      pid: row.pid,
      processName: row.processName,
      pathParts,
      leafName: row.trackName,
      leafSortOrder: row.hwqId,
      uriSuffix: `hwq_${row.hwqId}`,
      whereClause,
    };
  });
}

// API-specific discoverers run before the fallback. Each emits leaf tracks
// for slices it claims; the fallback then handles whatever's left. To add
// a new API, write an async discoverer returning LeafTrack[] and append it
// here, plus update discoverFallbackTracks()'s WHERE clause to also
// exclude that API's slices.
async function discoverApiTracks(
  ctx: Trace,
  sliceTable: string,
): Promise<LeafTrack[]> {
  const cuda = await discoverCudaHipTracks(ctx, sliceTable);
  return cuda;
}

export default class implements PerfettoPlugin {
  static readonly id = 'dev.perfetto.GpuByProcess';
  static readonly dependencies = [ProcessThreadGroupsPlugin];

  async onTraceLoad(ctx: Trace): Promise<void> {
    registerGpuByProcessTrackRenderer(ctx);

    // Only needed until every leaf is materialized below.
    await using trash = new AsyncDisposableStack();
    const sliceTable = trash.use(await createGpuSliceTable(ctx.engine)).name;
    const numMachines = await getMachineCount(ctx.engine);
    const apiTracks = await discoverApiTracks(ctx, sliceTable);
    const fallbackTracks = await discoverFallbackTracks(
      ctx,
      sliceTable,
      numMachines,
    );
    const allTracks = [...apiTracks, ...fallbackTracks];

    const processGroups = ctx.plugins.getPlugin(ProcessThreadGroupsPlugin);
    const gpuGroupByUpid = new Map<number, TrackNode>();
    const subGroupByKey = new Map<string, TrackNode>();
    const processInfoByUpid = new Map<
      number,
      {pid: number | null; processName: string | null}
    >();
    for (const t of allTracks) {
      if (!processInfoByUpid.has(t.upid)) {
        processInfoByUpid.set(t.upid, {
          pid: t.pid,
          processName: t.processName,
        });
      }
    }

    const layoutByTrackIds = new Map<string, string>();
    for (const t of allTracks) {
      const tableName = await createLeafTable(
        ctx.engine,
        sliceTable,
        t.whereClause,
        layoutByTrackIds,
        trash,
      );

      let processGroup = processGroups.getGroupForProcess(t.upid);
      if (processGroup === undefined) {
        const info = processInfoByUpid.get(t.upid)!;
        const displayName = getProcessDisplayName(info.processName, info.pid);
        processGroup = new TrackNode({
          uri: `/process_${t.upid}`,
          name: `${displayName} ${info.pid ?? t.upid}`,
          isSummary: true,
          sortOrder: 50,
        });
        ctx.defaultWorkspace.addChildInOrder(processGroup);
      }

      let gpuGroup = gpuGroupByUpid.get(t.upid);
      if (gpuGroup === undefined) {
        gpuGroup = new TrackNode({
          uri: `dev.perfetto.GpuByProcess#${t.upid}`,
          name: 'GPU',
          isSummary: true,
          sortOrder: -50,
        });
        processGroup.addChildInOrder(gpuGroup);
        gpuGroupByUpid.set(t.upid, gpuGroup);
      }

      // Walk pathParts, lazily creating sub-groups along the way.
      let parent = gpuGroup;
      let cumulativeKey = `${t.upid}`;
      for (const part of t.pathParts) {
        cumulativeKey += `#${part.key}`;
        let sub = subGroupByKey.get(cumulativeKey);
        if (sub === undefined) {
          sub = new TrackNode({
            uri: `dev.perfetto.GpuByProcess#${cumulativeKey}`,
            name: part.name,
            isSummary: true,
            sortOrder: part.sortOrder,
          });
          parent.addChildInOrder(sub);
          subGroupByKey.set(cumulativeKey, sub);
        }
        parent = sub;
      }

      parent.addChildInOrder(
        new TrackNode({
          name: t.leafName,
          sortOrder: t.leafSortOrder,
          renderer: GPU_BY_PROCESS_TRACK_RENDERER.bind({tableName}),
          facets: [
            PROCESS_FACET.bind({upid: t.upid}),
            TRACK_KIND_FACET.bind({kinds: [SLICE_TRACK_KIND]}),
          ],
        }),
      );
    }
  }
}
