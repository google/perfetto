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
import {Time} from '../../base/time';
import {renderArguments} from '../../components/details/args';
import {type ArgsDict, parseArgs} from '../../components/sql_utils/args';
import {Timestamp} from '../../components/widgets/timestamp';
import type {TrackEventDetailsPanel} from '../../public/details_panel';
import type {Trace} from '../../public/trace';
import {LONG, NUM, NUM_NULL, STR} from '../../trace_processor/query_result';
import {DetailsShell} from '../../widgets/details_shell';
import {GridLayout, GridLayoutColumn} from '../../widgets/grid_layout';
import {Section} from '../../widgets/section';
import {Tree, TreeNode} from '../../widgets/tree';

interface FtraceEventRow {
  readonly id: number;
  readonly ts: bigint;
  readonly name: string;
  readonly cpu: number;
}

export class FtraceEventDetailsPanel implements TrackEventDetailsPanel {
  private row?: FtraceEventRow;
  private args?: ArgsDict;

  constructor(
    readonly trace: Trace,
    readonly eventId: number,
  ) {}

  async load() {
    await this.loadEvent();
  }

  render() {
    const row = this.row;
    return m(
      DetailsShell,
      {
        title: `Ftrace Event`,
        description: row?.name ?? '',
      },
      m(
        GridLayout,
        m(
          GridLayoutColumn,
          m(
            Section,
            {title: 'Details'},
            row &&
              m(
                Tree,
                m(TreeNode, {
                  left: 'ID',
                  right: row.id,
                }),
                m(TreeNode, {
                  left: 'Name',
                  right: row.name,
                }),
                m(TreeNode, {
                  left: 'Timestamp',
                  right: m(Timestamp, {
                    trace: this.trace,
                    ts: Time.fromRaw(row.ts),
                  }),
                }),
                m(TreeNode, {
                  left: 'CPU',
                  right: row.cpu,
                }),
              ),
          ),
        ),
        m(
          GridLayoutColumn,
          m(
            Section,
            {title: 'Arguments'},
            m(Tree, this.args && renderArguments(this.trace, this.args)),
          ),
        ),
      ),
    );
  }

  private async loadEvent() {
    const res = (
      await this.trace.engine.query(`
      SELECT
        id,
        ts,
        name,
        cpu,
        arg_set_id,
        __intrinsic_arg_set_to_json(arg_set_id) as args
      FROM ftrace_event
      WHERE ftrace_event.id = ${this.eventId}
    `)
    ).maybeFirstRow({
      id: NUM,
      ts: LONG,
      name: STR,
      cpu: NUM,
      arg_set_id: NUM_NULL,
      args: STR,
    });

    if (res !== undefined) {
      this.row = {
        id: res.id,
        ts: res.ts,
        name: res.name,
        cpu: res.cpu,
      };
      if (res.arg_set_id !== null) {
        this.args = parseArgs(res.args);
      }
    }
  }
}
