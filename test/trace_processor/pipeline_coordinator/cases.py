# Copyright (C) 2026 The Android Open Source Project
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
"""Cases for comparing designs of views over pipelines nested in SQL.

Each case is setup SQL plus one query. The last result printed is compared
with `expected` (CSV as the shell prints it) or, if `error` is set, the run
must fail with an error containing it. `timed` cases are also timed: the
query's time is the run's query time minus the setup's. `package` holds
modules of the `coord` SQL package, by file name.
"""

from dataclasses import dataclass, field
import re
from typing import Dict, Optional

PRAGMA = 'PERFETTO PRAGMA pipelines = 1;\n'

# g: 1 -> 10, 20; 2 -> 5.
T = '''
CREATE PERFETTO TABLE t AS
SELECT 1 AS g, 10 AS v UNION ALL SELECT 1, 20 UNION ALL SELECT 2, 5;
'''

# A view whose body holds a nested pipeline.
V = T + '''
CREATE PERFETTO VIEW v AS
SELECT g, total FROM (FROM t |> AGGREGATE SUM(v) AS total GROUP BY g);
'''

# 1M rows: id, g = id % 100, v = id % 7.
BIG = '''
CREATE PERFETTO TABLE big AS
WITH RECURSIVE n(id) AS (SELECT 0 UNION ALL SELECT id + 1 FROM n
                         WHERE id < 999999)
SELECT id, id % 100 AS g, id % 7 AS v FROM n;
'''

BIG_V = BIG + '''
CREATE PERFETTO VIEW big_v AS
SELECT * FROM (FROM big |> WHERE v > 0 |> EXTEND v * 2 AS w);
CREATE PERFETTO VIEW big_sql_v AS
SELECT id, g, v, v * 2 AS w FROM big WHERE v > 0;
'''

# The pipelines the cases use, as SQL: run.py --reference swaps them in to
# check the expected results with SQLite alone.
REFERENCE = [
    (r'FROM v \|> WHERE total > 10 \|> SELECT g',
     'SELECT g FROM v WHERE total > 10'),
    (r'FROM (\w+) \|> AGGREGATE (\w+)\(v\) AS total GROUP BY g',
     r'SELECT g, \2(v) AS total FROM \1 GROUP BY g'),
    (r'FROM big \|> WHERE v > 0 \|> EXTEND v \* 2 AS w',
     'SELECT id, g, v, v * 2 AS w FROM big WHERE v > 0'),
    (r'FROM (\w+) \|> WHERE (\w+ [<>] \d+)', r'SELECT * FROM \1 WHERE \2'),
]


def to_reference(sql: str) -> str:
  for pattern, replacement in REFERENCE:
    sql = re.sub(pattern, replacement, sql)
  return sql


@dataclass
class Case:
  name: str
  setup: str
  query: str
  expected: Optional[str] = None
  error: Optional[str] = None
  timed: bool = False
  package: Dict[str, str] = field(default_factory=dict)
  note: str = ''


CASES = [
    # Base: no view involved.
    Case(
        'nested_from', T,
        'SELECT * FROM (FROM t |> AGGREGATE SUM(v) AS total GROUP BY g) '
        'ORDER BY g;', '"g","total"\n1,30\n2,5'),
    Case('nested_cte', T,
         'WITH p AS (FROM t |> WHERE v > 5) SELECT COUNT(*) AS n FROM p;',
         '"n"\n2'),
    Case(
        'nested_reads_sql_view',
        T + 'CREATE PERFETTO VIEW sv AS SELECT g, v * 2 AS v FROM t;',
        'SELECT * FROM (FROM sv |> AGGREGATE SUM(v) AS total GROUP BY g) '
        'ORDER BY g;', '"g","total"\n1,60\n2,10'),

    # Views whose body holds a nested pipeline.
    Case('view_nested', V, 'SELECT * FROM v ORDER BY g;',
         '"g","total"\n1,30\n2,5'),
    Case('view_of_view',
         V + 'CREATE PERFETTO VIEW v2 AS SELECT * FROM v WHERE total > 10;',
         'SELECT * FROM v2;', '"g","total"\n1,30'),
    Case('view_read_twice', V,
         'SELECT a.g, b.total FROM v AS a JOIN v AS b USING (g) ORDER BY g;',
         '"g","total"\n1,30\n2,5'),
    Case(
        'pipeline_reads_view',
        V,
        'FROM v |> WHERE total > 10 |> SELECT g;',
        '"g"\n1',
        note='A top-level pipeline whose source is such a view.'),
    Case(
        'view_in_macro', V + '''
        CREATE PERFETTO MACRO big_groups() RETURNS TableOrSubquery AS
        (SELECT * FROM v WHERE total > 10);''', 'SELECT * FROM big_groups!();',
        '"g","total"\n1,30'),
    Case(
        'view_as_macro_arg', V + '''
        CREATE PERFETTO MACRO above(tab TableOrSubquery, x Expr)
        RETURNS TableOrSubquery AS (SELECT * FROM $tab WHERE total > $x);''',
        'SELECT * FROM above!(v, 10);', '"g","total"\n1,30'),
    Case(
        'view_in_include',
        'INCLUDE PERFETTO MODULE coord.views;',
        'SELECT * FROM coord_v ORDER BY g;',
        '"g","total"\n1,30\n2,5',
        package={
            'views.sql':
                PRAGMA + T.replace('t AS', 'coord_t AS') + '''
                CREATE PERFETTO VIEW coord_v AS
                SELECT g, total
                FROM (FROM coord_t |> AGGREGATE SUM(v) AS total GROUP BY g);
                '''
        }),
    Case(
        'view_across_includes',
        'INCLUDE PERFETTO MODULE coord.user;',
        'SELECT * FROM coord_user;',
        '"g","total"\n1,30',
        package={
            'views.sql':
                PRAGMA + T.replace('t AS', 'coord_t AS') + '''
                CREATE PERFETTO VIEW coord_v AS
                SELECT g, total
                FROM (FROM coord_t |> AGGREGATE SUM(v) AS total GROUP BY g);
                ''',
            'user.sql':
                '''
                INCLUDE PERFETTO MODULE coord.views;
                CREATE PERFETTO TABLE coord_user AS
                SELECT * FROM coord_v WHERE total > 10;
                ''',
        }),

    # References the coordinator does not see in the statement it runs.
    Case(
        'view_in_function_body',
        V + '''
        CREATE PERFETTO FUNCTION group_total(x INT) RETURNS INT AS
        SELECT total FROM v WHERE g = $x;''',
        'SELECT group_total(1) AS total;',
        '"total"\n30',
        note='The body is prepared by SQLite when the function is called.'),
    Case(
        'view_in_table_function_body', V + '''
        CREATE PERFETTO FUNCTION groups_above(x INT)
        RETURNS TABLE(g INT, total INT) AS
        SELECT g, total FROM v WHERE total > $x;''',
        'SELECT * FROM groups_above(10);', '"g","total"\n1,30'),
    Case(
        'sqlite_view_over_view',
        V + 'CREATE VIEW plain AS SELECT * FROM v WHERE g = 2;',
        'SELECT * FROM plain;',
        '"g","total"\n2,5',
        note='A plain SQLite view, whose body SQLite stores and expands.'),
    Case(
        'view_via_cxx_sql',
        T + '''
        CREATE PERFETTO VIEW cv AS
        SELECT g AS ts, total AS value
        FROM (FROM t |> AGGREGATE SUM(v) AS total GROUP BY g);
        CREATE VIRTUAL TABLE mm USING
          __intrinsic_counter_mipmap((SELECT ts, value FROM cv));''',
        'SELECT min_value, max_value FROM mm '
        'WHERE in_window_start = 0 AND in_window_end = 10 '
        'AND in_window_step = 10;',
        '"min_value","max_value"\n5.000000,30.000000',
        note='C++ pastes the view into SQL it runs itself, as the UI does.'),

    # Staleness: what the view reads changes after it was created.
    Case(
        'stale_table_replaced', V + '''
        SELECT * FROM v;
        CREATE OR REPLACE PERFETTO TABLE t AS SELECT 3 AS g, 1 AS v;''',
        'SELECT * FROM v;', '"g","total"\n3,1'),
    Case(
        'stale_view_replaced', T + '''
        CREATE PERFETTO VIEW base AS SELECT * FROM t;
        CREATE PERFETTO VIEW v AS
        SELECT g, total
        FROM (FROM base |> AGGREGATE SUM(v) AS total GROUP BY g);
        SELECT * FROM v;
        CREATE OR REPLACE PERFETTO VIEW base AS SELECT * FROM t WHERE g = 2;''',
        'SELECT * FROM v;', '"g","total"\n2,5'),
    Case(
        'view_replaced', V + '''
        CREATE OR REPLACE PERFETTO VIEW v AS
        SELECT g, total FROM (FROM t |> AGGREGATE MAX(v) AS total GROUP BY g);''',
        'SELECT * FROM v ORDER BY g;', '"g","total"\n1,20\n2,5'),

    # Partial reads of a big view, timed against the same view in SQL.
    Case(
        'big_limit',
        BIG_V,
        'SELECT id, w FROM big_v LIMIT 3;',
        '"id","w"\n1,2\n2,4\n3,6',
        timed=True),
    Case(
        'big_limit_sql_baseline',
        BIG_V,
        'SELECT id, w FROM big_sql_v LIMIT 3;',
        '"id","w"\n1,2\n2,4\n3,6',
        timed=True),
    Case(
        'big_point_where',
        BIG_V,
        'SELECT id, w FROM big_v WHERE id = 500001;',
        '"id","w"\n500001,10',
        timed=True),
    Case(
        'big_point_where_sql_baseline',
        BIG_V,
        'SELECT id, w FROM big_sql_v WHERE id = 500001;',
        '"id","w"\n500001,10',
        timed=True),
    Case(
        'big_full_scan',
        BIG_V,
        'SELECT COUNT(*) AS n, SUM(w) AS s FROM big_v;',
        '"n","s"\n857142,5999994',
        timed=True),
    Case(
        'big_full_scan_sql_baseline',
        BIG_V,
        'SELECT COUNT(*) AS n, SUM(w) AS s FROM big_sql_v;',
        '"n","s"\n857142,5999994',
        timed=True),
    Case(
        'big_repeated_reads',
        BIG_V, 'SELECT COUNT(*) FROM big_v; SELECT COUNT(*) FROM big_v; '
        'SELECT COUNT(*) AS n FROM big_v;',
        '"n"\n857142',
        timed=True,
        note='Three reads of one view in one query.'),
]
