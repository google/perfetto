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

import {materializeRows, NUM, STR} from '../../trace_processor/query_result';
import {createPerfettoTable} from '../../trace_processor/sql_utils';
import {createTestEngine} from '../../trace_processor/test_engine';
import {generateSqlWithInternalLayout} from './layout';

describe('generateSqlWithInternalLayout with real engine', () => {
  let engine: Awaited<ReturnType<typeof createTestEngine>>;

  beforeAll(async () => {
    engine = await createTestEngine();
  });

  afterAll(() => {
    engine[Symbol.dispose]();
  });

  test('computes depths for overlapping and non-overlapping slices', async () => {
    await using slices = await createPerfettoTable({
      engine,
      as: [
        {id: 1, name: 'a', ts: 0, dur: 100},
        {id: 2, name: 'b', ts: 20, dur: 50},
        {id: 3, name: 'c', ts: 30, dur: 10},
        {id: 4, name: 'd', ts: 80, dur: 40},
        {id: 5, name: 'e', ts: 120, dur: 20},
      ],
    });

    const sql = generateSqlWithInternalLayout({
      columns: ['id', 'name'],
      source: slices.name,
      ts: 'ts',
      dur: 'dur',
      orderByClause: 'id',
    });

    const res = await engine.query(sql);
    expect(materializeRows(res, {id: NUM, name: STR, depth: NUM})).toEqual([
      {id: 1, name: 'a', depth: 0},
      {id: 2, name: 'b', depth: 1},
      {id: 3, name: 'c', depth: 2},
      // 'b' ended at 70, so 'd' at 80 reuses depth 1 while 'a' still occupies 0.
      {id: 4, name: 'd', depth: 1},
      // Both 'a' (end 100) and 'd' (end 120) have ended, so 'e' gets depth 0.
      {id: 5, name: 'e', depth: 0},
    ]);
  });

  test('supports partitionByClause, whereClause, and orderByClause', async () => {
    await using slices = await createPerfettoTable({
      engine,
      as: [
        {id: 1, grp: 'g1', ts: 0, dur: 100, keep: 1},
        {id: 2, grp: 'g1', ts: 10, dur: 50, keep: 1},
        {id: 3, grp: 'g2', ts: 0, dur: 100, keep: 1},
        {id: 4, grp: 'g2', ts: 10, dur: 50, keep: 0},
      ],
    });

    const sql = generateSqlWithInternalLayout({
      columns: ['id', 'grp'],
      source: slices.name,
      ts: 'ts',
      dur: 'dur',
      partitionByClause: 'grp',
      whereClause: 'keep = 1',
      orderByClause: 'id DESC',
    });

    const res = await engine.query(sql);
    expect(materializeRows(res, {id: NUM, grp: STR, depth: NUM})).toEqual([
      {id: 3, grp: 'g2', depth: 0},
      {id: 2, grp: 'g1', depth: 1},
      {id: 1, grp: 'g1', depth: 0},
    ]);
  });
});
