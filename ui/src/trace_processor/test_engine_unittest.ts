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

import {LONG, materializeRows, NUM, STR} from './query_result';
import {createPerfettoTable} from './sql_utils';
import {createTestEngine, loadTestTrace} from './test_engine';

describe('test_engine', () => {
  test('createTestEngine runs real SQL queries', async () => {
    using engine = await createTestEngine();
    await using items = await createPerfettoTable({
      engine,
      as: [
        {id: 1, type: 'foo', val: 10},
        {id: 2, type: 'bar', val: 25},
        {id: 3, type: 'bar', val: 5},
      ],
    });
    const result = await engine.query(`
        SELECT 
          type,
          SUM(val) AS val
        FROM ${items.name}
        GROUP BY type
        ORDER BY val DESC
      `);
    expect(materializeRows(result, {type: STR, val: NUM})).toEqual([
      {type: 'bar', val: 30},
      {type: 'foo', val: 10},
    ]);
  });

  test('loadTestTrace loads a trace file and exposes trace tables', async () => {
    using engine = await loadTestTrace('test/data/counter_precision.pftrace');
    const bounds = await engine.query(
      'SELECT start_ts, end_ts FROM trace_bounds',
    );
    const row = bounds.firstRow({start_ts: LONG, end_ts: LONG});
    expect(row.end_ts).toBeGreaterThanOrEqual(row.start_ts);
  });

  test('concurrent createTestEngine calls preserve globalThis.window', async () => {
    const origWindow = globalThis.window;
    expect(origWindow).toBeDefined();
    const [e1, e2] = await Promise.all([
      createTestEngine(),
      createTestEngine(),
    ]);
    using _e1 = e1;
    using _e2 = e2;
    expect(globalThis.window).toBe(origWindow);
  });
});
