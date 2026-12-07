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
import type {time} from '../../base/time';
import {DataGrid} from '../../components/widgets/datagrid/datagrid';
import type {ColumnSchema} from '../../components/widgets/datagrid/datagrid_schema';
import {SQLDataSource} from '../../components/widgets/datagrid/sql_data_source';
import {asUpid} from '../../components/sql_utils/core_types';
import {
  getProcessInfo,
  getProcessName,
} from '../../components/sql_utils/process';
import {Timestamp} from '../../components/widgets/timestamp';
import type {TrackEventDetailsPanel} from '../../public/details_panel';
import type {Trace} from '../../public/trace';
import type {Engine} from '../../trace_processor/engine';
import {NUM_NULL, type SpecType} from '../../trace_processor/query_result';
import {DetailsShell} from '../../widgets/details_shell';
import {Spinner} from '../../widgets/spinner';

interface SmapsColumnDef {
  readonly name: string;
  readonly title: string;
}

const COLUMNS: ReadonlyArray<SmapsColumnDef> = [
  {name: 'path', title: 'Path'},
  {name: 'aggregate_count', title: 'Count'},
  {name: 'size_kb', title: 'Size (KB)'},
  {name: 'rss_kb', title: 'RSS (KB)'},
  {name: 'pss_kb', title: 'PSS (KB)'},
  {name: 'pss_dirty_kb', title: 'PSS dirty (KB)'},
  {name: 'shared_clean_kb', title: 'Shared clean (KB)'},
  {name: 'shared_dirty_kb', title: 'Shared dirty (KB)'},
  {name: 'private_clean_kb', title: 'Private clean (KB)'},
  {name: 'private_dirty_kb', title: 'Private dirty (KB)'},
  {name: 'anonymous_kb', title: 'Anonymous (KB)'},
  {name: 'swap_kb', title: 'Swap (KB)'},
  {name: 'swap_pss_kb', title: 'Swap PSS (KB)'},
  {name: 'locked_kb', title: 'Locked (KB)'},
];

function buildGridSchema(columns: ReadonlyArray<SmapsColumnDef>): ColumnSchema {
  const schema: ColumnSchema = {};
  for (const col of columns) {
    schema[col.name] = {
      title: col.title,
      columnType: col.name === 'path' ? 'text' : 'quantitative',
    };
  }
  return schema;
}

// Computes the columns recorded for a single snapshot. Nullable metric columns
// are included whenever at least one row is non-NULL (MAX returns NULL iff
// every row is NULL). The aggregate count is only included if any row has
// aggregate_count != 1.
async function loadSnapshotColumns(
  engine: Engine,
  upid: number,
  ts: time,
): Promise<ReadonlyArray<SmapsColumnDef>> {
  const numeric = COLUMNS.filter((c) => c.name !== 'path');
  const result = await engine.query(`
    SELECT ${numeric.map((c) => `MAX(${c.name}) AS ${c.name}`).join(', ')}
    FROM process_memory_mappings
    WHERE upid = ${upid} AND ts = ${ts}
  `);
  const spec: SpecType = {};
  for (const c of numeric) {
    spec[c.name] = NUM_NULL;
  }
  const agg = result.firstRow(spec);

  return COLUMNS.filter((col) => {
    if (col.name === 'path') return true;
    const max = agg[col.name];
    return col.name === 'aggregate_count'
      ? Number(max ?? 0) !== 1
      : max !== null;
  });
}

export class SmapsDetailsPanel implements TrackEventDetailsPanel {
  private processName?: string;
  private schema?: ColumnSchema;
  private dataSource?: SQLDataSource;

  constructor(
    private readonly trace: Trace,
    private readonly upid: number,
    private readonly ts: time,
  ) {}

  async load(): Promise<void> {
    const [info, columns] = await Promise.all([
      getProcessInfo(this.trace.engine, asUpid(this.upid)),
      loadSnapshotColumns(this.trace.engine, this.upid, this.ts),
    ]);
    this.processName = getProcessName(info) ?? `upid: ${this.upid}`;
    this.schema = buildGridSchema(columns);
    // Instead of showing an is_deleted column, use it to reconstruct the
    // original VMA name as reported by the kernel (i.e. suffix it with
    // " (deleted)").
    const selectCols = columns
      .map((c) =>
        c.name === 'path'
          ? `iif(is_deleted, path || ' (deleted)', path) AS path`
          : c.name,
      )
      .join(', ');
    this.dataSource = new SQLDataSource({
      engine: this.trace.engine,
      tableOrSubquery: `
        SELECT ${selectCols}
        FROM process_memory_mappings
        WHERE upid = ${this.upid} AND ts = ${this.ts}
      `,
    });
  }

  render(): m.Children {
    return m(
      DetailsShell,
      {
        title: this.processName ?? 'process',
        description: m('span', [
          'Memory mapping snapshot at ',
          m(Timestamp, {trace: this.trace, ts: this.ts}),
        ]),
        fillHeight: true,
      },
      this.renderContent(),
    );
  }

  private renderContent(): m.Children {
    if (this.schema === undefined || this.dataSource === undefined) {
      return m(Spinner);
    }
    return m(DataGrid, {
      fillHeight: true,
      schema: this.schema,
      data: this.dataSource,
      showExportButton: true,
    });
  }
}
