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
import './styles.scss';
import type {Trace} from '../../public/trace';
import type {PerfettoPlugin} from '../../public/plugin';
import type {time} from '../../base/time';
import {NUM, STR} from '../../trace_processor/query_result';
import {createHeapProfileTrack} from './heap_profile_track';
import {TrackNode} from '../../public/workspace';
import {
  createPerfettoTable,
  createPerfettoView,
} from '../../trace_processor/sql_utils';
import ProcessThreadGroupsPlugin from '../dev.perfetto.ProcessThreadGroups';
import type {Track} from '../../public/track';
import {
  TREE_EXPLORER_STATE_SCHEMA,
  type TreeExplorerState,
} from '../../widgets/tree_explorer';
import {DrawerPanelVisibility} from '../../widgets/drawer_panel';
import type {Storage} from '../../public/trace';
import {z} from 'zod';
import {Memo} from '../../base/memo';
import {
  isProfileDescriptor,
  type ProfileDescriptor,
  profileDescriptor,
  ProfileType,
} from './common';
import {
  areaSelectionKey,
  type AreaSelection,
  type AreaSelectionTab,
} from '../../public/selection';
import {HeapProfileFlamegraphDetailsPanel} from './heap_profile_details_panel';
import {isHeapGraphIncomplete} from './incomplete_flamegraph';
import {EvtSource} from '../../base/events';
import type {App} from '../../public/app';
import type {Setting} from '../../public/settings';
import {sqliteString} from '../../base/string_utils';
import {showModal} from '../../widgets/modal';
import {
  type HeapProfileDeeplinkArgs,
  parseHeapProfileDeeplinkArgs,
  resolveFlamegraphMetricName,
} from './deeplink';

const EVENT_TABLE_NAME = 'heap_profile_events';

export const HEAP_PROFILE_PLUGIN_STATE_SCHEMA = z.record(
  z.enum(ProfileType),
  z.object({
    trackFlamegraphState: TREE_EXPLORER_STATE_SCHEMA.optional(),
    areaSelectionFlamegraphState: TREE_EXPLORER_STATE_SCHEMA.optional(),
  }),
);

type HeapProfilePluginState = z.infer<typeof HEAP_PROFILE_PLUGIN_STATE_SCHEMA>;

function trackUri(upid: number, type: string): string {
  return `/process_${upid}/${type}_heap_profile`;
}

export default class HeapProfilePlugin implements PerfettoPlugin {
  static readonly id = 'dev.perfetto.HeapProfile';
  static readonly dependencies = [ProcessThreadGroupsPlugin];

  // Defined here (Memscope's dependency) so both Memscope and HeapProfile can
  // read the setting without a circular import.
  static openMemoryExplorerByDefaultSetting: Setting<boolean>;

  static onActivate(app: App) {
    HeapProfilePlugin.openMemoryExplorerByDefaultSetting =
      app.settings.register({
        id: 'dev.perfetto.OpenMemoryOverviewByDefault',
        name: 'Open Memory Explorer by default',
        description:
          'Open traces with smaps snapshots or standalone Java heap dumps in ' +
          'Memory Explorer instead of the timeline.',
        schema: z.boolean(),
        defaultValue: true,
      });
  }

  private readonly trackMap = new Map<string, Track>();
  private flamegraphGeneration = 0;

  private readonly nodeSelectedEvt = new EvtSource<{
    pathHashes: string;
    isDominator: boolean;
    upid: number;
    ts: time;
  }>();

  registerOnNodeSelectedListener(
    cb: (args: {
      pathHashes: string;
      isDominator: boolean;
      upid: number;
      ts: time;
    }) => void,
  ): Disposable {
    return this.nodeSelectedEvt.addListener(cb);
  }

  async onTraceLoad(
    trace: Trace,
    openerArgs?: Record<string, unknown>,
  ): Promise<void> {
    const deeplinkArgs =
      openerArgs !== undefined
        ? parseHeapProfileDeeplinkArgs(openerArgs)
        : undefined;

    const storage = trace.registerStorage({
      id: HeapProfilePlugin.id,
      schema: HEAP_PROFILE_PLUGIN_STATE_SCHEMA,
      defaultValue: {
        [ProfileType.NATIVE_HEAP_PROFILE]: {},
        [ProfileType.GENERIC_HEAP_PROFILE]: {},
        [ProfileType.JAVA_HEAP_SAMPLES]: {},
        [ProfileType.JAVA_HEAP_GRAPH]: {},
        [ProfileType.OOME_CALLSTACK]: {},
      },
    });
    await this.createHeapProfileTable(trace);
    // Ordered by priority, so the tracks and the area-selection flamegraph tabs
    // registered below come out in the right order.
    const heapTypes = await this.getHeapTypes(trace);
    await this.addProcessTracks(trace, heapTypes, storage);

    // For applicable heap types, register an area selection
    for (const heapType of heapTypes) {
      const descriptor = profileDescriptor(heapType.type);
      if (
        descriptor.type === ProfileType.JAVA_HEAP_GRAPH ||
        descriptor.type === ProfileType.OOME_CALLSTACK
      ) {
        // There's no area selection for java heap dumps or OOME callstacks.
        continue;
      }
      trace.selection.registerAreaSelectionTab(
        this.heapProfileSelectionHandler(
          trace,
          descriptor,
          heapType.priority,
          storage,
        ),
      );
    }

    trace.onTraceReady.addListener(async () => {
      await this.selectHeapProfile(trace, storage, deeplinkArgs);
    });

    trace.commands.registerCommand({
      id: 'dev.perfetto.HeapProfile#focusFlamegraph',
      name: 'Focus heap profile flamegraph',
      callback: async (rawArgs?: unknown) => {
        const args = (
          typeof rawArgs === 'string' ? JSON.parse(rawArgs) : (rawArgs ?? {})
        ) as {
          process?: string;
          type?: string;
          metric?: string;
          displayMode?: 'flamegraph' | 'tree' | 'flat';
          view?: TreeExplorerState['view'];
          filters?: TreeExplorerState['filters'];
          fullscreen?: boolean;
        };
        const whereClauses: string[] = [];
        if (args.process) {
          const procExpr = sqliteString(args.process);
          whereClauses.push(
            `(p.name = ${procExpr} OR p.cmdline = ${procExpr} OR p.name LIKE '%' || ${procExpr} || '%')`,
          );
        }
        if (args.type) {
          whereClauses.push(
            `e.type = ${sqliteString(args.type.startsWith('heap_profile:') || args.type === 'java_heap_graph' ? args.type : `heap_profile:${args.type}`)}`,
          );
        }
        const whereSql =
          whereClauses.length > 0 ? `WHERE ${whereClauses.join(' AND ')}` : '';
        const res = await trace.engine.query(`
          SELECT e.id AS id, e.upid AS upid, e.type AS type
          FROM ${EVENT_TABLE_NAME} e
          LEFT JOIN process p USING (upid)
          ${whereSql}
          ORDER BY e.priority, e.ts
          LIMIT 1
        `);
        const row = res.maybeFirstRow({id: NUM, upid: NUM, type: STR});
        if (!row) return;
        const uri = trackUri(row.upid, row.type);
        const profileType = profileDescriptor(row.type).type;
        const current = storage.get();
        const prev =
          current[profileType]?.areaSelectionFlamegraphState ??
          current[profileType]?.trackFlamegraphState;
        const nextState: TreeExplorerState = {
          selectedMetricId:
            args.metric ?? prev?.selectedMetricId ?? 'Unreleased Malloc Size',
          addedMetricIds: prev?.addedMetricIds ?? [],
          displayMode: args.displayMode ?? 'flamegraph',
          filters: args.filters ?? [],
          view: args.view ?? {kind: 'TOP_DOWN'},
        };
        this.flamegraphGeneration++;
        storage.set({
          ...current,
          [profileType]: {
            trackFlamegraphState: nextState,
            areaSelectionFlamegraphState: nextState,
          },
        });
        trace.navigate('#!/viewer');
        const trackNode = trace.currentWorkspace.getTrackByUri(uri);
        if (trackNode) {
          let p = trackNode.parent;
          while (p) {
            p.expand();
            p = p.parent;
          }
          if (!trace.currentWorkspace.hasPinnedTrack(trackNode)) {
            trace.currentWorkspace.pinTrack(trackNode);
          }
        }
        if (
          profileType === ProfileType.JAVA_HEAP_GRAPH ||
          profileType === ProfileType.OOME_CALLSTACK
        ) {
          trace.selection.selectTrackEvent(uri, row.id);
        } else {
          trace.selection.selectArea({
            start: trace.traceInfo.start,
            end: trace.traceInfo.end,
            trackUris: [uri],
          });
        }
        trace.tabs.showTab('current_selection');
        const tabsImpl = trace.tabs as unknown as {
          setTabPanelVisibility?: (v: DrawerPanelVisibility) => void;
        };
        tabsImpl.setTabPanelVisibility?.(
          args.fullscreen === false
            ? DrawerPanelVisibility.VISIBLE
            : DrawerPanelVisibility.FULLSCREEN,
        );
        m.redraw();
      },
    });
  }

  private async createHeapProfileTable(trace: Trace) {
    await trace.engine.query(
      'INCLUDE PERFETTO MODULE android.memory.heap_graph.oome;',
    );
    await trace.engine.query(
      'INCLUDE PERFETTO MODULE android.memory.heap_profile.intervals;',
    );

    await createPerfettoTable({
      engine: trace.engine,
      name: EVENT_TABLE_NAME,
      as: `
        WITH events AS (
          -- heap_graph already has exactly one row per dump (with its own id),
          -- so read it directly rather than de-duplicating the much larger
          -- heap_graph_object table down to one row per dump.
          SELECT
            id,
            ts,
            upid,
            0 AS dur,
            0 AS depth,
            'java_heap_graph' AS type,
            NULL AS retained,
            NULL AS allocated,
            NULL AS delta
          FROM heap_graph

          UNION ALL

          -- Draw each dump over its profiling interval (see the module). The
          -- byte totals are surfaced in the slice name / tooltip.
          SELECT
            id,
            ts,
            upid,
            dur,
            0 AS depth,
            'heap_profile:' || heap_name AS type,
            retained,
            allocated,
            delta
          FROM _android_heap_profile_intervals

          UNION ALL

          SELECT
            id,
            ts,
            upid,
            0 AS dur,
            0 AS depth,
            'oome_callstack' AS type,
            NULL AS retained,
            NULL AS allocated,
            NULL AS delta
          FROM heap_graph
          WHERE dump_reason = 'OOME'
        )

        -- Display/selection priority: lower comes first. This is the single
        -- source of truth; TypeScript reads it back for track ordering.
        SELECT
          *,
          CASE type
            WHEN 'java_heap_graph' THEN 0
            WHEN 'heap_profile:libc.malloc' THEN 1
            WHEN 'heap_profile:com.android.art' THEN 2
            WHEN 'oome_callstack' THEN 4
            ELSE 3
          END AS priority
        FROM events
      `,
    });
  }

  private async getHeapTypes(
    trace: Trace,
  ): Promise<ReadonlyArray<{type: string; priority: number}>> {
    const heapTypesResult = await trace.engine.query(`
      SELECT DISTINCT type, priority
      FROM ${EVENT_TABLE_NAME}
      ORDER BY priority
    `);
    const heapTypes = [];
    for (
      const it = heapTypesResult.iter({type: STR, priority: NUM});
      it.valid();
      it.next()
    ) {
      heapTypes.push({type: it.type, priority: it.priority});
    }
    return heapTypes;
  }

  private async addProcessTracks(
    trace: Trace,
    heapTypes: ReadonlyArray<{type: string; priority: number}>,
    storage: Storage<HeapProfilePluginState>,
  ) {
    const trackGroupsPlugin = trace.plugins.getPlugin(
      ProcessThreadGroupsPlugin,
    );
    const incomplete = await this.getIncomplete(trace);

    let typeIdx = 0;
    for (const heapType of heapTypes) {
      // Create a view for this particular type
      const viewName = `${EVENT_TABLE_NAME}_view_${typeIdx}`;
      await createPerfettoView({
        engine: trace.engine,
        name: viewName,
        as: `
          SELECT *
          FROM ${EVENT_TABLE_NAME}
          WHERE type = '${heapType.type}'
        `,
      });
      typeIdx++;

      const upidResult = await trace.engine.query(`
        SELECT DISTINCT upid
        FROM ${viewName}
      `);

      const upids = [];
      for (const it = upidResult.iter({upid: NUM}); it.valid(); it.next()) {
        upids.push(it.upid);
      }

      for (const upid of upids) {
        const group = trackGroupsPlugin.getGroupForProcess(upid);
        if (!group) continue;

        const uri = trackUri(upid, heapType.type);
        const descriptor = profileDescriptor(heapType.type);
        const track: Track = {
          uri,
          tags: {
            upid: upid,
            kinds: [heapType.type],
          },
          renderer: createHeapProfileTrack(
            trace,
            uri,
            viewName,
            upid,
            incomplete,
            storage.get()[descriptor.type]?.trackFlamegraphState,
            (state) => {
              const current = storage.get();
              storage.set({
                ...current,
                [descriptor.type]: {
                  ...current[descriptor.type],
                  trackFlamegraphState: state,
                },
              });
            },
            heapType.type === 'java_heap_graph'
              ? (args) => this.nodeSelectedEvt.notify(args)
              : undefined,
          ),
        };
        trace.tracks.registerTrack(track);

        this.trackMap.set(uri, track);
        const trackNode = new TrackNode({
          uri,
          name: descriptor.label,
          sortOrder: -30 + heapType.priority,
        });
        group.addChildInOrder(trackNode);
      }
    }
  }

  private async getIncomplete(trace: Trace): Promise<boolean> {
    return isHeapGraphIncomplete(trace);
  }

  private async selectHeapProfile(
    ctx: Trace,
    storage: Storage<HeapProfilePluginState>,
    deeplinkArgs?: HeapProfileDeeplinkArgs,
  ) {
    const memoryExplorerTookOver = ctx.getCurrentRoute().page === '/memory';
    const whereClauses: string[] = [];
    if (deeplinkArgs !== undefined || memoryExplorerTookOver) {
      whereClauses.push(
        `e.type != 'java_heap_graph' AND e.type != 'oome_callstack'`,
      );
    }
    if (deeplinkArgs?.process !== undefined) {
      const processExpr = sqliteString(deeplinkArgs.process);
      whereClauses.push(
        `(p.name = ${processExpr} OR p.cmdline = ${processExpr})`,
      );
    }
    if (deeplinkArgs?.type !== undefined) {
      whereClauses.push(
        `e.type = ${sqliteString(`heap_profile:${deeplinkArgs.type}`)}`,
      );
    }
    const whereClause =
      whereClauses.length > 0 ? `WHERE ${whereClauses.join(' AND ')}` : '';
    const result = await ctx.engine.query(`
        SELECT e.id AS id, e.upid AS upid, e.type AS type
        FROM ${EVENT_TABLE_NAME} e
        LEFT JOIN process p USING (upid)
        ${whereClause}
        ORDER BY e.priority, e.ts
        LIMIT 1
      `);

    const iter = result.maybeFirstRow({id: NUM, upid: NUM, type: STR});
    if (!iter) {
      if (deeplinkArgs !== undefined) {
        showMissingHeapProfileModal(deeplinkArgs);
      }
      return;
    }

    const uri = trackUri(iter.upid, iter.type);
    const track = this.trackMap.get(uri);
    if (!track) {
      if (deeplinkArgs !== undefined) {
        showMissingHeapProfileModal(deeplinkArgs);
      }
      return;
    }

    const profileType = profileDescriptor(iter.type).type;

    if (deeplinkArgs?.metric !== undefined) {
      const metricName = resolveFlamegraphMetricName(
        profileType,
        deeplinkArgs.metric,
      );
      if (metricName !== undefined) {
        const initialTreeState = {
          selectedMetricId: metricName,
          addedMetricIds: [],
          displayMode: 'flamegraph' as const,
          filters: [],
          view: {kind: 'TOP_DOWN' as const},
        };
        const current = storage.get();
        const existing = current[profileType];
        if (
          existing?.trackFlamegraphState === undefined ||
          existing?.areaSelectionFlamegraphState === undefined
        ) {
          storage.set({
            ...current,
            [profileType]: {
              trackFlamegraphState:
                existing?.trackFlamegraphState ?? initialTreeState,
              areaSelectionFlamegraphState:
                existing?.areaSelectionFlamegraphState ?? initialTreeState,
            },
          });
        }
      }
    }

    if (
      profileType === ProfileType.JAVA_HEAP_GRAPH ||
      profileType === ProfileType.OOME_CALLSTACK
    ) {
      ctx.selection.selectTrackEvent(track.uri, iter.id);
    } else {
      let trackUris: string[] = [];
      if (deeplinkArgs?.type !== undefined) {
        // When a specific profile type was requested (e.g. native vs ART),
        // highlight only that profile's track rather than all heap tracks of
        // the process.
        trackUris = [uri];
      } else {
        // Select every area-selectable heap track for this process so each heap
        // flamegraph tab has its track in the selection and actually renders.
        const tracksResult = await ctx.engine.query(`
          SELECT DISTINCT type
          FROM ${EVENT_TABLE_NAME}
          WHERE upid = ${iter.upid}
            AND type != 'java_heap_graph'
            AND type != 'oome_callstack'
        `);
        for (const it = tracksResult.iter({type: STR}); it.valid(); it.next()) {
          const trackUriForType = trackUri(iter.upid, it.type);
          if (this.trackMap.has(trackUriForType)) {
            trackUris.push(trackUriForType);
          }
        }
      }
      ctx.selection.selectArea({
        start: ctx.traceInfo.start,
        end: ctx.traceInfo.end,
        trackUris: trackUris.length > 0 ? trackUris : [uri],
      });
      ctx.scrollTo({
        track: {uri, expandGroup: true},
      });
    }
  }

  private heapProfileSelectionHandler(
    trace: Trace,
    descriptor: ProfileDescriptor,
    priority: number,
    storage: Storage<HeapProfilePluginState>,
  ): AreaSelectionTab {
    // One panel at a time, created for the selection it renders and disposed by
    // the memo as soon as the selection moves on. One memo per registered tab:
    // the selection key alone does not distinguish two heap types.
    const panelMemo = new Memo<HeapProfileFlamegraphDetailsPanel | undefined>();
    return {
      id: `heap_profiler_flamegraph_selection_${descriptor.heapName}`,
      name: `${descriptor.label} flamegraph`,
      // AreaSelectionTab priority is "higher first", so negate our
      // "lower first" priority to keep the same order (native before ART).
      priority: -priority,
      render: (selection: AreaSelection) => {
        const panel = panelMemo.use({
          key: `${areaSelectionKey(selection)}:${this.flamegraphGeneration}`,
          compute: () => {
            const upids = matchingTracks(selection, descriptor.type).map(
              (track) => track.tags!.upid,
            );
            // For the time being support selecting exactly one process.
            return upids.length !== 1
              ? undefined
              : new HeapProfileFlamegraphDetailsPanel(
                  trace,
                  false,
                  upids[0]!,
                  descriptor,
                  selection.start,
                  selection.end,
                  storage.get()[descriptor.type]?.areaSelectionFlamegraphState,
                  (state) => {
                    const current = storage.get();
                    storage.set({
                      ...current,
                      [descriptor.type]: {
                        ...current[descriptor.type],
                        areaSelectionFlamegraphState: state,
                      },
                    });
                  },
                  /* isAreaSelection= */ true,
                );
          },
        });
        // Hide the tab entirely when this selection has no flamegraph for this
        // heap type, rather than showing a tab handle with empty content.
        if (panel === undefined) {
          return undefined;
        }
        return {isLoading: false, content: panel.render()};
      },
    };
  }
}

function showMissingHeapProfileModal(args: HeapProfileDeeplinkArgs) {
  const filters: string[] = [];
  if (args.process !== undefined) {
    filters.push(`process "${args.process}"`);
  }
  if (args.type !== undefined) {
    filters.push(`type "${args.type}"`);
  }
  const target = filters.length > 0 ? ` for ${filters.join(' and ')}` : '';
  showModal({
    title: 'Heap profile not found',
    content: m(
      'div',
      `No matching heap profile was found in this trace${target}.`,
    ),
    buttons: [{text: 'OK', primary: true}],
  });
}

function matchingTracks(
  selection: AreaSelection,
  profileType: ProfileType,
): Track[] {
  return selection.tracks.filter((track) => {
    for (const kind of track.tags?.kinds || []) {
      if (
        isProfileDescriptor(kind) &&
        profileDescriptor(kind).type === profileType
      ) {
        return true;
      }
    }
    return false;
  });
}

export async function traceHasTimelineData(ctx: Trace): Promise<boolean> {
  // We treat a small number of slices as not having timeline data cos
  // there are some inevitable slices like trace triggers on oom etc.
  const res = await ctx.engine.query(`
    SELECT
      (SELECT count(id) FROM slice) > 50 OR
      EXISTS(SELECT 1 FROM sched) OR
      EXISTS(SELECT 1 FROM heap_profile_allocation) OR
      EXISTS(SELECT 1 FROM perf_sample)
      AS res
  `);
  return res.firstRow({res: NUM}).res > 0;
}
