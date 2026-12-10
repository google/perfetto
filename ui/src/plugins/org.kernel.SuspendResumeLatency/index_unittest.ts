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

import protos from '../../protos';
import type {Trace} from '../../public/trace';
import type {Track} from '../../public/track';
import {TrackNode} from '../../public/workspace';
import {
  createQueryResult,
  type QueryResult,
} from '../../trace_processor/query_result';
import SuspendResumeLatencyPlugin from './index';

const CELL_TYPE = protos.QueryResult.CellsBatch.CellType;

type CellValue = number | string | null;
type Row = Readonly<Record<string, CellValue>>;

function queryResult(
  columnNames: ReadonlyArray<string>,
  rows: ReadonlyArray<Row>,
): QueryResult {
  const values = rows.flatMap((row) =>
    columnNames.map((col) => row[col] ?? null),
  );
  const cells = values.map((v) => {
    if (v === null) return CELL_TYPE.CELL_NULL;
    return typeof v === 'number'
      ? CELL_TYPE.CELL_VARINT
      : CELL_TYPE.CELL_STRING;
  });
  const batch = protos.QueryResult.CellsBatch.create({
    cells,
    varintCells: values.filter((v): v is number => typeof v === 'number'),
    stringCells: values
      .filter((v): v is string => typeof v === 'string')
      .join('\0'),
    isLastBatch: true,
  });
  const result = createQueryResult({query: 'fake'});
  result.appendResultBatch(
    protos.QueryResult.encode(
      protos.QueryResult.create({
        columnNames: [...columnNames],
        batch: [batch],
      }),
    ).finish(),
  );
  return result;
}

function fakeTrace(trackRows: ReadonlyArray<Row>) {
  const tracks = new Map<string, Track>();
  const workspace = new TrackNode();
  const queries: string[] = [];
  const query = async (sql: string) => {
    queries.push(sql);
    if (sql.includes('from machine')) {
      return queryResult(['cnt'], [{cnt: 1}]);
    }
    return queryResult(
      ['trackIds', 'machineId', 'machineName', 'machineLabelIndex', 'maxDepth'],
      trackRows,
    );
  };
  const trace = {
    engine: {query},
    tracks: {
      registerTrack: (track: Track) => tracks.set(track.uri, track),
    },
    plugins: {
      getPlugin: () => ({
        getThreadMap: () => new Map(),
      }),
    },
    defaultWorkspace: workspace,
  } as unknown as Trace;
  return {trace, tracks, workspace, queries};
}

describe('SuspendResumeLatencyPlugin', () => {
  test('joins _slice_track_summary and guards null maxDepth in query', async () => {
    const {trace, tracks, workspace, queries} = fakeTrace([
      {
        trackIds: '7',
        machineId: 0,
        machineName: null,
        machineLabelIndex: null,
        maxDepth: 0,
      },
    ]);

    await new SuspendResumeLatencyPlugin().onTraceLoad(trace);

    const trackQuery = queries.find((q) => q.includes('suspend_resume'));
    expect(trackQuery).toContain('join _slice_track_summary using (id)');
    expect(trackQuery).toContain(
      'ifnull(__max_layout_depth(t.trackCount, t.trackIds), 0) as maxDepth',
    );
    expect(tracks.get('/suspend_resume_latency_0')?.tags?.trackIds).toEqual([
      7,
    ]);
    expect(workspace.children.map((c) => c.name)).toEqual([
      'Suspend/Resume Latency',
    ]);
  });

  test('skips track registration when query returns no rows', async () => {
    const {trace, tracks, workspace} = fakeTrace([]);

    await new SuspendResumeLatencyPlugin().onTraceLoad(trace);

    expect(tracks.size).toBe(0);
    expect(workspace.children).toEqual([]);
  });
});
