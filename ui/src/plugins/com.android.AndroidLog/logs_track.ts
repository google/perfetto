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

import m from 'mithril';
import {z} from 'zod';
import {LONG, NUM, STR_NULL} from '../../trace_processor/query_result';
import type {Trace} from '../../public/trace';
import {
  defineTrackComponent,
  defineTrackRendererId,
  type TrackComponentInstance,
} from '../../public/track';
import {SliceTrack} from '../../components/tracks/slice_track';
import {SourceDataset} from '../../trace_processor/dataset';
import {makeColorScheme} from '../../components/colorizer';
import {HSLColor} from '../../base/color';
import {Section} from '../../widgets/section';
import {Tree, TreeNode} from '../../widgets/tree';
import {Timestamp} from '../../components/widgets/timestamp';
import {Duration, Time} from '../../base/time';
import {DetailsShell} from '../../widgets/details_shell';
import {GridLayout, GridLayoutColumn} from '../../widgets/grid_layout';
import {Spinner} from '../../widgets/spinner';
import type {ColorScheme} from '../../base/color_scheme';
import {Anchor} from '../../widgets/anchor';
import {Icons} from '../../base/semantic_icons';
import {escapeSearchQuery} from '../../trace_processor/query_utils';

export const ANDROID_LOG_TRACK_PARAMS_SCHEMA = z.object({
  utid: z.number().optional(),
  utids: z.array(z.number()).readonly().optional(),
  isMachineTrack: z.boolean().optional(),
});

export type AndroidLogTrackParams = z.infer<
  typeof ANDROID_LOG_TRACK_PARAMS_SCHEMA
>;

export const ANDROID_LOG_TRACK_RENDERER = defineTrackRendererId(
  'com.android.AndroidLogTrack',
  ANDROID_LOG_TRACK_PARAMS_SCHEMA,
);

const PRIO_TO_COLOR: Record<number, ColorScheme> = {
  2: makeColorScheme(new HSLColor({h: 0, s: 0, l: 60})), // V - grey
  3: makeColorScheme(new HSLColor({h: 217, s: 100, l: 60})), // D - blue
  4: makeColorScheme(new HSLColor({h: 120, s: 62, l: 55})), // I - green
  5: makeColorScheme(new HSLColor({h: 38, s: 100, l: 58})), // W - amber
  6: makeColorScheme(new HSLColor({h: 0, s: 86, l: 60})), // E - red
  7: makeColorScheme(new HSLColor({h: 268, s: 100, l: 65})), // F - magenta
};
const DEFAULT_PRIO_COLOR = makeColorScheme(new HSLColor({h: 0, s: 0, l: 60}));

const EVT_PX = 6; // Width of an event tick in pixels.

const LOGS_SQL = `
  select
    id,
    ts,
    prio,
    utid,
    tag,
    msg,
    CASE
      WHEN prio <= 3 THEN 0
      WHEN prio = 4 THEN 1
      WHEN prio = 5 THEN 2
      WHEN prio = 6 THEN 3
      WHEN prio = 7 THEN 4
      ELSE -1
    END as depth
  from android_logs
  order by ts
`;

const LOGS_SCHEMA = {
  id: NUM,
  ts: LONG,
  prio: NUM,
  utid: NUM,
  depth: NUM,
  tag: STR_NULL,
  msg: STR_NULL,
};

const PRIO_LABELS: Record<number, string> = {
  2: 'Verbose',
  3: 'Debug',
  4: 'Info',
  5: 'Warn',
  6: 'Error',
  7: 'Fatal',
};

function makeDetailsPanel(trace: Trace, eventId: number) {
  let loaded = false;
  let ts: bigint | undefined;
  let prio: number | undefined;
  let tag: string | null | undefined;
  let msg: string | null | undefined;
  let threadInfo: string | undefined;

  trace.engine
    .query(
      `
      select
        al.ts,
        al.prio,
        al.tag,
        al.msg,
        al.utid,
        t.tid,
        t.name as thread_name
      from android_logs al
      left join thread t on al.utid = t.utid
      where al.id = ${eventId}
    `,
    )
    .then((result) => {
      const r = result.maybeFirstRow({
        ts: LONG,
        prio: NUM,
        tag: STR_NULL,
        msg: STR_NULL,
        utid: NUM,
        tid: NUM,
        thread_name: STR_NULL,
      });
      if (r !== undefined) {
        ts = r.ts;
        prio = r.prio;
        tag = r.tag;
        msg = r.msg;
        threadInfo = r.thread_name
          ? `${r.thread_name} [${r.tid}]`
          : `${r.tid}`;
      }
      loaded = true;
    });

  return {
    render() {
      const prioLabel =
        prio !== undefined ? (PRIO_LABELS[prio] ?? `${prio}`) : undefined;
      return m(
        DetailsShell,
        {title: `Android Log`},
        m(
          GridLayout,
          m(
            GridLayoutColumn,
            m(
              Section,
              {title: 'Details'},
              m(
                Tree,
                m(TreeNode, {left: 'ID', right: eventId}),
                m(TreeNode, {
                  left: 'Timestamp',
                  right:
                    ts !== undefined
                      ? m(Timestamp, {trace, ts: Time.fromRaw(ts)})
                      : m(Spinner),
                }),
                m(TreeNode, {
                  left: 'Priority',
                  right: prioLabel ?? (loaded ? '' : m(Spinner)),
                }),
                m(TreeNode, {
                  left: 'Tag',
                  right: loaded ? tag : m(Spinner),
                }),
                m(TreeNode, {
                  left: 'Thread',
                  right: threadInfo ?? (loaded ? '' : m(Spinner)),
                }),
                m(TreeNode, {
                  left: 'Message',
                  right: loaded ? msg : m(Spinner),
                }),
              ),
            ),
          ),
        ),
      );
    },
  };
}

function buildDataset(params?: AndroidLogTrackParams) {
  if (params?.utid !== undefined) {
    return new SourceDataset({
      src: LOGS_SQL,
      schema: LOGS_SCHEMA,
      filter: {col: 'utid', eq: params.utid},
    });
  }
  if (params?.utids !== undefined) {
    return new SourceDataset({
      src: LOGS_SQL,
      schema: LOGS_SCHEMA,
      filter: {col: 'utid', in: [...params.utids]},
    });
  }
  return new SourceDataset({src: LOGS_SQL, schema: LOGS_SCHEMA});
}

export function registerAndroidLogTrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(ANDROID_LOG_TRACK_RENDERER.id) !== undefined
  ) {
    return;
  }

  const machineDescription = () =>
    m('', [
      'Android log (logcat) messages.',
      m('br'),
      m(
        Anchor,
        {
          href: 'https://perfetto.dev/docs/data-sources/android-log',
          target: '_blank',
          icon: Icons.ExternalLink,
        },
        'Documentation',
      ),
    ]);

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<AndroidLogTrackParams>({
      id: ANDROID_LOG_TRACK_RENDERER.id,
      schema: ANDROID_LOG_TRACK_PARAMS_SCHEMA,
      rootTableName: (params) =>
        params.utid !== undefined ? 'android_logs' : undefined,
      description: (params) =>
        params.isMachineTrack ? machineDescription() : undefined,
      createInstance: ({
        trackKey,
      }): TrackComponentInstance<AndroidLogTrackParams> => {
        let currentParams: AndroidLogTrackParams | undefined;

        const sliceTrack = SliceTrack.create({
          trace,
          uri: trackKey,
          dataset: () => buildDataset(currentParams),
          initialMaxDepth: 4,
          colorizer: (row) => PRIO_TO_COLOR[row.prio] ?? DEFAULT_PRIO_COLOR,
          tooltip: (slice) => [
            m('', m('b', slice.row.tag)),
            m('', slice.row.msg),
          ],
          // All log events are instant events, render them as a little box
          // rather than the default chevron.
          instantStyle: {
            width: EVT_PX,
            render: (ctx, r) => ctx.fillRect(r.x, r.y, r.width, r.height),
          },
          // Make rows a little more compact.
          sliceLayout: {
            padding: 2,
            sliceHeight: 7,
          },
          detailsPanel: (row) => makeDetailsPanel(trace, row.id),
        });

        return {
          render(ctx, params) {
            currentParams = params;
            return sliceTrack.render(ctx);
          },
          getHeight: () => sliceTrack.getHeight(),
          getSliceVerticalBounds: (depth) =>
            sliceTrack.getSliceVerticalBounds(depth),
          getTrackShellButtons: () => sliceTrack.getTrackShellButtons(),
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
          [Symbol.dispose]: () => sliceTrack[Symbol.dispose](),
        };
      },
      async resolveEventBounds(eventId) {
        const res = await trace.engine.query(`
          SELECT ts FROM android_logs WHERE id = ${eventId}
        `);
        const row = res.maybeFirstRow({ts: LONG});
        if (row === undefined) return undefined;
        return {
          ts: Time.fromRaw(row.ts),
          dur: Duration.ZERO,
        };
      },
      detailsPanel(sel) {
        return makeDetailsPanel(trace, sel.eventId);
      },
    }),
  );

  trace.search?.registerNodeSearchProvider({
    name: 'Android logs',
    async search(nodes, searchTerm, engine) {
      const trackKeyByUtid = new Map<number, string>();
      for (const node of nodes) {
        const params = node.getRendererParams(ANDROID_LOG_TRACK_RENDERER);
        if (params?.utid !== undefined) {
          trackKeyByUtid.set(params.utid, node.key);
        }
      }
      if (trackKeyByUtid.size === 0) return [];

      const utidList = Array.from(trackKeyByUtid.keys()).join(',');
      const res = await engine.query(`
        SELECT id, ts, utid
        FROM android_logs
        WHERE utid IN (${utidList})
          AND msg GLOB ${escapeSearchQuery(searchTerm)}
        ORDER BY ts
      `);

      const matches = [];
      const it = res.iter({id: NUM, ts: LONG, utid: NUM});
      for (; it.valid(); it.next()) {
        const trackKey = trackKeyByUtid.get(it.utid);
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
