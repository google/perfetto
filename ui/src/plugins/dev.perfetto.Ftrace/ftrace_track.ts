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
import {z} from 'zod';
import {valueIfAllEqual} from '../../base/array_utils';
import {Icons} from '../../base/semantic_icons';
import {Duration, Time} from '../../base/time';
import {materialColorScheme} from '../../components/colorizer';
import type {Cpu} from '../../components/cpu';
import {SliceTrack} from '../../components/tracks/slice_track';
import type {Storage, Trace} from '../../public/trace';
import {
  defineTrackComponent,
  defineTrackParamSetting,
  defineTrackRendererId,
  type TrackComponentInstance,
  type TrackSettingDescriptor,
} from '../../public/track';
import {SourceDataset} from '../../trace_processor/dataset';
import {LONG, NUM, NUM_NULL, STR} from '../../trace_processor/query_result';
import {escapeGlob, escapeSearchQuery} from '../../trace_processor/query_utils';
import {sqlValueToSqliteString} from '../../trace_processor/sql_utils';
import {MenuItem} from '../../widgets/menu';
import {TextInput} from '../../widgets/text_input';
import type {FtracePluginState} from './common';
import {FtraceEventDetailsPanel} from './ftrace_details_panel';

const FTRACE_INSTANT_WIDTH_PX = 8;

export const FTRACE_TRACK_PARAMS_SCHEMA = z.object({
  ucpu: z.number(),
  cpuLabel: z.string().optional(),
  eventFilter: z.string().optional(),
});

export type FtraceTrackParams = z.infer<typeof FTRACE_TRACK_PARAMS_SCHEMA>;

export const FTRACE_TRACK_RENDERER = defineTrackRendererId(
  'dev.perfetto.FtraceTrack',
  FTRACE_TRACK_PARAMS_SCHEMA,
);

function buildEventWhereParts(
  excludeList: ReadonlyArray<string>,
  eventFilter?: string,
): string[] {
  const parts: string[] = [];
  if (excludeList.length > 0) {
    const excluded = excludeList.map(sqlValueToSqliteString).join(', ');
    parts.push(`name NOT IN (${excluded})`);
  }
  const trimmed = eventFilter?.trim();
  if (trimmed) {
    parts.push(`name GLOB ${escapeGlob(trimmed)}`);
  }
  return parts;
}

export function registerFtraceTrackRenderer(
  trace: Trace,
  storage: Storage<FtracePluginState>,
  cpus: ReadonlyArray<Cpu>,
): void {
  if (trace.tracks.getTrackRenderer(FTRACE_TRACK_RENDERER.id) !== undefined) {
    return;
  }

  const cpuByUcpu = new Map(cpus.map((c) => [c.ucpu, c]));

  const cpuSettingDescriptor: TrackSettingDescriptor<number> = {
    name: 'CPU',
    description: 'Select which CPU ftrace events to display on this track',
    render(setter, values) {
      const value = valueIfAllEqual(values);
      const currentLabel =
        value !== undefined
          ? (cpuByUcpu.get(value)?.toString() ?? String(value))
          : 'mixed';
      return m(
        MenuItem,
        {label: `CPU (currently: ${currentLabel})`},
        cpus.map((cpu) =>
          m(MenuItem, {
            label: `CPU ${cpu.toString()}`,
            icon:
              value === cpu.ucpu ? Icons.RadioChecked : Icons.RadioUnchecked,
            onclick: () => setter(cpu.ucpu),
          }),
        ),
      );
    },
  };

  const eventFilterSettingDescriptor: TrackSettingDescriptor<string> = {
    name: 'Event filter',
    description: 'Glob filter for ftrace event names on this track',
    render(setter, values) {
      const value = valueIfAllEqual(values);
      return m(TextInput, {
        leftIcon: Icons.Filter,
        placeholder:
          value === undefined ? 'Mixed event filters...' : 'Filter events...',
        value: value ?? '',
        onInput: (val) => setter(val),
        onkeydown: (e: KeyboardEvent) => {
          if (e.key !== 'Escape') {
            e.stopPropagation();
          }
        },
      });
    },
  };

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<FtraceTrackParams>({
      id: FTRACE_TRACK_RENDERER.id,
      schema: FTRACE_TRACK_PARAMS_SCHEMA,
      description: (params) =>
        `Ftrace events for CPU ${params.cpuLabel ?? params.ucpu}`,
      settings: [
        defineTrackParamSetting<FtraceTrackParams, number>({
          descriptor: cpuSettingDescriptor,
          getValue: (params) => params.ucpu,
          setValue: (params, ucpu) => ({
            ...params,
            ucpu,
            cpuLabel: cpuByUcpu.get(ucpu)?.toString(),
          }),
        }),
        defineTrackParamSetting<FtraceTrackParams, string>({
          descriptor: eventFilterSettingDescriptor,
          getValue: (params) => params.eventFilter ?? '',
          setValue: (params, eventFilter) => ({
            ...params,
            eventFilter: eventFilter.length > 0 ? eventFilter : undefined,
          }),
        }),
      ],
      createInstance: ({
        trackKey,
      }): TrackComponentInstance<FtraceTrackParams> => {
        let currentParams: FtraceTrackParams | undefined;

        const sliceTrack = SliceTrack.create({
          trace,
          uri: trackKey,
          rootTableName: 'ftrace_event',
          dataset: () => {
            // This dataset can change depending on the filter settings, so we
            // pass a function in here instead of a static dataset. This
            // function is called every render cycle by the track to see if the
            // dataset has changed.
            const whereParts = buildEventWhereParts(
              storage.get().filter.excludeList,
              currentParams?.eventFilter,
            );
            const whereClause =
              whereParts.length > 0 ? `WHERE ${whereParts.join(' AND ')}` : '';
            return new SourceDataset({
              src: `
                SELECT *
                FROM ftrace_event
                ${whereClause}
              `,
              schema: {
                id: NUM,
                ts: LONG,
                name: STR,
                cpu: NUM,
              },
              filter: {
                col: 'ucpu',
                eq: currentParams?.ucpu ?? -1,
              },
            });
          },
          colorizer: (row) => materialColorScheme(row.name),
          instantStyle: {
            width: FTRACE_INSTANT_WIDTH_PX,
            render: (ctx, r) => ctx.fillRect(r.x, r.y, r.width, r.height),
          },
          tooltip: (row) => row.row.name,
          detailsPanel: (row) => new FtraceEventDetailsPanel(trace, row.id),
        });

        return {
          render(ctx, params) {
            currentParams = params;
            return sliceTrack.render(ctx);
          },
          getHeight(_params) {
            return sliceTrack.getHeight();
          },
          getSliceVerticalBounds(depth, _params) {
            return sliceTrack.getSliceVerticalBounds(depth);
          },
          getTrackShellButtons(_params) {
            return sliceTrack.getTrackShellButtons();
          },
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
          [Symbol.dispose]() {
            sliceTrack[Symbol.dispose]();
          },
        };
      },
      async resolveEventBounds(eventId, params) {
        const res = await trace.engine.query(`
          SELECT ts
          FROM ftrace_event
          WHERE id = ${eventId} AND ucpu = ${params.ucpu}
        `);
        const row = res.maybeFirstRow({ts: LONG});
        if (row === undefined) return undefined;
        return {
          ts: Time.fromRaw(row.ts),
          dur: Duration.ZERO,
        };
      },
      async findAdjacentEvent(eventId, direction, params) {
        const whereParts = [
          `ucpu = ${params.ucpu}`,
          ...buildEventWhereParts(
            storage.get().filter.excludeList,
            params.eventFilter,
          ),
        ];
        const windowFunc = direction === 'next' ? 'LEAD' : 'LAG';
        const res = await trace.engine.query(`
          WITH cte AS (
            SELECT
              id,
              ${windowFunc}(id) OVER (ORDER BY ts, id) AS adjacentId
            FROM ftrace_event
            WHERE ${whereParts.join(' AND ')}
          )
          SELECT adjacentId FROM cte WHERE id = ${eventId}
        `);
        const adjacentId = res.maybeFirstRow({
          adjacentId: NUM_NULL,
        })?.adjacentId;
        return adjacentId ?? undefined;
      },
      detailsPanel(sel) {
        return new FtraceEventDetailsPanel(trace, sel.eventId);
      },
    }),
  );

  trace.search?.registerNodeSearchProvider({
    name: 'Ftrace tracks',
    async search(nodes, searchTerm, engine) {
      // Group ftrace track nodes by their normalized per-track eventFilter so
      // tracks sharing a filter (most commonly no filter) run a single query.
      const nodesByFilter = new Map<string, Map<number, string>>();
      for (const node of nodes) {
        const params = node.getRendererParams(FTRACE_TRACK_RENDERER);
        if (params === undefined) continue;
        const filterKey = params.eventFilter?.trim() ?? '';
        let ucpuMap = nodesByFilter.get(filterKey);
        if (ucpuMap === undefined) {
          ucpuMap = new Map<number, string>();
          nodesByFilter.set(filterKey, ucpuMap);
        }
        ucpuMap.set(params.ucpu, node.key);
      }
      if (nodesByFilter.size === 0) return [];

      const searchLiteral = escapeSearchQuery(searchTerm);
      const excludeList = storage.get().filter.excludeList;
      const matches = [];

      for (const [filterKey, trackKeyByUcpu] of nodesByFilter) {
        const ucpuList = Array.from(trackKeyByUcpu.keys()).join(',');
        const whereParts = [
          `ucpu IN (${ucpuList})`,
          `name GLOB ${searchLiteral}`,
          ...buildEventWhereParts(excludeList, filterKey || undefined),
        ];

        const res = await engine.query(`
          SELECT id, ts, ucpu
          FROM ftrace_event
          WHERE ${whereParts.join(' AND ')}
          ORDER BY ts
        `);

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
      }
      return matches;
    },
  });
}
