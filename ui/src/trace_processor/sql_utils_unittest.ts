// Copyright (C) 2023 The Android Open Source Project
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

import type {Engine} from './engine';
import {
  constraintsToQuerySuffix,
  hasRows,
  rowsToSelectStatement,
  stripTrailingSemicolons,
} from './sql_utils';

// Clean up repeated whitespaces to allow for easier testing.
function normalize(s: string): string {
  return s.replace(/\s+/g, ' ');
}

test('constraintsToQuerySuffix: where', () => {
  expect(
    normalize(
      constraintsToQuerySuffix({
        filters: ['ts > 1000', 'dur != 0'],
      }),
    ),
  ).toEqual('WHERE ts > 1000 and dur != 0');
});

test('constraintsToQuerySuffix: order by', () => {
  expect(
    normalize(
      constraintsToQuerySuffix({
        orderBy: [
          {fieldName: 'name'},
          {fieldName: 'count', direction: 'DESC'},
          undefined,
          'value',
        ],
      }),
    ),
  ).toEqual('ORDER BY name, count DESC, value');
});

test('constraintsToQuerySuffix: limit', () => {
  expect(normalize(constraintsToQuerySuffix({limit: 3}))).toEqual('LIMIT 3');
});

test('constraintsToQuerySuffix: group by', () => {
  expect(
    normalize(
      constraintsToQuerySuffix({
        groupBy: ['foo', undefined, 'bar'],
      }),
    ),
  ).toEqual('GROUP BY foo, bar');
});

test('constraintsToQuerySuffix: all', () => {
  expect(
    normalize(
      constraintsToQuerySuffix({
        filters: ['id != 1'],
        groupBy: ['track_id'],
        orderBy: [{fieldName: 'ts'}],
        limit: 1,
      }),
    ),
  ).toEqual('WHERE id != 1 GROUP BY track_id ORDER BY ts LIMIT 1');
});

test('constraintsToQuerySuffix: all undefined', () => {
  expect(
    normalize(
      constraintsToQuerySuffix({
        filters: [undefined],
        orderBy: [undefined, undefined],
        groupBy: [undefined, undefined],
      }),
    ),
  ).toEqual('');
});

describe('createTableQuery', () => {
  test('single row', () => {
    const query = rowsToSelectStatement([
      {foo: 123, bar: 'bar', baz: 123n, qux: null},
    ]);
    expect(query).toBe(
      "SELECT 123 AS foo, 'bar' AS bar, 123 AS baz, NULL AS qux",
    );
  });

  test('multiple rows', () => {
    const query = rowsToSelectStatement([
      {foo: 123, bar: 'bar', baz: 123n, qux: null},
      {foo: 456, bar: 'baz', baz: 456n, qux: null},
    ]);
    expect(query).toBe(
      "SELECT 123 AS foo, 'bar' AS bar, 123 AS baz, NULL AS qux " +
        "UNION ALL SELECT 456 AS foo, 'baz' AS bar, 456 AS baz, NULL AS qux",
    );
  });

  test('out of order columns', () => {
    const query = rowsToSelectStatement([
      {foo: 123, bar: 'bar', baz: 123n, qux: null},
      {bar: 'baz', baz: 456n, qux: null, foo: 456},
    ]);
    expect(query).toBe(
      "SELECT 123 AS foo, 'bar' AS bar, 123 AS baz, NULL AS qux " +
        "UNION ALL SELECT 456 AS foo, 'baz' AS bar, 456 AS baz, NULL AS qux",
    );
  });

  test('missing columns treated as nulls', () => {
    const query = rowsToSelectStatement([
      {foo: 123, bar: 'bar', baz: 123n, qux: null},
      {bar: 'baz', baz: 456n},
    ]);
    expect(query).toBe(
      "SELECT 123 AS foo, 'bar' AS bar, 123 AS baz, NULL AS qux " +
        "UNION ALL SELECT NULL AS foo, 'baz' AS bar, 456 AS baz, NULL AS qux",
    );
  });

  test('additional columns after first row ignored', () => {
    const query = rowsToSelectStatement([
      {foo: 123, bar: 'bar', baz: 123n, qux: null},
      {notacol: 123},
    ]);
    expect(query).toBe(
      "SELECT 123 AS foo, 'bar' AS bar, 123 AS baz, NULL AS qux " +
        'UNION ALL SELECT NULL AS foo, NULL AS bar, NULL AS baz, NULL AS qux',
    );
  });
});

describe('stripTrailingSemicolons', () => {
  const q = 'select * from slice';

  test('strips trailing semicolons and whitespace', () => {
    expect(stripTrailingSemicolons(q)).toBe(q);
    expect(stripTrailingSemicolons(`${q};`)).toBe(q);
    expect(stripTrailingSemicolons(`${q} ; ;\n`)).toBe(q);
    expect(stripTrailingSemicolons(`${q}\n  `)).toBe(q);
  });

  test('blank statements become empty', () => {
    expect(stripTrailingSemicolons(' ; ; \n')).toBe('');
  });

  test('semicolons in string literals are preserved', () => {
    expect(stripTrailingSemicolons("select ';' as name;")).toBe(
      "select ';' as name",
    );
  });
});

describe('hasRows', () => {
  function makeEngine(rowCount: number) {
    const queries: string[] = [];
    const engine = {
      query: async (sql: string) => {
        queries.push(sql);
        return {numRows: () => rowCount};
      },
    } as unknown as Engine;
    return {engine, queries};
  }

  test('returns true when query yields at least one row', async () => {
    const {engine, queries} = makeEngine(1);
    const exists = await hasRows(
      engine,
      "SELECT 1 FROM counter_track WHERE type = 'power_rails'",
    );
    expect(exists).toBe(true);
    expect(queries).toEqual([
      "SELECT 1 FROM (SELECT 1 FROM counter_track WHERE type = 'power_rails'\n) LIMIT 1",
    ]);
  });

  test('returns false when query yields zero rows', async () => {
    const {engine} = makeEngine(0);
    const exists = await hasRows(
      engine,
      "SELECT 1 FROM track WHERE type = 'cpu_idle_state'",
    );
    expect(exists).toBe(false);
  });

  test('strips trailing semicolons and whitespace before wrapping', async () => {
    const {engine, queries} = makeEngine(1);
    await hasRows(engine, 'SELECT 1 FROM slice ; \n');
    expect(queries).toEqual(['SELECT 1 FROM (SELECT 1 FROM slice\n) LIMIT 1']);
  });

  test('preserves closing paren when query ends with a line comment', async () => {
    const {engine, queries} = makeEngine(1);
    await hasRows(engine, 'SELECT 1 FROM slice -- filter comment');
    expect(queries).toEqual([
      'SELECT 1 FROM (SELECT 1 FROM slice -- filter comment\n) LIMIT 1',
    ]);
  });
});
