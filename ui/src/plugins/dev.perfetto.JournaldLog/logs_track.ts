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
import {makeColorScheme} from '../../components/colorizer';
import {HSLColor} from '../../base/color';
import type {TrackEventDetailsPanel} from '../../public/details_panel';
import type {Trace} from '../../public/trace';
import {defineTrackRendererId} from '../../public/track';
import {Time} from '../../base/time';
import {
  LONG,
  NUM,
  NUM_NULL,
  STR_NULL,
} from '../../trace_processor/query_result';
import {SliceTrack} from '../../components/tracks/slice_track';
import {SourceDataset} from '../../trace_processor/dataset';
import {DetailsShell} from '../../widgets/details_shell';
import {GridLayout, GridLayoutColumn} from '../../widgets/grid_layout';
import {Section} from '../../widgets/section';
import {Tree, TreeNode} from '../../widgets/tree';
import {Timestamp} from '../../components/widgets/timestamp';

export const JOURNALD_LOG_TRACK_PARAMS_SCHEMA = z.object({});

export type JournaldLogTrackParams = z.infer<
  typeof JOURNALD_LOG_TRACK_PARAMS_SCHEMA
>;

export const JOURNALD_LOG_TRACK_RENDERER = defineTrackRendererId(
  'dev.perfetto.JournaldLogTrack',
  JOURNALD_LOG_TRACK_PARAMS_SCHEMA,
);

// Journald priority: 0=EMERG … 7=DEBUG (lower number = increased severity).
const DEPTH_TO_COLOR = [
  makeColorScheme(new HSLColor({h: 268, s: 100, l: 65})), // 0 EMERG - magenta
  makeColorScheme(new HSLColor({h: 8, s: 89, l: 56})), // 1 ALERT
  makeColorScheme(new HSLColor({h: 22, s: 88, l: 54})), // 2 CRIT
  makeColorScheme(new HSLColor({h: 0, s: 86, l: 60})), // 3 ERROR - red
  makeColorScheme(new HSLColor({h: 38, s: 100, l: 58})), // 4 WARNING - amber
  makeColorScheme(new HSLColor({h: 95, s: 52, l: 45})), // 5 NOTICE - green
  makeColorScheme(new HSLColor({h: 217, s: 100, l: 60})), // 6 INFO - blue
  makeColorScheme(new HSLColor({h: 0, s: 0, l: 60})), // 7 DEBUG - grey
];

const EVT_PX = 6;

const LOGS_SQL = `
  select
    id,
    ts,
    prio,
    utid,
    tag,
    msg,
    CASE
      WHEN prio >= 0 AND prio <= 7 THEN prio
      ELSE 7
    END as depth
  from linux_systemd_journald_logs
  order by ts
  -- linux_systemd_journald_logs aren't guaranteed to be ordered by ts, but this is a
  -- requirement for SliceTrack's mipmap operator to work
  -- correctly, so we must explicitly sort them above.
`;

const LOGS_SCHEMA = {
  id: NUM,
  ts: LONG,
  prio: NUM,
  utid: NUM_NULL,
  depth: NUM,
  tag: STR_NULL,
  msg: STR_NULL,
};

interface JournaldLogRow {
  readonly id: number;
  readonly ts: bigint;
  readonly prio: number;
  readonly utid: number | null;
  readonly tag: string | null;
  readonly msg: string | null;
}

function renderJournaldLogDetails(
  trace: Trace,
  row: JournaldLogRow,
): m.Children {
  return m(
    DetailsShell,
    {title: 'Journald Log'},
    m(
      GridLayout,
      m(
        GridLayoutColumn,
        m(
          Section,
          {title: 'Details'},
          m(
            Tree,
            m(TreeNode, {left: 'ID', right: row.id}),
            m(TreeNode, {
              left: 'Timestamp',
              right: m(Timestamp, {trace, ts: Time.fromRaw(row.ts)}),
            }),
            m(TreeNode, {left: 'Priority', right: row.prio}),
            m(TreeNode, {left: 'Tag', right: row.tag}),
            m(TreeNode, {left: 'Utid', right: row.utid}),
            m(TreeNode, {left: 'Message', right: row.msg}),
          ),
        ),
      ),
    ),
  );
}

class JournaldLogDetailsPanel implements TrackEventDetailsPanel {
  private row?: JournaldLogRow;

  constructor(
    private readonly trace: Trace,
    private readonly eventId: number,
  ) {}

  async load() {
    const res = await this.trace.engine.query(`
      SELECT id, ts, prio, utid, tag, msg
      FROM linux_systemd_journald_logs
      WHERE id = ${this.eventId}
    `);
    this.row = res.maybeFirstRow({
      id: NUM,
      ts: LONG,
      prio: NUM,
      utid: NUM_NULL,
      tag: STR_NULL,
      msg: STR_NULL,
    });
  }

  render() {
    if (this.row === undefined) {
      return m(DetailsShell, {title: 'Journald Log'});
    }
    return renderJournaldLogDetails(this.trace, this.row);
  }
}

export function registerJournaldLogTrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(JOURNALD_LOG_TRACK_RENDERER.id) !== undefined
  ) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    SliceTrack.defineComponent({
      id: JOURNALD_LOG_TRACK_RENDERER.id,
      schema: JOURNALD_LOG_TRACK_PARAMS_SCHEMA,
      trace,
      rootTableName: 'linux_systemd_journald_logs',
      initialMaxDepth: 7,
      dataset: () =>
        new SourceDataset({
          src: LOGS_SQL,
          schema: LOGS_SCHEMA,
        }),
      colorizer: (row) => DEPTH_TO_COLOR[row.depth]!,
      tooltip: (slice) => [m('', m('b', slice.row.tag)), m('', slice.row.msg)],
      instantStyle: {
        width: EVT_PX,
        render: (ctx, r) => ctx.fillRect(r.x, r.y, r.width, r.height),
      },
      sliceLayout: {padding: 2, sliceHeight: 7},
    }),
  );

  trace.selection.registerTrackEventDetailsPanel({
    id: 'dev.perfetto.JournaldLogDetails',
    name: 'Journald Log',
    priority: 10,
    create(sel, node) {
      if (node.getRendererParams(JOURNALD_LOG_TRACK_RENDERER) === undefined) {
        return undefined;
      }
      return new JournaldLogDetailsPanel(trace, sel.eventId);
    },
  });
}
