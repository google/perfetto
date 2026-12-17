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
import {Duration, Time} from '../../base/time';
import {CounterTrack} from '../../components/tracks/counter_track';
import {DurationWidget} from '../../components/widgets/duration';
import {Timestamp} from '../../components/widgets/timestamp';
import type {TrackEventDetailsPanel} from '../../public/details_panel';
import type {TrackEventSelection} from '../../public/selection';
import type {Trace} from '../../public/trace';
import {defineTrackRendererId} from '../../public/track';
import {
  LONG,
  LONG_NULL,
  NUM,
  NUM_NULL,
  STR_NULL,
} from '../../trace_processor/query_result';
import {DetailsShell} from '../../widgets/details_shell';
import {GridLayout} from '../../widgets/grid_layout';
import {Section} from '../../widgets/section';
import {Tree, TreeNode} from '../../widgets/tree';
import {oomScoreChanges} from './aggregators';

export const OOM_SCORE_TRACK_PARAMS_SCHEMA = z.object({
  upid: z.number(),
  label: z.string(),
  processEnd: z.string().optional(),
  description: z.string().optional(),
});

export type OomScoreTrackParams = z.infer<typeof OOM_SCORE_TRACK_PARAMS_SCHEMA>;

export const OOM_SCORE_TRACK_RENDERER = defineTrackRendererId(
  'com.android.ProcessStateOomScoreTrack',
  OOM_SCORE_TRACK_PARAMS_SCHEMA,
);

export function registerOomScoreTrackRenderer(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(OOM_SCORE_TRACK_RENDERER.id) !== undefined
  ) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    CounterTrack.defineComponent<OomScoreTrackParams>({
      id: OOM_SCORE_TRACK_RENDERER.id,
      schema: OOM_SCORE_TRACK_PARAMS_SCHEMA,
      trace,
      description: (params) => params.description,
      sqlSource: (params) => `
        SELECT ts, oom_score AS value
        FROM _android_process_oom_scores
        WHERE upid = ${params.upid}
      `,
      options: (params) => ({
        endTs:
          params.processEnd !== undefined
            ? Time.fromRaw(BigInt(params.processEnd))
            : undefined,
      }),
      onMouseClick: ({x, timescale}, params, trackKey) => {
        const ts = timescale.pxToHpTime(x).toTime('floor');
        if (
          params.processEnd !== undefined &&
          ts >= Time.fromRaw(BigInt(params.processEnd))
        ) {
          return false;
        }
        trace.engine
          .query(
            `
            SELECT id FROM (${oomScoreChanges([params.upid])})
            WHERE ts <= ${ts}
            ORDER BY ts DESC
            LIMIT 1
          `,
          )
          .then((result) => {
            const it = result.iter({id: NUM});
            if (it.valid()) trace.selection.selectTrackEvent(trackKey, it.id);
          });
        return true;
      },
      async resolveEventBounds(eventId, params) {
        const res = await trace.engine.query(`
          SELECT ts, dur FROM (${oomScoreChanges([params.upid])}) WHERE id = ${eventId}
        `);
        const row = res.maybeFirstRow({ts: LONG, dur: LONG});
        if (row === undefined) return undefined;
        return {
          ts: Time.fromRaw(row.ts),
          dur: Duration.fromRaw(row.dur),
        };
      },
    }),
  );

  trace.selection.registerTrackEventDetailsPanel({
    id: 'com.android.ProcessState.OomScoreDetails',
    name: 'OOM Score',
    priority: 10,
    create(_sel, node) {
      const params = node.getRendererParams(OOM_SCORE_TRACK_RENDERER);
      if (params === undefined) return undefined;
      return new OomScoreDetailsPanel(trace, params.upid, params.label);
    },
  });
}

interface ScoreChange {
  readonly score: number;
  readonly prevScore: number | null;
  readonly prevDur: bigint | null;
  readonly reason: string | null;
}

class OomScoreDetailsPanel implements TrackEventDetailsPanel {
  private sel?: TrackEventSelection;
  private change?: ScoreChange;

  constructor(
    private readonly trace: Trace,
    private readonly upid: number,
    private readonly label: string,
  ) {}

  async load(sel: TrackEventSelection) {
    const result = await this.trace.engine.query(`
      SELECT
        oom_score AS score,
        prev_score AS prevScore,
        prev_dur AS prevDur,
        reason
      FROM (${oomScoreChanges([this.upid])})
      WHERE id = ${sel.eventId}
    `);
    this.change = result.firstRow({
      score: NUM,
      prevScore: NUM_NULL,
      prevDur: LONG_NULL,
      reason: STR_NULL,
    });
    this.sel = sel;
  }

  render() {
    const {trace, sel, change} = this;
    if (sel === undefined || change === undefined) {
      return m(DetailsShell, {title: 'OOM score', description: 'Loading...'});
    }
    const {score, prevScore, prevDur, reason} = change;
    return m(
      DetailsShell,
      {title: 'OOM score', description: this.label},
      m(
        GridLayout,
        m(
          Section,
          {title: 'Details'},
          m(Tree, [
            m(TreeNode, {
              left: 'Start time',
              right: m(Timestamp, {trace, ts: sel.ts}),
            }),
            m(TreeNode, {
              left: 'Duration',
              right: m(DurationWidget, {trace, dur: sel.dur ?? Duration.ZERO}),
            }),
            m(TreeNode, {left: 'Score', right: score}),
            m(TreeNode, {
              left: 'Previous score',
              right:
                prevScore === null || prevDur === null
                  ? 'NULL'
                  : [
                      `${prevScore} (for `,
                      m(DurationWidget, {
                        trace,
                        dur: Duration.fromRaw(prevDur),
                      }),
                      ')',
                    ],
            }),
            m(TreeNode, {left: 'OomAdjuster reason', right: reason ?? 'NULL'}),
          ]),
        ),
      ),
    );
  }
}
