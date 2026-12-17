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
import {HSLColor} from '../../base/color';
import {getOrCreate} from '../../base/utils';
import {createAggregationTab} from '../../components/aggregation_adapter';
import {
  getColorForSlice,
  GRAY,
  makeColorScheme,
} from '../../components/colorizer';
import {QUERY_COUNTER_TRACK_RENDERER} from '../../components/tracks/query_counter_track';
import {SliceTrack, type RowSchema} from '../../components/tracks/slice_track';
import type {PerfettoPlugin} from '../../public/plugin';
import type {Trace} from '../../public/trace';
import {
  defineTrackRendererId,
  PROCESS_FACET,
  type TrackFacetValue,
  type TrackRendererBinding,
} from '../../public/track';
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
import ProcessThreadGroupsPlugin from '../dev.perfetto.ProcessThreadGroups';
import {
  CAPABILITY_RESIDENCY,
  FREEZER_RESIDENCY,
  FreezerTransitionsAggregator,
  freezerTrackUri,
  OomScoreTransitionsAggregator,
  PROCESS_STATE_RESIDENCY,
  PROCESS_STATE_TRACK_FACET,
  ProcessExitsAggregator,
  ProcessStartsAggregator,
  ProcessStateTransitionsAggregator,
  processTrackUri,
  ResidencyAggregator,
  TAG_CAPABILITY_TRACK,
  TAG_COUNT_TRACK,
  TAG_FREEZER_COUNT_TRACK,
  TAG_FREEZER_TRACK,
  TAG_OOM_SCORE_TRACK,
  TAG_PROCESS_TRACK,
} from './aggregators';
import {
  ProcessStateDetailsPanel,
  type ProcessStateRow,
} from './details_panel';
import {
  OOM_SCORE_TRACK_RENDERER,
  registerOomScoreTrackRenderer,
} from './oom_score_track';
import {
  PROCESS_STATE_COUNT_TRACK_RENDERER,
  registerProcessStateCountTrackRenderer,
} from './state_count_track';

const BASE_SCHEMA = {
  id: NUM,
  ts: LONG,
  dur: LONG,
  upid: NUM,
  pid: NUM,
  uid: NUM_NULL,
  user_id: NUM_NULL,
  process_name: STR_NULL,
  package_name: STR_NULL,
  version_code: NUM_NULL,
  debuggable: NUM_NULL,
  state: STR,
  state_change_reason: STR_NULL,
} as const;

const NONEXISTENT_SCHEMA = {
  ...BASE_SCHEMA,
  hosting_type: STR_NULL,
  hosting_name: STR_NULL,
  trigger_type: STR_NULL,
  bind_application_delay_ms: LONG_NULL,
  process_start_delay_ms: LONG_NULL,
} as const;

const EXITED_SCHEMA = {
  ...BASE_SCHEMA,
  exit_reason: STR_NULL,
  exit_subreason: STR_NULL,
} as const;

const PROCESS_STATE_SCHEMA = {...NONEXISTENT_SCHEMA, ...EXITED_SCHEMA} as const;

const FREEZER_SCHEMA = {
  id: NUM,
  ts: LONG,
  dur: LONG,
  upid: NUM,
  pid: NUM,
  process_name: STR_NULL,
  state: STR,
  unfreeze_reason: STR_NULL,
} as const;

const CAPABILITY_SCHEMA = {
  id: NUM,
  ts: LONG,
  dur: LONG,
  upid: NUM,
  pid: NUM,
  process_name: STR_NULL,
  capability: STR,
} as const;

const SLATE = makeColorScheme(new HSLColor([210, 18, 48]));

// The per-process tracks come in their hundreds, so keep them compact.
const COMPACT_SLICES = {sliceHeight: 12, titleSizePx: 10};

// Below every other process-scoped track (-50..30) so it appears first.
const PROCESS_GROUP_SORT_ORDER = -100;

interface ProcessTrack {
  readonly node: TrackNode;
  readonly userId?: number;
  readonly packageName?: string;
}

const GROUP_STATE_SCHEMA = {
  id: NUM,
  ts: LONG,
  dur: LONG,
  group_key: STR,
  state: STR,
} as const;

export const PROCESS_STATE_SLICE_TRACK_PARAMS_SCHEMA = z.object({
  kind: z.enum(['process_state', 'freezer', 'capability']),
  upid: z.number(),
  capability: z.string().optional(),
  ownerTrackKey: z.string().optional(),
  description: z.string().optional(),
});

export type ProcessStateSliceTrackParams = z.infer<
  typeof PROCESS_STATE_SLICE_TRACK_PARAMS_SCHEMA
>;

export const PROCESS_STATE_SLICE_TRACK_RENDERER = defineTrackRendererId(
  'com.android.ProcessStateSliceTrack',
  PROCESS_STATE_SLICE_TRACK_PARAMS_SCHEMA,
);

export const PROCESS_STATE_GROUP_TRACK_PARAMS_SCHEMA = z.object({
  table: z.string(),
  groupKey: z.string(),
  description: z.string().optional(),
});

export type ProcessStateGroupTrackParams = z.infer<
  typeof PROCESS_STATE_GROUP_TRACK_PARAMS_SCHEMA
>;

export const PROCESS_STATE_GROUP_TRACK_RENDERER = defineTrackRendererId(
  'com.android.ProcessStateGroupTrack',
  PROCESS_STATE_GROUP_TRACK_PARAMS_SCHEMA,
);

function getRootTableForSliceKind(
  kind: ProcessStateSliceTrackParams['kind'],
): string {
  switch (kind) {
    case 'process_state':
      return '_android_process_state_intervals';
    case 'freezer':
      return '_android_freezer_intervals';
    case 'capability':
      return '_android_process_capability_intervals';
  }
}

function registerProcessStateSliceTrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(PROCESS_STATE_SLICE_TRACK_RENDERER.id) !==
    undefined
  ) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    SliceTrack.defineComponent<ProcessStateSliceTrackParams, RowSchema>({
      id: PROCESS_STATE_SLICE_TRACK_RENDERER.id,
      schema: PROCESS_STATE_SLICE_TRACK_PARAMS_SCHEMA,
      trace,
      description: (params) => params.description,
      rootTableName: (params) =>
        params.ownerTrackKey === undefined
          ? getRootTableForSliceKind(params.kind)
          : undefined,
      getKey: (params) =>
        `${params.kind}|${params.upid}|${params.capability ?? ''}|${params.ownerTrackKey ?? ''}`,
      dataset: (params): SourceDataset<RowSchema> => {
        if (params.kind === 'process_state') {
          return new SourceDataset({
            schema: PROCESS_STATE_SCHEMA,
            src: '_android_process_state_intervals',
            filter: {col: 'upid', eq: params.upid},
          });
        } else if (params.kind === 'freezer') {
          return new SourceDataset({
            schema: FREEZER_SCHEMA,
            src: '_android_freezer_intervals',
            filter: {col: 'upid', eq: params.upid},
          });
        } else {
          return new SourceDataset({
            schema: CAPABILITY_SCHEMA,
            src: `
              SELECT *
              FROM _android_process_capability_intervals
              WHERE upid = ${params.upid}
            `,
            filter: {col: 'capability', eq: params.capability ?? ''},
          });
        }
      },
      sliceLayout: COMPACT_SLICES,
      sliceName: (row, params) =>
        params.kind === 'capability'
          ? String(row['capability'] ?? '')
          : String(row['state'] ?? ''),
      colorizer: (row, params) => {
        if (params.kind === 'capability') {
          return getColorForSlice(String(row['capability'] ?? ''));
        }
        const state = String(row['state'] ?? '');
        if (params.kind === 'process_state') {
          if (state === 'NONEXISTENT') return SLATE;
          if (state === 'EXITED') return GRAY;
        }
        return getColorForSlice(state);
      },
      detailsPanel: (row, params) => {
        const stateRow = row as unknown as ProcessStateRow;
        if (params.kind === 'process_state') {
          const state = stateRow['state'];
          const schema =
            state === 'NONEXISTENT'
              ? NONEXISTENT_SCHEMA
              : state === 'EXITED'
                ? EXITED_SCHEMA
                : BASE_SCHEMA;
          return new ProcessStateDetailsPanel(
            trace,
            schema,
            stateRow,
            params.ownerTrackKey,
          );
        }
        if (params.kind === 'freezer') {
          return new ProcessStateDetailsPanel(
            trace,
            FREEZER_SCHEMA,
            stateRow,
            params.ownerTrackKey,
          );
        }
        return new ProcessStateDetailsPanel(
          trace,
          CAPABILITY_SCHEMA,
          stateRow,
          params.ownerTrackKey,
        );
      },
    }),
  );

  trace.selection.registerTrackEventDetailsPanel({
    id: 'com.android.ProcessState.SliceDetails',
    name: 'Process State',
    priority: 10,
    create(sel, node) {
      const params = node.getRendererParams(PROCESS_STATE_SLICE_TRACK_RENDERER);
      if (params === undefined) return undefined;
      const row: ProcessStateRow = {
        ...(sel as unknown as ProcessStateRow),
        id: sel.eventId,
        ts: sel.ts,
        dur: sel.dur ?? 0n,
      };
      if (params.kind === 'process_state') {
        const state = row['state'];
        const schema =
          state === 'NONEXISTENT'
            ? NONEXISTENT_SCHEMA
            : state === 'EXITED'
              ? EXITED_SCHEMA
              : BASE_SCHEMA;
        return new ProcessStateDetailsPanel(
          trace,
          schema,
          row,
          params.ownerTrackKey,
        );
      }
      if (params.kind === 'freezer') {
        return new ProcessStateDetailsPanel(
          trace,
          FREEZER_SCHEMA,
          row,
          params.ownerTrackKey,
        );
      }
      return new ProcessStateDetailsPanel(
        trace,
        CAPABILITY_SCHEMA,
        row,
        params.ownerTrackKey,
      );
    },
  });
}

function registerProcessStateGroupTrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(PROCESS_STATE_GROUP_TRACK_RENDERER.id) !==
    undefined
  ) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    SliceTrack.defineComponent({
      id: PROCESS_STATE_GROUP_TRACK_RENDERER.id,
      schema: PROCESS_STATE_GROUP_TRACK_PARAMS_SCHEMA,
      trace,
      description: (params) => params.description,
      dataset: (params) =>
        new SourceDataset({
          schema: GROUP_STATE_SCHEMA,
          src: params.table,
          filter: {
            col: 'group_key',
            eq: params.groupKey,
          },
        }),
      sliceLayout: COMPACT_SLICES,
      sliceName: (row) => row.state,
      colorizer: (row) => getColorForSlice(row.state),
    }),
  );
}

function packageGroupKey(
  packageName: string,
  userId: number | undefined,
  byUser: boolean,
): string {
  return byUser ? `${userId ?? -1}:${packageName}` : packageName;
}

// Persistent system processes are always alive.
const PERSISTENT_STATES = ['PERSISTENT', 'PERSISTENT_UI'];

function addProcesses(
  parent: TrackNode,
  processes: ReadonlyArray<ProcessTrack>,
): void {
  for (const p of processes) parent.addChildLast(p.node);
}

// Adds a row per package under `parent`, filled with its processes by `fill`.
// Processes without a package stay directly under `parent`.
function addByPackage(
  parent: TrackNode,
  processes: ReadonlyArray<ProcessTrack>,
  rendererOf: (packageName: string) => TrackRendererBinding<unknown>,
  fill: (
    node: TrackNode,
    members: ReadonlyArray<ProcessTrack>,
    packageName: string,
  ) => void = addProcesses,
): void {
  const byPackage = new Map<string | undefined, ProcessTrack[]>();
  for (const p of processes) {
    getOrCreate(byPackage, p.packageName, () => []).push(p);
  }
  for (const [packageName, members] of byPackage) {
    if (packageName === undefined) {
      addProcesses(parent, members);
      continue;
    }
    // A summary node: once expanded, its few processes show the same states.
    const node = new TrackNode({
      name: `Package: ${packageName}`,
      renderer: rendererOf(packageName),
      isSummary: true,
    });
    fill(node, members, packageName);
    parent.addChildLast(node);
  }
}

// Adds a row per user under `parent`, in user id order, filled with its
// processes by `fill`. Processes without a user go to `fill(parent, ...)`.
function addByUser(
  parent: TrackNode,
  processes: ReadonlyArray<ProcessTrack>,
  rendererOf: (userId: number) => TrackRendererBinding<unknown>,
  isSummary: boolean,
  fill: (
    node: TrackNode,
    members: ReadonlyArray<ProcessTrack>,
    userId?: number,
  ) => void = addProcesses,
): void {
  const byUserId = new Map<number | undefined, ProcessTrack[]>();
  for (const p of processes) {
    getOrCreate(byUserId, p.userId, () => []).push(p);
  }
  for (const [userId, members] of byUserId) {
    if (userId === undefined) {
      fill(parent, members);
      continue;
    }
    const node = new TrackNode({
      name: `User: ${userId}`,
      renderer: rendererOf(userId),
      isSummary,
      sortOrder: userId,
    });
    fill(node, members, userId);
    parent.addChildInOrder(node);
  }
}
/**
 * Visualizes Android framework process states over the lifetime of a trace.
 *
 * A process's state timeline lives in its process group. It is also mirrored
 * under one dedicated top level group, which in long memory traces is the only
 * place most of them can appear: those processes carry no other track data,
 * and so get no process group at all.
 */
export default class ProcessState implements PerfettoPlugin {
  static readonly id = 'com.android.ProcessState';
  static readonly description =
    'Visualizes Android framework process states: per-state and freezer ' +
    'concurrency counters, and per-process state, freezer, OOM score, and ' +
    'capability timelines.';
  static readonly dependencies = [ProcessThreadGroupsPlugin];

  async onTraceLoad(ctx: Trace): Promise<void> {
    if (!(await this.hasProcessStateData(ctx))) {
      return;
    }

    await ctx.engine.query(`
      INCLUDE PERFETTO MODULE android.process_state;
      INCLUDE PERFETTO MODULE android.freezer;

      -- Open intervals (dur = -1) run to the end of the trace.
      CREATE PERFETTO TABLE _android_process_state_alive_concurrency AS
      FROM (
        SELECT ts, iif(dur < 0, trace_end() - ts, dur) AS dur
        FROM _android_process_state_intervals
        WHERE state NOT IN ('NONEXISTENT', 'EXITED')
      )
      |> INTERVAL FLATTEN AGGREGATE COUNT(*) AS concurrency;
    `);

    ctx.selection.registerAreaSelectionTab(
      createAggregationTab(
        ctx,
        new ResidencyAggregator(ctx, PROCESS_STATE_RESIDENCY),
      ),
    );
    ctx.selection.registerAreaSelectionTab(
      createAggregationTab(ctx, new ProcessStateTransitionsAggregator(ctx)),
    );
    ctx.selection.registerAreaSelectionTab(
      createAggregationTab(ctx, new ProcessStartsAggregator(ctx)),
    );
    ctx.selection.registerAreaSelectionTab(
      createAggregationTab(ctx, new ProcessExitsAggregator(ctx)),
    );
    ctx.selection.registerAreaSelectionTab(
      createAggregationTab(
        ctx,
        new ResidencyAggregator(ctx, FREEZER_RESIDENCY),
      ),
    );
    ctx.selection.registerAreaSelectionTab(
      createAggregationTab(ctx, new FreezerTransitionsAggregator(ctx)),
    );
    ctx.selection.registerAreaSelectionTab(
      createAggregationTab(
        ctx,
        new ResidencyAggregator(ctx, CAPABILITY_RESIDENCY),
      ),
    );
    ctx.selection.registerAreaSelectionTab(
      createAggregationTab(ctx, new OomScoreTransitionsAggregator(ctx)),
    );

    registerProcessStateCountTrackRenderer(ctx);
    registerOomScoreTrackRenderer(ctx);
    registerProcessStateSliceTrackRenderer(ctx);
    registerProcessStateGroupTrackRenderer(ctx);

    const group = new TrackNode({
      name: 'Process states',
      isSummary: true,
    });
    group.addChildLast(await this.createConcurrencyTracks(ctx));
    group.addChildLast(await this.createProcessTracks(ctx));
    ctx.defaultWorkspace.addChildInOrder(group);
  }

  // The intrinsic tables only exist if the trace processor build has the
  // android_process_state plugin, and are empty unless the trace actually
  // carries the framework's process state events.
  private async hasProcessStateData(ctx: Trace): Promise<boolean> {
    const result = await ctx.engine.tryQuery(
      `SELECT count() AS cnt FROM __intrinsic_android_process_state`,
    );
    return result.ok && result.value.firstRow({cnt: NUM}).cnt > 0;
  }

  // The alive process count as the group's own track, then one counter per
  // proc state, showing how many processes were in that state at any point in
  // time, ordered by declaration order in the proto, then one per freezer
  // state.
  private async createConcurrencyTracks(ctx: Trace): Promise<TrackNode> {
    const summary = new TrackNode({
      name: 'By state',
      renderer: QUERY_COUNTER_TRACK_RENDERER.bind({
        sqlSource: `
          SELECT ts, concurrency AS value
          FROM _android_process_state_alive_concurrency
        `,
        description:
          'Total number of concurrently alive processes over time, broken down ' +
          'by process state and freezer state underneath.',
      }),
    });

    // States entered and left within the same timestamp never reach a
    // concurrency of 1, so they would only ever render a flat zero track.
    const states = await ctx.engine.query(`
      SELECT
        state,
        state_rank AS rank
      FROM _android_process_state_concurrency
      GROUP BY state
      HAVING max(concurrency) > 0
      ORDER BY rank, state
    `);

    for (const it = states.iter({state: STR}); it.valid(); it.next()) {
      const {state} = it;
      summary.addChildLast(
        new TrackNode({
          name: state,
          renderer: PROCESS_STATE_COUNT_TRACK_RENDERER.bind({
            state,
            label: `in ${state}`,
            concurrencyTable: '_android_process_state_concurrency',
            intervalsTable: '_android_process_state_intervals',
            trackKind: 'process',
            description: `Number of processes concurrently in ${state}.`,
          }),
          facets: [
            PROCESS_STATE_TRACK_FACET.bind({type: TAG_COUNT_TRACK, state}),
          ],
        }),
      );
    }

    const freezerStates = await ctx.engine.query(`
      SELECT state
      FROM _android_freezer_concurrency
      GROUP BY state
      HAVING max(concurrency) > 0
      ORDER BY state
    `);

    for (const it = freezerStates.iter({state: STR}); it.valid(); it.next()) {
      const {state} = it;
      summary.addChildLast(
        new TrackNode({
          name: state,
          renderer: PROCESS_STATE_COUNT_TRACK_RENDERER.bind({
            state,
            label: state.toLowerCase(),
            concurrencyTable: '_android_freezer_concurrency',
            intervalsTable: '_android_freezer_intervals',
            trackKind: 'freezer',
            description: `Number of processes concurrently ${state.toLowerCase()}.`,
          }),
          facets: [
            PROCESS_STATE_TRACK_FACET.bind({
              type: TAG_FREEZER_COUNT_TRACK,
              state,
            }),
          ],
        }),
      );
    }

    return summary;
  }

  // One timeline per process, with its freezer, OOM score, and capability
  // timelines as children when present. Grouped by package, then user, by
  // default, with a command to group by user first.
  private async createProcessTracks(ctx: Trace): Promise<TrackNode> {
    // Not a summary node, so its state lane stays visible when expanded.
    const byProcess = new TrackNode({
      name: 'By process',
      renderer: PROCESS_STATE_GROUP_TRACK_RENDERER.bind({
        table: '_android_process_state_all_states',
        groupKey: 'all',
        description:
          `Most important framework process state among all processes. ` +
          `Empty while none of them is alive. ` +
          `Ignores ${PERSISTENT_STATES.join(' and ')}, which would otherwise ` +
          `hide all other states.`,
      }),
    });
    const groups = ctx.plugins.getPlugin(ProcessThreadGroupsPlugin);

    const processes = await ctx.engine.query(`
      SELECT
        i.upid,
        i.pid,
        i.process_name AS name,
        i.user_id AS userId,
        i.package_name AS packageName,
        p.end_ts AS endTs,
        i.upid IN (SELECT upid FROM _android_freezer_intervals)
          AS hasFreezer,
        i.upid IN (SELECT upid FROM _android_process_oom_scores)
          AS hasOomScore
      FROM _android_process_state_intervals AS i
      JOIN process AS p USING (upid)
      GROUP BY i.upid
      ORDER BY
        i.uid NULLS LAST,
        min(i.ts),
        i.pid
    `);

    const capabilitiesByUpid = new Map<number, string[]>();
    const capabilities = await ctx.engine.query(`
      SELECT upid, capability
      FROM _android_process_capability_intervals
      GROUP BY upid, capability
      ORDER BY upid, capability
    `);
    for (
      const it = capabilities.iter({upid: NUM, capability: STR});
      it.valid();
      it.next()
    ) {
      getOrCreate(capabilitiesByUpid, it.upid, () => []).push(it.capability);
    }

    const processTracks: ProcessTrack[] = [];
    for (
      const it = processes.iter({
        upid: NUM,
        pid: NUM,
        name: STR_NULL,
        userId: NUM_NULL,
        packageName: STR_NULL,
        endTs: LONG_NULL,
        hasFreezer: NUM,
        hasOomScore: NUM,
      });
      it.valid();
      it.next()
    ) {
      const {upid, pid, endTs, hasFreezer, hasOomScore} = it;
      const name = it.name ?? `${pid}`;
      const ownerTrackKey = processTrackUri(upid);
      const processGroup = groups.getGroupForProcess(upid);
      const hasProcessGroup = processGroup !== undefined;
      const procStateFacets: ReadonlyArray<TrackFacetValue<unknown>> = [
        PROCESS_STATE_TRACK_FACET.bind({type: TAG_PROCESS_TRACK, upid}),
        PROCESS_FACET.bind({upid}),
      ];
      const procStateDesc = `Framework process state of ${name} (${pid}) over time.`;

      const overviewNode = new TrackNode({
        id: hasProcessGroup ? `${ownerTrackKey}.overview` : ownerTrackKey,
        name: `Process: ${name} | PID: ${pid}`,
        renderer: PROCESS_STATE_SLICE_TRACK_RENDERER.bind({
          kind: 'process_state',
          upid,
          ownerTrackKey: hasProcessGroup ? ownerTrackKey : undefined,
          description: procStateDesc,
        }),
        facets: procStateFacets,
      });
      const groupNode = new TrackNode({
        id: ownerTrackKey,
        name: 'Process state',
        sortOrder: PROCESS_GROUP_SORT_ORDER,
        renderer: PROCESS_STATE_SLICE_TRACK_RENDERER.bind({
          kind: 'process_state',
          upid,
          description: procStateDesc,
        }),
        facets: procStateFacets,
      });

      if (hasFreezer) {
        const freezerKey = freezerTrackUri(upid);
        const freezerFacets: ReadonlyArray<TrackFacetValue<unknown>> = [
          PROCESS_STATE_TRACK_FACET.bind({type: TAG_FREEZER_TRACK, upid}),
          PROCESS_FACET.bind({upid}),
        ];
        const freezerDesc = `Freezer state of ${name} (${pid}) over time.`;
        overviewNode.addChildLast(
          new TrackNode({
            id: hasProcessGroup ? `${freezerKey}.overview` : freezerKey,
            name: 'Freezer',
            renderer: PROCESS_STATE_SLICE_TRACK_RENDERER.bind({
              kind: 'freezer',
              upid,
              ownerTrackKey: hasProcessGroup ? freezerKey : undefined,
              description: freezerDesc,
            }),
            facets: freezerFacets,
          }),
        );
        groupNode.addChildLast(
          new TrackNode({
            id: freezerKey,
            name: 'Freezer',
            renderer: PROCESS_STATE_SLICE_TRACK_RENDERER.bind({
              kind: 'freezer',
              upid,
              description: freezerDesc,
            }),
            facets: freezerFacets,
          }),
        );
      }

      if (hasOomScore) {
        const oomFacets: ReadonlyArray<TrackFacetValue<unknown>> = [
          PROCESS_STATE_TRACK_FACET.bind({type: TAG_OOM_SCORE_TRACK, upid}),
          PROCESS_FACET.bind({upid}),
        ];
        const oomRenderer = OOM_SCORE_TRACK_RENDERER.bind({
          upid,
          label: `${name} ${pid}`,
          processEnd: endTs !== null ? String(endTs) : undefined,
          description: `OOM adjustment score of ${name} (${pid}) over time.`,
        });
        overviewNode.addChildLast(
          new TrackNode({
            name: 'OOM score',
            renderer: oomRenderer,
            facets: oomFacets,
          }),
        );
        groupNode.addChildLast(
          new TrackNode({
            name: 'OOM score',
            renderer: oomRenderer,
            facets: oomFacets,
          }),
        );
      }

      const processCapabilities = capabilitiesByUpid.get(upid);
      if (processCapabilities !== undefined) {
        const capCountFacets: ReadonlyArray<TrackFacetValue<unknown>> = [
          PROCESS_STATE_TRACK_FACET.bind({type: TAG_CAPABILITY_TRACK, upid}),
          PROCESS_FACET.bind({upid}),
        ];
        const capCountRenderer = QUERY_COUNTER_TRACK_RENDERER.bind({
          sqlSource: `
            SELECT ts, count AS value
            FROM _android_process_capability_count
            WHERE upid = ${upid}
          `,
          description: `Number of enabled capabilities of ${name} (${pid}) over time.`,
        });
        const overviewCapabilitiesNode = new TrackNode({
          name: 'Capabilities',
          renderer: capCountRenderer,
          facets: capCountFacets,
        });
        const groupCapabilitiesNode = new TrackNode({
          name: 'Capabilities',
          renderer: capCountRenderer,
          facets: capCountFacets,
        });

        for (const capability of processCapabilities) {
          const capKey = `${ownerTrackKey}.capability.${capability}`;
          const capFacets: ReadonlyArray<TrackFacetValue<unknown>> = [
            PROCESS_STATE_TRACK_FACET.bind({
              type: TAG_CAPABILITY_TRACK,
              upid,
              capability,
            }),
            PROCESS_FACET.bind({upid}),
          ];
          const capDesc = `Intervals where ${capability} is enabled for ${name} (${pid}).`;
          overviewCapabilitiesNode.addChildLast(
            new TrackNode({
              id: hasProcessGroup ? `${capKey}.overview` : capKey,
              name: capability,
              renderer: PROCESS_STATE_SLICE_TRACK_RENDERER.bind({
                kind: 'capability',
                upid,
                capability,
                ownerTrackKey: hasProcessGroup ? capKey : undefined,
                description: capDesc,
              }),
              facets: capFacets,
            }),
          );
          groupCapabilitiesNode.addChildLast(
            new TrackNode({
              id: capKey,
              name: capability,
              renderer: PROCESS_STATE_SLICE_TRACK_RENDERER.bind({
                kind: 'capability',
                upid,
                capability,
                description: capDesc,
              }),
              facets: capFacets,
            }),
          );
        }

        overviewNode.addChildLast(overviewCapabilitiesNode);
        groupNode.addChildLast(groupCapabilitiesNode);
      }

      processTracks.push({
        node: overviewNode,
        userId: it.userId ?? undefined,
        packageName: it.packageName ?? undefined,
      });
      processGroup?.addChildInOrder(groupNode);
    }

    const packageRenderer = (pkg: string, userId?: number, byUser = false) => {
      const key = packageGroupKey(pkg, userId, byUser);
      const inUser =
        byUser && userId !== undefined ? ` in user ${userId}` : '';
      return PROCESS_STATE_GROUP_TRACK_RENDERER.bind({
        table: byUser
          ? '_android_process_state_user_package_states'
          : '_android_process_state_package_states',
        groupKey: key,
        description:
          `Most important framework process state among the processes of ${pkg}${inUser}. ` +
          `Empty while none of them is alive.`,
      });
    };

    const userRenderer = (userId: number) =>
      PROCESS_STATE_GROUP_TRACK_RENDERER.bind({
        table: '_android_process_state_user_states',
        groupKey: `${userId}`,
        description:
          `Most important framework process state among the processes of user ${userId}. ` +
          `Empty while none of them is alive. ` +
          `Ignores ${PERSISTENT_STATES.join(' and ')}, which would otherwise ` +
          `hide all other states.`,
      });

    let userLanes: Promise<void> | undefined;
    const showGrouping = async (byUser: boolean) => {
      if (byUser) {
        userLanes ??= this.buildUserStateTable(ctx, processTracks);
        await userLanes;
      }
      for (const child of [...byProcess.children]) child.remove();
      if (byUser) {
        // User rows hold many processes, so they are not summary nodes and
        // keep their lane visible when expanded.
        addByUser(
          byProcess,
          processTracks,
          userRenderer,
          /* isSummary= */ false,
          (node, members, userId) =>
            addByPackage(node, members, (pkg) =>
              packageRenderer(pkg, userId, true),
            ),
        );
      } else {
        // User rows within a package hold a few processes, so they are summary
        // nodes like the package rows.
        addByPackage(
          byProcess,
          processTracks,
          (pkg) => packageRenderer(pkg, undefined, false),
          (node, members, pkg) =>
            addByUser(
              node,
              members,
              (id) => packageRenderer(pkg, id, true),
              /* isSummary= */ true,
            ),
        );
      }
    };

    await this.buildMinStateTable(
      ctx,
      '_android_process_state_all_states',
      `'all'`,
      'TRUE',
      PERSISTENT_STATES,
    );
    await this.buildPackageStateTable(ctx, processTracks, false);
    await this.buildPackageStateTable(ctx, processTracks, true);
    await showGrouping(false);
    ctx.commands.registerCommand({
      id: `${ProcessState.id}#GroupByPackageAndUser`,
      name: 'Process states: Group by package > user > process',
      callback: () => showGrouping(false),
    });
    ctx.commands.registerCommand({
      id: `${ProcessState.id}#GroupByUserAndPackage`,
      name: 'Process states: Group by user > package > process',
      callback: () => showGrouping(true),
    });

    return byProcess;
  }

  // One lane per package (optionally split by user) with the most important
  // state among its processes at each moment.
  private async buildPackageStateTable(
    ctx: Trace,
    processes: ReadonlyArray<ProcessTrack>,
    byUser: boolean,
  ): Promise<void> {
    if (!processes.some((p) => p.packageName !== undefined)) return;
    const table = byUser
      ? '_android_process_state_user_package_states'
      : '_android_process_state_package_states';
    const keyExpr = byUser
      ? `coalesce(user_id, -1) || ':' || package_name`
      : 'package_name';
    await this.buildMinStateTable(
      ctx,
      table,
      keyExpr,
      'package_name IS NOT NULL',
    );
  }

  private async buildUserStateTable(
    ctx: Trace,
    processes: ReadonlyArray<ProcessTrack>,
  ): Promise<void> {
    if (!processes.some((p) => p.userId !== undefined)) return;
    await this.buildMinStateTable(
      ctx,
      '_android_process_state_user_states',
      'cast(user_id AS TEXT)',
      'user_id IS NOT NULL',
      PERSISTENT_STATES,
    );
  }

  private async buildMinStateTable(
    ctx: Trace,
    table: string,
    keyExpr: string,
    whereExpr: string,
    excludedStates: ReadonlyArray<string> = [],
  ): Promise<void> {
    const ignored = ['NONEXISTENT', 'EXITED', ...excludedStates]
      .map((state) => `'${state}'`)
      .join(', ');

    await ctx.engine.query(`
      -- Open intervals (dur = -1) run to the end of the trace.
      CREATE PERFETTO TABLE ${table}_segments AS
      FROM (
        SELECT
          ${keyExpr} AS group_key,
          ts,
          iif(dur < 0, trace_end() - ts, dur) AS dur,
          state_rank
        FROM _android_process_state_intervals
        WHERE ${whereExpr}
          AND state NOT IN (${ignored})
          AND dur != 0
      )
      |> INTERVAL FLATTEN PER group_key AGGREGATE MIN(state_rank) AS rank;

      -- FLATTEN cuts at every state change of every process: merge the
      -- contiguous segments that keep the same state.
      CREATE PERFETTO TABLE ${table} AS
      WITH
        segments AS (
          SELECT
            *,
            lag(rank) OVER w IS NOT rank OR lag(ts + dur) OVER w != ts
              AS starts_run
          FROM ${table}_segments
          WINDOW w AS (PARTITION BY group_key ORDER BY ts)
        ),
        runs AS (
          SELECT
            *,
            sum(starts_run) OVER (PARTITION BY group_key ORDER BY ts) AS run
          FROM segments
        )
      SELECT
        row_number() OVER (ORDER BY group_key, min(ts)) AS id,
        min(ts) AS ts,
        max(ts + dur) - min(ts) AS dur,
        group_key,
        r.state
      FROM runs
      JOIN _android_process_state_rank AS r USING (rank)
      GROUP BY group_key, run;
    `);
  }
}
