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

import {
  BLOB,
  LONG,
  materializeRows,
  NUM,
  NUM_NULL,
  STR,
  STR_NULL,
  UNKNOWN,
} from './query_result';
import {
  constraintsToQuerySuffix,
  createIndex,
  createPerfettoIndex,
  createPerfettoTable,
  createPerfettoView,
  createTable,
  createView,
  createVirtualTable,
  fromNumNull,
  rowsToSelectStatement,
  sqlValueToReadableString,
  sqlValueToSqliteString,
  stripTrailingSemicolons,
} from './sql_utils';
import {createTestEngine} from './test_engine';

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

describe('fromNumNull', () => {
  test('converts null to undefined and preserves numbers', () => {
    expect(fromNumNull(null)).toBeUndefined();
    expect(fromNumNull(0)).toBe(0);
    expect(fromNumNull(42)).toBe(42);
  });
});

describe('sqlValueToReadableString', () => {
  test('formats primitives, null, undefined, and blobs', () => {
    expect(sqlValueToReadableString(undefined)).toBeUndefined();
    expect(sqlValueToReadableString(null)).toBe('NULL');
    expect(sqlValueToReadableString(123)).toBe('123');
    expect(sqlValueToReadableString(123n)).toBe('123');
    expect(sqlValueToReadableString('hello')).toBe('hello');
    expect(sqlValueToReadableString(new Uint8Array([1, 2, 3]))).toBe(
      '<blob length=3>',
    );
  });
});

describe('sqlValueToSqliteString', () => {
  test('formats scalars and arrays and escapes quotes', () => {
    expect(sqlValueToSqliteString(null)).toBe('NULL');
    expect(sqlValueToSqliteString(42)).toBe('42');
    expect(sqlValueToSqliteString(99n)).toBe('99');
    expect(sqlValueToSqliteString("it's")).toBe("'it''s'");
    expect(sqlValueToSqliteString([1, 'a', null])).toBe("1, 'a', NULL");
  });

  test('throws on Uint8Array blobs', () => {
    expect(() => sqlValueToSqliteString(new Uint8Array([1]))).toThrow();
  });
});

describe('SQL entity helpers with real engine', () => {
  test('createPerfettoTable from rows materializes data and drops on dispose', async () => {
    using engine = await createTestEngine();
    let tableName: string;
    {
      await using tbl = await createPerfettoTable({
        engine,
        as: [
          {id: 1, label: 'alpha', score: 10},
          {id: 2, label: 'beta', score: 25},
        ],
      });
      tableName = tbl.name;
      const res = await engine.query(
        `SELECT COUNT(*) AS cnt, SUM(score) AS total FROM ${tbl.name}`,
      );
      const row = res.firstRow({cnt: NUM, total: NUM});
      expect(row.cnt).toBe(2);
      expect(row.total).toBe(35);
    }
    const afterDispose = await engine.tryQuery(`SELECT * FROM ${tableName}`);
    expect(afterDispose.ok).toBe(false);
  });

  test('createPerfettoTable from SQL string with explicit name', async () => {
    using engine = await createTestEngine();
    await using tbl = await createPerfettoTable({
      engine,
      name: 'custom_perfetto_tbl',
      as: "SELECT 1 AS id, 'hello' AS name",
    });
    expect(tbl.name).toBe('custom_perfetto_tbl');
    const res = await engine.query('SELECT id, name FROM custom_perfetto_tbl');
    const row = res.firstRow({id: NUM, name: STR});
    expect(row.id).toBe(1);
    expect(row.name).toBe('hello');
  });

  test('createTable creates a SQLite table and drops on dispose', async () => {
    using engine = await createTestEngine();
    let tableName: string;
    {
      await using tbl = await createTable({
        engine,
        as: 'SELECT 7 AS x',
      });
      tableName = tbl.name;
      const res = await engine.query(`SELECT x FROM ${tbl.name}`);
      expect(res.firstRow({x: NUM}).x).toBe(7);
    }
    const afterDispose = await engine.tryQuery(`SELECT * FROM ${tableName}`);
    expect(afterDispose.ok).toBe(false);
  });

  test('createPerfettoView and createView query and drop on dispose', async () => {
    using engine = await createTestEngine();
    let perfettoViewName: string;
    let sqlViewName: string;
    {
      await using pv = await createPerfettoView({
        engine,
        as: 'SELECT 10 AS v UNION ALL SELECT 20 AS v',
      });
      await using sv = await createView({
        engine,
        as: `SELECT SUM(v) AS total FROM ${pv.name}`,
      });
      perfettoViewName = pv.name;
      sqlViewName = sv.name;
      const res = await engine.query(`SELECT total FROM ${sv.name}`);
      expect(res.firstRow({total: NUM}).total).toBe(30);
    }
    expect((await engine.tryQuery(`SELECT * FROM ${sqlViewName}`)).ok).toBe(
      false,
    );
    expect(
      (await engine.tryQuery(`SELECT * FROM ${perfettoViewName}`)).ok,
    ).toBe(false);
  });

  test('createPerfettoIndex and createIndex create and drop on dispose', async () => {
    using engine = await createTestEngine();
    await using pt = await createPerfettoTable({
      engine,
      as: [
        {id: 1, k: 'a'},
        {id: 2, k: 'b'},
      ],
    });
    await using st = await createTable({
      engine,
      as: "SELECT 1 AS id, 'a' AS k UNION ALL SELECT 2 AS id, 'b' AS k",
    });
    {
      await using pi = await createPerfettoIndex({
        engine,
        on: `${pt.name}(k)`,
      });
      await using si = await createIndex({
        engine,
        on: `${st.name}(k)`,
      });
      expect(pi.name).toBeTruthy();
      expect(si.name).toBeTruthy();
      const res = await engine.query(`SELECT id FROM ${pt.name} WHERE k = 'b'`);
      expect(res.firstRow({id: NUM}).id).toBe(2);
    }
  });

  test('createVirtualTable creates a span_join table and drops on dispose', async () => {
    using engine = await createTestEngine();
    await using left = await createPerfettoTable({
      engine,
      as: [
        {ts: 0, dur: 100, lval: 'a'},
        {ts: 100, dur: 100, lval: 'b'},
      ],
    });
    await using right = await createPerfettoTable({
      engine,
      as: [{ts: 50, dur: 100, rval: 42}],
    });
    let vtabName: string;
    {
      await using joined = await createVirtualTable({
        engine,
        name: 'custom_span_join_vtab',
        using: `span_join(${left.name}, ${right.name})`,
      });
      vtabName = joined.name;
      expect(vtabName).toBe('custom_span_join_vtab');
      const res = await engine.query(
        `SELECT ts, dur, lval, rval FROM ${joined.name} ORDER BY ts`,
      );
      expect(
        materializeRows(res, {ts: NUM, dur: NUM, lval: STR, rval: NUM}),
      ).toEqual([
        {ts: 50, dur: 50, lval: 'a', rval: 42},
        {ts: 100, dur: 50, lval: 'b', rval: 42},
      ]);
    }
    const afterDispose = await engine.tryQuery(`SELECT * FROM ${vtabName}`);
    expect(afterDispose.ok).toBe(false);
  });

  test('createIndex drops SQLite index from sqlite_master on dispose', async () => {
    using engine = await createTestEngine();
    await using tbl = await createTable({
      engine,
      as: "SELECT 1 AS id, 'a' AS k UNION ALL SELECT 2 AS id, 'b' AS k",
    });
    const idxName = 'custom_sqlite_idx';
    {
      await using idx = await createIndex({
        engine,
        name: idxName,
        on: `${tbl.name}(k)`,
      });
      expect(idx.name).toBe(idxName);
      const before = await engine.query(
        `SELECT COUNT(*) AS cnt FROM sqlite_master WHERE type = 'index' AND name = '${idxName}'`,
      );
      expect(before.firstRow({cnt: NUM}).cnt).toBe(1);
    }
    const after = await engine.query(
      `SELECT COUNT(*) AS cnt FROM sqlite_master WHERE type = 'index' AND name = '${idxName}'`,
    );
    expect(after.firstRow({cnt: NUM}).cnt).toBe(0);
  });
});

describe('SQL query helpers with real engine', () => {
  let engine: Awaited<ReturnType<typeof createTestEngine>>;

  beforeAll(async () => {
    engine = await createTestEngine();
  });

  afterAll(() => {
    engine[Symbol.dispose]();
  });

  test('constraintsToQuerySuffix executes joins, filters, groupBy, orderBy, and limit', async () => {
    await using items = await createPerfettoTable({
      engine,
      as: [
        {id: 1, cat_id: 10, val: 5},
        {id: 2, cat_id: 10, val: 15},
        {id: 3, cat_id: 20, val: 100},
        {id: 4, cat_id: 20, val: 20},
        {id: 5, cat_id: 30, val: 1},
      ],
    });
    await using cats = await createPerfettoTable({
      engine,
      as: [
        {cat_id: 10, label: 'alpha'},
        {cat_id: 20, label: 'beta'},
        {cat_id: 30, label: 'gamma'},
      ],
    });

    const suffix = constraintsToQuerySuffix({
      joins: [`JOIN ${cats.name} c ON i.cat_id = c.cat_id`, undefined],
      filters: ['i.val >= 5', undefined, 'c.label IS NOT NULL'],
      groupBy: ['c.label', undefined],
      orderBy: [{fieldName: 'total', direction: 'DESC'}, undefined, 'c.label'],
      limit: 1,
    });

    const res = await engine.query(
      `SELECT c.label AS label, SUM(i.val) AS total FROM ${items.name} i ${suffix}`,
    );
    expect(materializeRows(res, {label: STR, total: NUM})).toEqual([
      {label: 'beta', total: 120},
    ]);
  });

  test('constraintsToQuerySuffix with empty constraints returns all rows', async () => {
    await using tbl = await createPerfettoTable({
      engine,
      as: [{x: 1}, {x: 2}],
    });
    const suffix = constraintsToQuerySuffix({
      filters: [undefined],
      orderBy: [undefined],
      groupBy: [undefined],
    });
    const res = await engine.query(`SELECT x FROM ${tbl.name} ${suffix}`);
    expect(materializeRows(res, {x: NUM})).toEqual([{x: 1}, {x: 2}]);
  });

  test('rowsToSelectStatement executes mixed types, out-of-order, missing, and extra columns', async () => {
    const sql = rowsToSelectStatement([
      {id: 1, label: "it's", big: 9007199254740993n, note: null},
      {label: 'second', id: 2, big: 42n, extra_ignored: 999},
    ]);
    const res = await engine.query(sql);
    expect(
      materializeRows(res, {
        id: NUM,
        label: STR,
        big: LONG,
        note: STR_NULL,
      }),
    ).toEqual([
      {id: 1, label: "it's", big: 9007199254740993n, note: null},
      {id: 2, label: 'second', big: 42n, note: null},
    ]);
  });

  test('stripTrailingSemicolons allows embedding queries as subqueries', async () => {
    const inner = stripTrailingSemicolons("SELECT ';' AS s, 1 AS n ; ; \n");
    const res = await engine.query(`SELECT s, n FROM (${inner})`);
    expect(materializeRows(res, {s: STR, n: NUM})).toEqual([{s: ';', n: 1}]);
  });

  test('sqlValueToSqliteString round-trips scalars and arrays through TP', async () => {
    const res = await engine.query(`
      SELECT
        ${sqlValueToSqliteString(null)} AS v_null,
        ${sqlValueToSqliteString(42)} AS v_num,
        ${sqlValueToSqliteString(9007199254740995n)} AS v_big,
        ${sqlValueToSqliteString("O'Reilly")} AS v_str
    `);
    expect(
      materializeRows(res, {
        v_null: STR_NULL,
        v_num: NUM,
        v_big: LONG,
        v_str: STR,
      }),
    ).toEqual([
      {
        v_null: null,
        v_num: 42,
        v_big: 9007199254740995n,
        v_str: "O'Reilly",
      },
    ]);

    await using tbl = await createPerfettoTable({
      engine,
      as: [{name: "a'b"}, {name: 'c'}, {name: 'd'}],
    });
    const inRes = await engine.query(
      `SELECT name FROM ${tbl.name} WHERE name IN (${sqlValueToSqliteString(["a'b", 'd'])}) ORDER BY name`,
    );
    expect(materializeRows(inRes, {name: STR})).toEqual([
      {name: "a'b"},
      {name: 'd'},
    ]);
  });

  test('fromNumNull converts NUM_NULL results from TP', async () => {
    const res = await engine.query('SELECT NULL AS a, 0 AS b, 42 AS c');
    const row = res.firstRow({a: NUM_NULL, b: NUM_NULL, c: NUM_NULL});
    expect(fromNumNull(row.a)).toBeUndefined();
    expect(fromNumNull(row.b)).toBe(0);
    expect(fromNumNull(row.c)).toBe(42);
  });

  test('sqlValueToReadableString formats query result values from TP', async () => {
    const res = await engine.query(
      "SELECT NULL AS n, 123 AS i, 'hello' AS s, X'010203' AS b",
    );
    const row = res.firstRow({n: UNKNOWN, i: UNKNOWN, s: UNKNOWN, b: BLOB});
    expect(sqlValueToReadableString(row.n)).toBe('NULL');
    expect(sqlValueToReadableString(row.i)).toBe('123');
    expect(sqlValueToReadableString(row.s)).toBe('hello');
    expect(sqlValueToReadableString(row.b)).toBe('<blob length=3>');
  });
});
