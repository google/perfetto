// Copyright (C) 2024 The Android Open Source Project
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
import {Duration, Time} from '../../base/time';
import {SliceTrack} from '../../components/tracks/slice_track';
import type {Trace} from '../../public/trace';
import {
  defineTrackComponent,
  defineTrackRendererId,
  type TrackComponentInstance,
} from '../../public/track';
import {SourceDataset} from '../../trace_processor/dataset';
import {LONG, NUM, NUM_NULL, STR} from '../../trace_processor/query_result';
import {escapeSearchQuery} from '../../trace_processor/query_utils';
import {GenericSliceDetailsTab} from './generic_slice_details_tab';
import {PageLoadDetailsPanel} from './page_load_details_panel';
import {StartupDetailsPanel} from './startup_details_panel';
import {WebContentInteractionPanel} from './web_content_interaction_details_panel';

export const CRITICAL_USER_INTERACTION_TRACK_PARAMS_SCHEMA = z.object({});

export type CriticalUserInteractionTrackParams = z.infer<
  typeof CRITICAL_USER_INTERACTION_TRACK_PARAMS_SCHEMA
>;

export const CRITICAL_USER_INTERACTION_TRACK_RENDERER = defineTrackRendererId(
  'org.chromium.CriticalUserInteraction.Track',
  CRITICAL_USER_INTERACTION_TRACK_PARAMS_SCHEMA,
);

const INTERACTIONS_SQL = `
  SELECT
    hash(type, scoped_id) AS id,
    scoped_id AS scopedId,
    name,
    ts,
    dur,
    type
  FROM chrome_interactions
`;

function createDetailsPanel(trace: Trace, id: number, type: string) {
  switch (type) {
    case 'chrome_page_loads':
      return new PageLoadDetailsPanel(trace, id);
    case 'chrome_startups':
      return new StartupDetailsPanel(trace, id);
    case 'chrome_web_content_interactions':
      return new WebContentInteractionPanel(trace, id);
    default:
      return new GenericSliceDetailsTab(
        trace,
        'chrome_interactions',
        id,
        'Chrome Interaction',
      );
  }
}

export function registerCriticalUserInteractionTrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(
      CRITICAL_USER_INTERACTION_TRACK_RENDERER.id,
    ) !== undefined
  ) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<CriticalUserInteractionTrackParams>({
      id: CRITICAL_USER_INTERACTION_TRACK_RENDERER.id,
      schema: CRITICAL_USER_INTERACTION_TRACK_PARAMS_SCHEMA,
      createInstance: ({
        trackKey,
      }): TrackComponentInstance<CriticalUserInteractionTrackParams> => {
        const sliceTrack = SliceTrack.create({
          trace,
          uri: trackKey,
          dataset: new SourceDataset({
            schema: {
              id: NUM,
              ts: LONG,
              dur: LONG,
              name: STR,
              scopedId: NUM,
              type: STR,
            },
            // The scoped_id is not a unique identifier within the table;
            // generate a unique id from type and scoped_id on the fly to use
            // for slice selection.
            src: INTERACTIONS_SQL,
          }),
          detailsPanel: (row) => createDetailsPanel(trace, row.id, row.type),
        });

        return {
          render(ctx, _params) {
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
          onMouseMove(event, _params) {
            sliceTrack.onMouseMove(event);
          },
          onMouseClick(event, _params) {
            return sliceTrack.onMouseClick(event);
          },
          onMouseDoubleClick(event, _params) {
            return sliceTrack.onMouseDoubleClick(event);
          },
          onMouseOut(_params) {
            sliceTrack.onMouseOut();
          },
          renderTooltip(_params) {
            return sliceTrack.renderTooltip();
          },
          getSnapPoint(targetTime, thresholdPx, timescale, _params) {
            return sliceTrack.getSnapPoint(targetTime, thresholdPx, timescale);
          },
          [Symbol.dispose]() {
            sliceTrack[Symbol.dispose]();
          },
        };
      },
      async resolveEventBounds(eventId) {
        const res = await trace.engine.query(`
          SELECT ts, dur, type
          FROM (${INTERACTIONS_SQL})
          WHERE id = ${eventId}
        `);
        const row = res.maybeFirstRow({ts: LONG, dur: LONG, type: STR});
        if (row === undefined) return undefined;
        return {
          ts: Time.fromRaw(row.ts),
          dur: Duration.fromRaw(row.dur),
          type: row.type,
        };
      },
      async findAdjacentEvent(eventId, direction) {
        const windowFunc = direction === 'next' ? 'LEAD' : 'LAG';
        const res = await trace.engine.query(`
          WITH cte AS (
            SELECT
              id,
              ${windowFunc}(id) OVER (ORDER BY ts, id) AS adjacentId
            FROM (${INTERACTIONS_SQL})
          )
          SELECT adjacentId FROM cte WHERE id = ${eventId}
        `);
        const adjacentId = res.maybeFirstRow({
          adjacentId: NUM_NULL,
        })?.adjacentId;
        return adjacentId ?? undefined;
      },
      detailsPanel(sel) {
        const type =
          'type' in sel && typeof sel.type === 'string' ? sel.type : '';
        return createDetailsPanel(trace, sel.eventId, type);
      },
    }),
  );

  trace.search?.registerNodeSearchProvider({
    name: 'Chrome Critical User Interactions',
    async search(nodes, searchTerm, engine) {
      const matchingNodes = nodes.filter(
        (node) =>
          node.getRendererParams(CRITICAL_USER_INTERACTION_TRACK_RENDERER) !==
          undefined,
      );
      if (matchingNodes.length === 0) return [];

      const searchLiteral = escapeSearchQuery(searchTerm);
      const res = await engine.query(`
        SELECT id, ts
        FROM (${INTERACTIONS_SQL})
        WHERE name GLOB ${searchLiteral}
        ORDER BY ts
      `);
      const matches = [];
      const it = res.iter({id: NUM, ts: LONG});
      for (; it.valid(); it.next()) {
        for (const node of matchingNodes) {
          matches.push({
            eventId: it.id,
            ts: Time.fromRaw(it.ts),
            trackKey: node.key,
          });
        }
      }
      return matches;
    },
  });
}
