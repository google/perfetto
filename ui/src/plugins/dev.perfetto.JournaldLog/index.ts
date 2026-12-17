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

import m from 'mithril';
import {z} from 'zod';
import {Time} from '../../base/time';
import {JOURNALD_FILTER_SCHEMA, JournaldLogPanel} from './logs_panel';
import type {Trace} from '../../public/trace';
import type {PerfettoPlugin} from '../../public/plugin';
import {TRACK_KIND_FACET} from '../../public/track';
import {LONG, NUM} from '../../trace_processor/query_result';
import {
  JOURNALD_LOG_TRACK_RENDERER,
  registerJournaldLogTrackRenderer,
} from './logs_track';
import {TrackNode} from '../../public/workspace';
import {escapeSearchQuery} from '../../trace_processor/query_utils';

const JOURNALD_LOGS_TRACK_KIND = 'JournaldLogTrack';

export const JOURNALD_STATE_SCHEMA = z.object({
  version: z.literal(1), // Version number has to be === 1
  filter: JOURNALD_FILTER_SCHEMA,
});

export default class implements PerfettoPlugin {
  static readonly id = 'dev.perfetto.JournaldLog';
  async onTraceLoad(ctx: Trace): Promise<void> {
    registerJournaldLogTrackRenderer(ctx);

    const storage = ctx.registerStorage({
      id: 'dev.perfetto.JournaldLogFilterState',
      schema: JOURNALD_STATE_SCHEMA,
      defaultValue: {
        version: 1,
        filter: {
          // Show all levels by default (7 = DEBUG, the least severe).
          minimumLevel: 7,
          tags: [],
          isTagRegex: false,
          textEntry: '',
          hideNonMatching: true,
        },
      },
    });

    const result = await ctx.engine.query(`
      INCLUDE PERFETTO MODULE linux.systemd_journald;
      select count(1) as cnt from linux_systemd_journald_logs;
    `);
    const logCount = result.firstRow({cnt: NUM}).cnt;
    if (logCount > 0) {
      const track = new TrackNode({
        name: 'Journald logs',
        renderer: JOURNALD_LOG_TRACK_RENDERER.bind({}),
        facets: [TRACK_KIND_FACET.bind({kinds: [JOURNALD_LOGS_TRACK_KIND]})],
      });
      ctx.defaultWorkspace.addChildInOrder(track);
    }

    const journaldLogsTabUri = 'perfetto.JournaldLog#tab';

    ctx.tabs.registerTab({
      isEphemeral: false,
      uri: journaldLogsTabUri,
      content: {
        render: () =>
          m(JournaldLogPanel, {
            trace: ctx,
            filter: storage.get().filter,
            onFilterChange: (filter) => storage.set({...storage.get(), filter}),
          }),
        getTitle: () => 'Journald Logs',
      },
    });

    if (logCount > 0) {
      ctx.tabs.addDefaultTab(journaldLogsTabUri);
    }

    ctx.commands.registerCommand({
      id: 'dev.perfetto.ShowJournaldLogsTab',
      name: 'Show journald logs tab',
      callback: () => {
        ctx.tabs.showTab(journaldLogsTabUri);
      },
    });

    ctx.search.registerNodeSearchProvider({
      name: 'Journald logs',
      async search(nodes, searchTerm, engine) {
        const journaldNodes = nodes.filter(
          (node) =>
            node.getRendererParams(JOURNALD_LOG_TRACK_RENDERER) !== undefined,
        );
        if (journaldNodes.length === 0) return [];

        const searchLiteral = escapeSearchQuery(searchTerm);
        const res = await engine.query(`
          SELECT id, ts
          FROM linux_systemd_journald_logs
          WHERE msg GLOB ${searchLiteral}
          ORDER BY ts
        `);

        const matches = [];
        const it = res.iter({id: NUM, ts: LONG});
        for (; it.valid(); it.next()) {
          for (const node of journaldNodes) {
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
}
