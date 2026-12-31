#!/usr/bin/env python3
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

from python.generators.diff_tests.testing import DataPath
from python.generators.diff_tests.testing import Csv, ExpectedError, TextProto
from python.generators.diff_tests.testing import DiffTestBlueprint
from python.generators.diff_tests.testing import TestSuite


class PerfettoPipeline(TestSuite):

  def test_tree_accumulate_up_and_down(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE tree AS
        SELECT 0 AS id, NULL AS parent_id, 'root' AS name, 10 AS self
        UNION ALL SELECT 1, 0, 'a', 20
        UNION ALL SELECT 2, 0, 'b', 30
        UNION ALL SELECT 3, 1, 'c', 40;

        CREATE PERFETTO TABLE totals AS
        FROM tree
        |> TREE ACCUMULATE UP SUM(self) AS total
        |> TREE ACCUMULATE DOWN SUM(self) AS path;

        SELECT name, self, total, path FROM totals ORDER BY name;
        """,
        out=Csv("""
        "name","self","total","path"
        "a",20,60,30
        "b",30,30,40
        "c",40,40,70
        "root",10,100,10
        """))

  # Each node gives the id of the heaviest node below it, or on its path.
  def test_tree_accumulate_arg_max(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE tree AS
        SELECT 0 AS id, NULL AS parent_id, 'root' AS name, 10 AS self
        UNION ALL SELECT 1, 0, 'a', 20
        UNION ALL SELECT 2, 0, 'b', 30
        UNION ALL SELECT 3, 1, 'c', 40;

        CREATE PERFETTO TABLE heaviest AS
        FROM tree
        |> TREE ACCUMULATE UP ARG_MAX(id, self) AS below
        |> TREE ACCUMULATE DOWN ARG_MAX(id, self) AS path;

        SELECT name, below, path FROM heaviest ORDER BY name;
        """,
        out=Csv("""
        "name","below","path"
        "a",3,1
        "b",2,2
        "c",3,3
        "root",3,0
        """))

  def test_tree_key_paths(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE tree AS
        SELECT 0 AS id, NULL AS parent_id, 'root' AS name, 'x' AS tag, 1 AS w
        UNION ALL SELECT 1, 0, 'a', 'x', 2
        UNION ALL SELECT 2, 0, 'a', 'x', 3
        UNION ALL SELECT 3, 1, 'b', NULL, 4
        UNION ALL SELECT 4, 2, 'b', NULL, 5
        UNION ALL SELECT 5, 2, 'b', 'y', 6
        UNION ALL SELECT 6, NULL, 'root', 'x', 7;

        CREATE PERFETTO TABLE nodes AS
        FROM tree
        |> TREE KEY PATHS BY name, tag AS (node_id, parent_node_id)
        |> AGGREGATE SUM(w) AS w, COUNT(*) AS objects
           GROUP BY node_id, parent_node_id, name, tag;

        SELECT n.name, n.tag, p.name AS parent, n.w, n.objects
        FROM nodes n LEFT JOIN nodes p ON n.parent_node_id = p.node_id
        ORDER BY n.w;
        """,
        out=Csv("""
        "name","tag","parent","w","objects"
        "a","x","root",5,2
        "b","y","a",6,1
        "root","x","[NULL]",8,2
        "b","[NULL]","a",9,2
        """))

  def test_tree_key_paths_ids_are_dense(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE tree AS
        WITH RECURSIVE n(id) AS (SELECT 1 UNION ALL SELECT id + 1 FROM n WHERE id < 5000)
        SELECT id, IIF(id = 1, NULL, id - 1) AS parent_id, id % 2 AS k FROM n;

        FROM tree
        |> TREE KEY PATHS BY k AS (node_id, parent_node_id)
        |> AGGREGATE MIN(node_id) AS lo, MAX(node_id) AS hi, COUNT(*) AS nodes,
           MAX(parent_node_id) AS max_parent;
        """,
        out=Csv("""
        "lo","hi","nodes","max_parent"
        0,4999,5000,4998
        """))

  def test_tree_key_paths_output(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE tree AS SELECT 0 AS id, NULL AS parent_id, 1 AS k;
        CREATE PERFETTO TABLE nodes AS
        FROM tree
        |> TREE KEY PATHS BY k AS (a, b)
        |> SELECT id, a, b;
        SELECT id, a, b FROM nodes;
        """,
        out=Csv("""
        "id","a","b"
        0,0,"[NULL]"
        """))

  def test_tree_merge_paths(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE calls AS
        SELECT 1 AS id, NULL AS parent_id, 'main' AS fn, 100 AS dur
        UNION ALL SELECT 2, 1, 'alloc', 20
        UNION ALL SELECT 3, 1, 'parse', 60
        UNION ALL SELECT 4, 1, 'alloc', 15;

        CREATE PERFETTO TABLE merged AS
        FROM calls
        |> TREE MERGE PATHS BY fn AGGREGATE SUM(dur) AS dur, COUNT(*) AS n;

        SELECT c.fn, p.fn AS parent, c.dur, c.n
        FROM merged c LEFT JOIN merged p ON c.parent_id = p.id
        ORDER BY c.dur;
        """,
        out=Csv("""
        "fn","parent","dur","n"
        "alloc","main",35,2
        "parse","main",60,1
        "main","[NULL]",100,1
        """))

  # Children of merged nodes merge too, as do roots, giving a flamegraph.
  def test_tree_merge_paths_flamegraph(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE stacks AS
        SELECT 0 AS id, NULL AS parent_id, 'main' AS name, 1 AS self
        UNION ALL SELECT 1, 0, 'a', 2
        UNION ALL SELECT 2, 1, 'b', 4
        UNION ALL SELECT 3, NULL, 'main', 8
        UNION ALL SELECT 4, 3, 'a', 16
        UNION ALL SELECT 5, 4, 'b', 32
        UNION ALL SELECT 6, 4, 'c', 64
        UNION ALL SELECT 7, NULL, 'other', 128;

        CREATE PERFETTO TABLE flame AS
        FROM stacks
        |> TREE MERGE PATHS BY name AGGREGATE SUM(self) AS self
        |> TREE ACCUMULATE UP SUM(self) AS total;

        SELECT c.name, p.name AS parent, c.self, c.total
        FROM flame c LEFT JOIN flame p ON c.parent_id = p.id
        ORDER BY c.total;
        """,
        out=Csv("""
        "name","parent","self","total"
        "b","a",36,36
        "c","a",64,64
        "a","main",18,118
        "main","[NULL]",9,127
        "other","[NULL]",128,128
        """))

  # Only id, parent_id, the BY columns and the aggregates come out.
  def test_tree_merge_paths_output(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE tree AS
        SELECT 0 AS id, NULL AS parent_id, 1 AS k, NULL AS tag, 5 AS other;
        CREATE PERFETTO TABLE merged AS
        FROM tree AS t
        |> TREE MERGE PATHS BY t.k, tag, k AGGREGATE COUNT(*) AS n;
        SELECT * FROM merged;
        """,
        out=Csv("""
        "id","parent_id","k","tag","n"
        0,"[NULL]",1,"[NULL]",1
        """))

  # A stage walks the tree its own id and parent_id describe, even when an
  # earlier stage walked another.
  def test_tree_accumulate_after_the_tree_changes(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
        SELECT 0 AS id, NULL AS parent_id, 1 AS v, 0 AS id2, 1 AS p2
        UNION ALL SELECT 1, 0, 10, 1, 2
        UNION ALL SELECT 2, 1, 100, 2, NULL;

        FROM t
        |> TREE ACCUMULATE UP SUM(v) AS a
        |> SET id = id2, parent_id = p2
        |> TREE ACCUMULATE UP SUM(v) AS b
        |> ORDER BY v
        |> SELECT v, a, b;
        """,
        out=Csv("""
        "v","a","b"
        1,111,1
        10,110,11
        100,100,111
        """))

  # Rows dropped between two stages can leave a parent missing, which the
  # second stage finds as it would with no stage before it.
  def test_tree_accumulate_after_rows_are_dropped(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
        SELECT 0 AS id, NULL AS parent_id, 1 AS v
        UNION ALL SELECT 1, 0, 10
        UNION ALL SELECT 2, 1, 100;

        FROM t
        |> TREE ACCUMULATE UP SUM(v) AS a
        |> WHERE v > 1
        |> TREE ACCUMULATE UP SUM(v) AS b
        |> SELECT v, a, b;
        """,
        out=ExpectedError('a row names a parent which is not itself a row'))

  # Must match the descendant closure, which this is meant to replace.
  def test_tree_accumulate_matches_closure(self):
    return DiffTestBlueprint(
        trace=DataPath('chrome_input_with_frame_view.pftrace'),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE piped AS
        FROM (SELECT id, parent_id, dur FROM slice)
        |> TREE ACCUMULATE UP SUM(dur) AS subtree_dur, COUNT(*) AS subtree_size
        |> TREE ACCUMULATE DOWN SUM(dur) AS path_dur, COUNT(*) AS depth;

        CREATE PERFETTO TABLE closure AS
        WITH RECURSIVE descendants(root_id, id) AS (
          SELECT id, id FROM slice
          UNION ALL
          SELECT d.root_id, c.id
          FROM descendants d JOIN slice c ON c.parent_id = d.id
        )
        SELECT
          d.root_id AS ancestor,
          d.id AS descendant,
          s.dur AS dur
        FROM descendants d JOIN slice s ON s.id = d.id;

        SELECT
          (SELECT count(*) FROM piped) AS rows,
          (
            SELECT count(*) FROM (
              SELECT id, subtree_dur, subtree_size, path_dur, depth FROM piped
              EXCEPT
              SELECT
                up.id, up.subtree_dur, up.subtree_size, down.path_dur,
                down.depth
              FROM (
                SELECT ancestor AS id, sum(dur) AS subtree_dur,
                  count(*) AS subtree_size
                FROM closure GROUP BY ancestor
              ) up
              JOIN (
                SELECT c.descendant AS id, sum(s.dur) AS path_dur,
                  count(*) AS depth
                FROM closure c JOIN slice s ON s.id = c.ancestor
                GROUP BY c.descendant
              ) down USING (id)
            )
          ) AS mismatches;
        """,
        out=Csv("""
        "rows","mismatches"
        74228,0
        """))

  # Must match interval_self_intersect, which this is meant to replace.
  def test_interval_flatten_matches_self_intersect(self):
    return DiffTestBlueprint(
        trace=DataPath('chrome_input_with_frame_view.pftrace'),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        INCLUDE PERFETTO MODULE intervals.intersect;

        CREATE PERFETTO TABLE piped AS
        FROM (SELECT ts, dur FROM slice WHERE dur > 0)
        |> INTERVAL FLATTEN AGGREGATE COUNT(*) AS n;

        CREATE PERFETTO TABLE macro AS
        SELECT ts, dur, sum(NOT interval_ends_at_ts) AS n
        FROM interval_self_intersect!(
          (SELECT id, ts, dur FROM slice WHERE dur > 0)
        )
        GROUP BY group_id
        HAVING n > 0;

        SELECT
          (SELECT count(*) FROM piped) AS rows,
          (
            SELECT count(*) FROM (
              SELECT ts, dur, n FROM piped
              EXCEPT SELECT ts, dur, n FROM macro
            )
          ) + (
            SELECT count(*) FROM (
              SELECT ts, dur, n FROM macro
              EXCEPT SELECT ts, dur, n FROM piped
            )
          ) AS mismatches;
        """,
        out=Csv("""
        "rows","mismatches"
        107295,0
        """))

  # Every aggregate over what's live in a segment, as the macro gives it.
  def test_interval_flatten_aggregates_match_self_intersect(self):
    return DiffTestBlueprint(
        trace=DataPath('chrome_input_with_frame_view.pftrace'),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        INCLUDE PERFETTO MODULE intervals.intersect;

        CREATE PERFETTO TABLE piped AS
        FROM (SELECT ts, dur, depth FROM slice WHERE dur > 0)
        |> INTERVAL FLATTEN AGGREGATE
          SUM(depth) AS total, MIN(depth) AS lo, MAX(depth) AS hi;

        CREATE PERFETTO TABLE macro AS
        SELECT
          i.ts,
          i.dur,
          sum(IIF(i.interval_ends_at_ts, NULL, s.depth)) AS total,
          min(IIF(i.interval_ends_at_ts, NULL, s.depth)) AS lo,
          max(IIF(i.interval_ends_at_ts, NULL, s.depth)) AS hi
        FROM interval_self_intersect!(
          (SELECT id, ts, dur FROM slice WHERE dur > 0)
        ) i
        JOIN slice s ON s.id = i.id
        GROUP BY i.group_id
        HAVING sum(NOT i.interval_ends_at_ts) > 0;

        SELECT
          (SELECT count(*) FROM piped) AS rows,
          (
            SELECT count(*) FROM (
              SELECT ts, dur, total, lo, hi FROM piped
              EXCEPT SELECT ts, dur, total, lo, hi FROM macro
            )
          ) + (
            SELECT count(*) FROM (
              SELECT ts, dur, total, lo, hi FROM macro
              EXCEPT SELECT ts, dur, total, lo, hi FROM piped
            )
          ) AS mismatches;
        """,
        out=Csv("""
        "rows","mismatches"
        107295,0
        """))

  # COUNT(column) counts the rows where the column is not NULL, and doubles
  # and strings aggregate, in every stage which aggregates. A group with only
  # nulls has a null result, and -0.0 is 0.
  def test_typed_aggregates_in_every_stage(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
        SELECT 0 AS id, NULL AS parent_id, 1 AS k, 10 AS v, 1.5 AS d,
          'b' AS s, 0 AS ts, 10 AS dur
        UNION ALL SELECT 1, 0, 1, NULL, -0.0, 'a', 5, 10
        UNION ALL SELECT 2, 0, 2, NULL, NULL, NULL, 20, 5
        UNION ALL SELECT 3, 1, 2, 4, -2.25, 'c', 30, 5;

        CREATE PERFETTO TABLE grouped AS
        FROM t |> AGGREGATE COUNT(v) AS n, SUM(d) AS sd, MIN(d) AS lo,
          MAX(s) AS hi GROUP BY k;
        CREATE PERFETTO TABLE none_kept AS
        FROM t |> WHERE id > 9 |> AGGREGATE COUNT(v) AS n, SUM(d) AS sd,
          MIN(d) AS lo, MAX(s) AS hi;
        CREATE PERFETTO TABLE up AS
        FROM t |> TREE ACCUMULATE UP COUNT(v) AS n, SUM(d) AS sd,
          MIN(d) AS lo, MAX(s) AS hi
        |> SELECT id, n, sd, lo, hi |> ORDER BY id;
        CREATE PERFETTO TABLE down AS
        FROM t |> TREE ACCUMULATE DOWN COUNT(v) AS n |> SELECT id, n;
        CREATE PERFETTO TABLE flat AS
        FROM t |> INTERVAL FLATTEN AGGREGATE COUNT(v) AS n, SUM(d) AS sd,
          MIN(d) AS lo, MAX(s) AS hi;

        SELECT 'grouped' AS stage, k AS key, n, sd, lo, hi FROM grouped
        UNION ALL SELECT 'none_kept', NULL, n, sd, lo, hi FROM none_kept
        UNION ALL SELECT 'up', id, n, sd, lo, hi FROM up
        UNION ALL SELECT 'down', id, n, NULL, NULL, NULL FROM down
        UNION ALL SELECT 'flat', ts, n, sd, lo, hi FROM flat;
        """,
        out=Csv("""
        "stage","key","n","sd","lo","hi"
        "grouped",1,1,1.500000,0.000000,"b"
        "grouped",2,1,-2.250000,-2.250000,"c"
        "none_kept","[NULL]",0,"[NULL]","[NULL]","[NULL]"
        "up",0,2,-0.750000,-2.250000,"c"
        "up",1,1,-2.250000,-2.250000,"c"
        "up",2,0,"[NULL]","[NULL]","[NULL]"
        "up",3,1,-2.250000,-2.250000,"c"
        "down",0,1,"[NULL]","[NULL]","[NULL]"
        "down",1,1,"[NULL]","[NULL]","[NULL]"
        "down",2,1,"[NULL]","[NULL]","[NULL]"
        "down",3,2,"[NULL]","[NULL]","[NULL]"
        "flat",0,1,1.500000,1.500000,"b"
        "flat",5,1,1.500000,0.000000,"b"
        "flat",10,0,0.000000,0.000000,"a"
        "flat",20,0,"[NULL]","[NULL]","[NULL]"
        "flat",30,1,-2.250000,-2.250000,"c"
        """))

  # SUM, MIN and MAX of doubles, and MIN and MAX of strings, give what SQL's
  # do, typed as their input.
  def test_aggregate_doubles_and_strings_match_sql(self):
    return DiffTestBlueprint(
        trace=DataPath('example_android_trace_30s.pb'),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE c AS SELECT track_id, value FROM counter;
        CREATE PERFETTO TABLE s AS SELECT track_id, name, dur FROM slice;

        CREATE PERFETTO TABLE p_c AS
        FROM c |> AGGREGATE SUM(value) AS total, MIN(value) AS lo,
          MAX(value) AS hi GROUP BY track_id;
        CREATE PERFETTO TABLE p_s AS
        FROM s |> AGGREGATE MIN(name) AS lo, MAX(name) AS hi, COUNT(name) AS n
          GROUP BY track_id;

        CREATE PERFETTO TABLE e_c AS
        SELECT track_id, sum(value) AS total, min(value) AS lo,
          max(value) AS hi
        FROM c GROUP BY track_id;
        CREATE PERFETTO TABLE e_s AS
        SELECT track_id, min(name) AS lo, max(name) AS hi, count(name) AS n
        FROM s GROUP BY track_id;

        SELECT
          (SELECT count(*) FROM p_c) AS counter_tracks,
          (SELECT count(*) FROM p_s) AS slice_tracks,
          (
            SELECT count(*) FROM p_c JOIN e_c USING (track_id)
            WHERE abs(p_c.total - e_c.total) > 1e-9 * abs(e_c.total)
              OR p_c.lo != e_c.lo OR p_c.hi != e_c.hi
          ) + (
            SELECT count(*) FROM (
              SELECT * FROM p_s EXCEPT SELECT * FROM e_s
            )
          ) + (
            SELECT count(*) FROM (
              SELECT * FROM e_s EXCEPT SELECT * FROM p_s
            )
          ) AS mismatches,
          (SELECT typeof(total) || typeof(lo) FROM p_c LIMIT 1) AS c_types,
          (SELECT typeof(lo) || typeof(n) FROM p_s LIMIT 1) AS s_types;
        """,
        out=Csv("""
        "counter_tracks","slice_tracks","mismatches","c_types","s_types"
        41,466,0,"realreal","textinteger"
        """))

  def test_aggregate_refuses_to_sum_strings(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 'a' AS s;
        FROM t |> AGGREGATE SUM(s) AS x;
        """,
        out=ExpectedError('expected a number for SUM, not a string'))

  # Keys come out as the types they went in as, nulls included.
  def test_aggregate_keys_keep_their_types(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
        SELECT 1.5 AS d, 'a' AS s, 7 AS i
        UNION ALL SELECT 1.5, NULL, NULL
        UNION ALL SELECT -2.25, 'a', 7
        UNION ALL SELECT 1.5, 'a', 7;

        FROM t
        |> AGGREGATE COUNT(*) AS n GROUP BY d, s, i;
        """,
        out=Csv("""
        "d","s","i","n"
        1.500000,"a",7,2
        1.500000,"[NULL]","[NULL]",1
        -2.250000,"a",7,1
        """))

  # AGGREGATE ... GROUP BY gives what SQLite's GROUP BY does.
  # A key listed again, however it is written, groups nothing new and is
  # output once.
  def test_a_repeated_key_groups_once(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
        SELECT 0 AS ts, 10 AS dur, 1 AS cpu
        UNION ALL SELECT 5, 10, 1
        UNION ALL SELECT 0, 3, 2;

        CREATE PERFETTO TABLE aggregated AS
        FROM t AS t
        |> AGGREGATE COUNT(*) AS n GROUP BY cpu, t.cpu AS cpu2;
        CREATE PERFETTO TABLE flattened AS
        FROM t
        |> INTERVAL FLATTEN PER cpu, CPU AGGREGATE COUNT(*) AS n
        |> AGGREGATE COUNT(*) AS n;
        CREATE PERFETTO TABLE intersected AS
        INTERVAL INTERSECTION OF (t AS a, t AS b) PER cpu, cpu
        |> AGGREGATE COUNT(*) AS n;
        CREATE PERFETTO TABLE filled AS
        FROM t
        |> INTERVAL FILL GAPS WITH (SELECT 0 AS ts, 20 AS dur) PER cpu, cpu
        |> AGGREGATE COUNT(*) AS n;

        SELECT
          (SELECT group_concat(cpu || ':' || n, ' ')
           FROM (SELECT * FROM aggregated ORDER BY cpu)) AS aggregated,
          (SELECT n FROM flattened) AS flattened,
          (SELECT n FROM intersected) AS intersected,
          (SELECT n FROM filled) AS filled;
        """,
        out=Csv("""
        "aggregated","flattened","intersected","filled"
        "1:2 2:1",4,5,5
        """))

  # Must give, for each track, the id of its longest slice, the first by id
  # when several tie.
  def test_arg_max_matches_sql(self):
    return DiffTestBlueprint(
        trace=DataPath('chrome_input_with_frame_view.pftrace'),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE piped AS
        FROM (SELECT id, track_id, dur FROM slice ORDER BY id)
        |> AGGREGATE ARG_MAX(id, dur) AS longest GROUP BY track_id;

        CREATE PERFETTO TABLE expected AS
        SELECT track_id, (
          SELECT id FROM slice AS s
          WHERE s.track_id = t.track_id
          ORDER BY dur DESC, id LIMIT 1) AS longest
        FROM (SELECT DISTINCT track_id FROM slice) AS t;

        SELECT
          (SELECT count(*) FROM piped) AS tracks,
          (
            SELECT count(*) FROM (
              SELECT track_id, longest FROM piped
              EXCEPT SELECT track_id, longest FROM expected
            )
          ) + (
            SELECT count(*) FROM (
              SELECT track_id, longest FROM expected
              EXCEPT SELECT track_id, longest FROM piped
            )
          ) AS mismatches;
        """,
        out=Csv("""
        "tracks","mismatches"
        67,0
        """))

  # The arg can be of any type, and gives the result's; the value is a number.
  def test_arg_max_types(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
        SELECT 1 AS k, 'a' AS name, 1.5 AS d, 1 AS n
        UNION ALL SELECT 1, 'b', -2.25, 7
        UNION ALL SELECT 2, 'c', -3.5, 5
        UNION ALL SELECT 2, NULL, -1.25, 4
        UNION ALL SELECT 3, 'e', NULL, NULL;

        FROM t
        |> AGGREGATE ARG_MAX(name, n) AS s, ARG_MAX(name, d) AS s_by_d,
             ARG_MAX(d, n) AS d, ARG_MAX(n, d) AS n GROUP BY k
        |> ORDER BY k;
        """,
        out=Csv("""
        "k","s","s_by_d","d","n"
        1,"b","a",-2.250000,1
        2,"c","[NULL]",-3.500000,4
        3,"[NULL]","[NULL]","[NULL]","[NULL]"
        """))

  def test_arg_max_refuses_a_string_value(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 'a' AS s, 1 AS n;
        FROM t |> AGGREGATE ARG_MAX(n, s) AS x;
        """,
        out=ExpectedError('expected a number for ARG_MAX, not a string'))

  def test_arg_max_needs_two_arguments(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 1 AS n;
        FROM t |> AGGREGATE ARG_MAX(n) AS x;
        """,
        out=ExpectedError('ARG_MAX to have 2 arguments'))

  # In INTERVAL FLATTEN, each segment gives the arg of the row covering it
  # with the largest value.
  def test_arg_max_in_interval_flatten(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        FROM (
          SELECT 0 AS ts, 10 AS dur, 1 AS id, 5 AS prio
          UNION ALL SELECT 5, 10, 2, 8
          UNION ALL SELECT 12, 5, 3, 1)
        |> INTERVAL FLATTEN AGGREGATE ARG_MAX(id, prio) AS top
        |> SELECT ts, dur, top;
        """,
        out=Csv("""
        "ts","dur","top"
        0,5,1
        5,5,2
        10,2,2
        12,3,2
        15,2,3
        """))

  def test_percentile_disc_matches_sql(self):
    return DiffTestBlueprint(
        trace=DataPath('chrome_input_with_frame_view.pftrace'),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE s AS
        SELECT id, track_id, depth, dur, IIF(id % 5 = 0, NULL, dur / 3.0) AS d
        FROM slice;

        CREATE PERFETTO TABLE piped AS
        FROM s
        |> AGGREGATE COUNT(*) AS n, PERCENTILE_DISC(dur, 0.5) AS p50,
             PERCENTILE_DISC(dur, 0.99) AS p99, PERCENTILE_DISC(d, 0.9) AS p90,
             PERCENTILE_DISC(d, 0) AS lo, PERCENTILE_DISC(d, 1) AS hi
           GROUP BY track_id;
        CREATE PERFETTO TABLE plain AS
        SELECT track_id, count(*) AS n, percentile_disc(dur, 0.5) AS p50,
          percentile_disc(dur, 0.99) AS p99, percentile_disc(d, 0.9) AS p90,
          percentile_disc(d, 0) AS lo, percentile_disc(d, 1) AS hi
        FROM s GROUP BY track_id;

        CREATE PERFETTO TABLE piped_over AS
        FROM s
        |> SELECT id,
             PERCENTILE_DISC(dur, 0.9) OVER (PARTITION BY track_id) AS part,
             PERCENTILE_DISC(d, 0.5)
               OVER (PARTITION BY track_id ORDER BY depth) AS running;
        CREATE PERFETTO TABLE plain_over AS
        SELECT id, percentile_disc(dur, 0.9) OVER (PARTITION BY track_id) AS part,
          percentile_disc(d, 0.5)
            OVER (PARTITION BY track_id ORDER BY depth) AS running
        FROM s;

        SELECT
          (SELECT count(*) FROM piped) AS tracks,
          (SELECT count(*) FROM (SELECT * FROM piped EXCEPT SELECT * FROM plain))
          + (SELECT count(*) FROM (SELECT * FROM plain EXCEPT SELECT * FROM piped))
            AS mismatches,
          (SELECT count(*) FROM (
            SELECT * FROM piped_over EXCEPT SELECT * FROM plain_over))
          + (SELECT count(*) FROM (
            SELECT * FROM plain_over EXCEPT SELECT * FROM piped_over))
            AS over_mismatches;
        """,
        out=Csv("""
        "tracks","mismatches","over_mismatches"
        67,0,0
        """))

  # Each segment gives the percentile of the rows covering it.
  def test_percentile_disc_in_interval_flatten(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        FROM (
          SELECT 0 AS ts, 10 AS dur, 5 AS v
          UNION ALL SELECT 5, 10, 8
          UNION ALL SELECT 7, 2, 1)
        |> INTERVAL FLATTEN AGGREGATE PERCENTILE_DISC(v, 0.5) AS p
        |> SELECT ts, dur, p;
        """,
        out=Csv("""
        "ts","dur","p"
        0,5,5
        5,2,5
        7,2,5
        9,1,5
        10,5,8
        """))

  # Each node gives the percentile of its subtree.
  def test_percentile_disc_in_tree_accumulate(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE o AS
        FROM (
          SELECT 1 AS id, NULL AS parent_id, 4 AS v
          UNION ALL SELECT 2, 1, 9
          UNION ALL SELECT 3, 1, 1
          UNION ALL SELECT 4, 2, 6)
        |> TREE ACCUMULATE UP PERCENTILE_DISC(v, 0.5) AS p;
        SELECT id, p FROM o ORDER BY id;
        """,
        out=Csv("""
        "id","p"
        1,4
        2,6
        3,1
        4,6
        """))

  def test_percentile_disc_refuses_a_fraction_out_of_range(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 1 AS n;
        FROM t |> AGGREGATE PERCENTILE_DISC(n, 90) AS x;
        """,
        out=ExpectedError('expected a fraction from 0 to 1'))

  def test_percentile_disc_refuses_a_column_fraction(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 1 AS n, 0.5 AS f;
        FROM t |> AGGREGATE PERCENTILE_DISC(n, f) AS x;
        """,
        out=ExpectedError('a value other than a literal'))

  def test_aggregate_matches_group_by(self):
    return DiffTestBlueprint(
        trace=DataPath('chrome_input_with_frame_view.pftrace'),
        query="""
        PERFETTO PRAGMA pipelines = 1;

        CREATE PERFETTO TABLE piped AS
        FROM (SELECT track_id, name, depth, dur FROM slice)
        |> AGGREGATE COUNT(*) AS n, SUM(dur) AS total, MIN(depth) AS lo,
             MAX(dur) AS hi
           GROUP BY track_id, name;

        CREATE PERFETTO TABLE grouped AS
        SELECT track_id, name, count(*) AS n, sum(dur) AS total,
          min(depth) AS lo, max(dur) AS hi
        FROM slice
        GROUP BY track_id, name;

        SELECT
          (SELECT count(*) FROM piped) AS rows,
          (
            SELECT count(*) FROM (
              SELECT * FROM piped EXCEPT SELECT * FROM grouped
            )
          ) + (
            SELECT count(*) FROM (
              SELECT * FROM grouped EXCEPT SELECT * FROM piped
            )
          ) AS mismatches;
        """,
        out=Csv("""
        "rows","mismatches"
        583,0
        """))

  # Per key, sum(n * dur) over segments equals sum(dur) over rows.
  def test_interval_flatten_keys_over_many_batches(self):
    return DiffTestBlueprint(
        trace=DataPath('chrome_input_with_frame_view.pftrace'),
        query="""
        PERFETTO PRAGMA pipelines = 1;

        CREATE PERFETTO TABLE piped AS
        FROM (
          SELECT ts, dur, track_id, IIF(depth % 2 = 0, 'even', 'odd') AS parity
          FROM slice
          WHERE dur > 0
        )
        |> INTERVAL FLATTEN PER track_id, parity AGGREGATE COUNT(*) AS n;

        CREATE PERFETTO TABLE expected AS
        SELECT
          track_id,
          IIF(depth % 2 = 0, 'even', 'odd') AS parity,
          sum(dur) AS covered
        FROM slice
        WHERE dur > 0
        GROUP BY track_id, parity;

        SELECT
          (SELECT count(*) FROM expected) AS keys,
          (
            SELECT count(*) FROM expected e
            FULL JOIN (
              SELECT track_id, parity, sum(n * dur) AS covered
              FROM piped
              GROUP BY track_id, parity
            ) p USING (track_id, parity)
            WHERE e.covered IS NOT p.covered
          ) AS mismatches;
        """,
        out=Csv("""
        "keys","mismatches"
        101,0
        """))

  # `ts` is already in order on `slice`, so the first sorts nothing.
  def test_order_by_matches_sql(self):
    return DiffTestBlueprint(
        trace=DataPath('chrome_input_with_frame_view.pftrace'),
        query="""
        PERFETTO PRAGMA pipelines = 1;

        CREATE PERFETTO TABLE by_ts AS
        FROM slice
        |> ORDER BY ts
        |> SELECT id;

        CREATE PERFETTO TABLE by_many AS
        FROM (SELECT id, dur, depth, parent_id FROM slice)
        |> ORDER BY depth DESC, parent_id, dur DESC, id
        |> SELECT id;

        CREATE PERFETTO TABLE by_name AS
        FROM slice
        |> ORDER BY name DESC, id
        |> SELECT id;

        SELECT
          (SELECT count(*) FROM by_many) AS rows,
          (
            SELECT count(*)
            FROM (SELECT row_number() OVER () AS n, id FROM by_ts) AS p
            JOIN (
              SELECT row_number() OVER (ORDER BY ts, id) AS n, id FROM slice
            ) AS s USING (n)
            WHERE p.id != s.id
          ) + (
            SELECT count(*)
            FROM (SELECT row_number() OVER () AS n, id FROM by_many) AS p
            JOIN (
              SELECT
                row_number() OVER (
                  ORDER BY depth DESC, parent_id, dur DESC, id
                ) AS n,
                id
              FROM slice
            ) AS s USING (n)
            WHERE p.id != s.id
          ) + (
            SELECT count(*)
            FROM (SELECT row_number() OVER () AS n, id FROM by_name) AS p
            JOIN (
              SELECT row_number() OVER (ORDER BY name DESC, id) AS n, id
              FROM slice
            ) AS s USING (n)
            WHERE p.id != s.id
          ) AS mismatches;
        """,
        out=Csv("""
        "rows","mismatches"
        74228,0
        """))

  # thread_state only renames __intrinsic_thread_state's columns, reading
  # ucpu twice, so it is read from the table without SQLite.
  def test_a_renaming_view_reads_its_table(self):
    return DiffTestBlueprint(
        trace=DataPath('example_android_trace_30s.pb'),
        query="""
        PERFETTO PRAGMA pipelines = 1;

        CREATE PERFETTO TABLE by_dur AS
        FROM thread_state
        |> ORDER BY dur, id
        |> SELECT id, cpu, ucpu, state;

        SELECT
          (SELECT count(*) FROM by_dur) AS rows,
          (
            SELECT count(*)
            FROM (SELECT row_number() OVER () AS n, * FROM by_dur) AS p
            JOIN (
              SELECT row_number() OVER (ORDER BY dur, id) AS n, *
              FROM thread_state
            ) AS s USING (n)
            WHERE p.id != s.id OR p.cpu IS NOT s.cpu
              OR p.ucpu IS NOT s.ucpu OR p.state != s.state
          ) AS mismatches;
        """,
        out=Csv("""
        "rows","mismatches"
        549904,0
        """))

  def test_pipeline_errors_name_the_problem(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        FROM (SELECT 1 AS id, NULL AS parent_id)
        |> TREE ACCUMULATE UP AVG(id) AS biggest;
        """,
        out=ExpectedError('aggregate AVG is not supported yet'))

  # A JOIN whose right-side keys are consecutive, as a table's ids are.
  def test_join_using_a_sequence(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE l AS
        SELECT 2 AS k, 'b' AS a UNION ALL SELECT 4, 'd'
        UNION ALL SELECT NULL, 'n' UNION ALL SELECT 3, 'c';
        CREATE PERFETTO TABLE r AS
        SELECT 1 AS k, 'x' AS b UNION ALL SELECT 2, 'y' UNION ALL SELECT 3, 'z';
        FROM l |> JOIN r USING (k) |> ORDER BY a;
        """,
        out=Csv("""
        "k","a","b"
        2,"b","y"
        3,"c","z"
        """))

  # A NULL key on either side matches nothing.
  def test_left_join_keeps_rows_without_a_match(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE l AS
        SELECT 2 AS k, 'b' AS a UNION ALL SELECT 4, 'd'
        UNION ALL SELECT NULL, 'n' UNION ALL SELECT 3, 'c';
        CREATE PERFETTO TABLE r AS
        SELECT 1 AS k, 'x' AS b UNION ALL SELECT 2, 'y' UNION ALL SELECT 3, 'z'
        UNION ALL SELECT NULL, 'w';
        FROM l |> LEFT JOIN r USING (k) |> ORDER BY a;
        """,
        out=Csv("""
        "k","a","b"
        2,"b","y"
        3,"c","z"
        4,"d","[NULL]"
        "[NULL]","n","[NULL]"
        """))

  def test_join_on_columns_of_each_side(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE l AS SELECT 2 AS x UNION ALL SELECT 1;
        CREATE PERFETTO TABLE r AS SELECT 1 AS id, 'x' AS b
        UNION ALL SELECT 2, 'y';
        FROM l |> JOIN r AS t ON t.id = x |> SELECT x, t.id, b |> ORDER BY x;
        """,
        out=Csv("""
        "x","id","b"
        1,1,"x"
        2,2,"y"
        """))

  def test_join_on_double_equals(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE r AS SELECT 1 AS id, 'x' AS b
        UNION ALL SELECT 2, 'y';
        FROM (SELECT 2 AS x) |> JOIN r AS t ON x == t.id |> SELECT x, b;
        """,
        out=Csv("""
        "x","b"
        2,"y"
        """))

  # Strings match by value, across tables and SQL relations.
  def test_join_on_strings(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE l AS
        SELECT 'foo' AS name, 1 AS a UNION ALL SELECT 'bar', 2
        UNION ALL SELECT NULL, 3 UNION ALL SELECT 'baz', 4;
        FROM l
        |> JOIN (SELECT 'bar' AS name, 20 AS b UNION ALL SELECT 'foo', 10
                 UNION ALL SELECT NULL, 30) AS r USING (name)
        |> ORDER BY a;
        """,
        out=Csv("""
        "name","a","b"
        "foo",1,10
        "bar",2,20
        """))

  # Keys repeat across many batches of each side.
  def test_join_across_batch_boundaries(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE l AS
        WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n
                                WHERE i < 9999)
        SELECT i AS id, i % 7 AS k FROM n;
        CREATE PERFETTO TABLE r AS
        WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n
                                WHERE i < 4999)
        SELECT i % 5 AS k, i AS v FROM n;
        CREATE PERFETTO TABLE j AS FROM l |> LEFT JOIN r USING (k);
        SELECT COUNT(*) AS n, COUNT(v) AS matched, SUM(v) AS total FROM j;
        """,
        out=Csv("""
        "n","matched","total"
        7146856,7144000,17856426000
        """))

  def test_join_on_a_string_and_a_number_is_an_error(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE r AS SELECT 'a' AS k;
        FROM (SELECT 1 AS k) |> JOIN r USING (k);
        """,
        out=ExpectedError('holds strings in one input and numbers'))

  def test_join_on_two_equalities(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE l AS
        SELECT 1 AS utid, 'main' AS name UNION ALL SELECT 2, 'main'
        UNION ALL SELECT 1, 'other';
        CREATE PERFETTO TABLE r AS
        SELECT 1 AS id, 'main' AS thread_name, 100 AS tid
        UNION ALL SELECT 2, 'render', 200;
        FROM l |> JOIN r ON (utid = r.id) AND ((r.thread_name) = name)
        |> SELECT utid, name, tid;
        """,
        out=Csv("""
        "utid","name","tid"
        1,"main",100
        """))

  # A sort can hand over the rows of a batch in any order.
  def test_hash_join_after_reading_backwards(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE l AS
        SELECT 1 AS id, 10 AS k UNION ALL SELECT 2, 20
        UNION ALL SELECT 3, 30 UNION ALL SELECT 4, 40;
        CREATE PERFETTO TABLE r AS
        SELECT 30 AS k, 'c' AS v UNION ALL SELECT 10, 'a'
        UNION ALL SELECT 40, 'd';
        FROM l |> ORDER BY id DESC |> JOIN r USING (k) |> SELECT id, v
        |> ORDER BY id;
        """,
        out=Csv("""
        "id","v"
        1,"a"
        3,"c"
        4,"d"
        """))

  def test_hash_join_after_sorting_an_unordered_column(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE l AS
        SELECT 5 AS w, 10 AS k UNION ALL SELECT 9, 20 UNION ALL SELECT 1, 30;
        CREATE PERFETTO TABLE r AS
        SELECT 30 AS k, 'c' AS v UNION ALL SELECT 10, 'a';
        FROM l |> ORDER BY w |> JOIN r USING (k) |> SELECT w, v
        |> ORDER BY v;
        """,
        out=Csv("""
        "w","v"
        5,"a"
        1,"c"
        """))

  def test_join_on_a_condition_not_an_equality_is_not_supported(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        FROM (SELECT 1 AS k)
        |> JOIN (SELECT 1 AS id) AS t ON k = t.id AND k < t.id;
        """,
        out=ExpectedError('columns equal to columns, joined by AND'))

  def test_join_using_case_insensitive_and_sql_right_side(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE l AS
        SELECT 2 AS k, 'b' AS a UNION ALL SELECT 1, 'a';
        FROM l
        |> JOIN (SELECT 1 AS k, 'x' AS b UNION ALL SELECT 2, 'y') AS r USING (K)
        |> ORDER BY k;
        """,
        out=Csv("""
        "k","a","b"
        1,"a","x"
        2,"b","y"
        """))

  # A left join's right side stays whole, as a condition on its columns still
  # sees the NULLs of rows without a match.
  def test_where_after_left_join_sees_its_nulls(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE l AS
        SELECT 1 AS k, 10 AS a UNION ALL SELECT 2, 20
        UNION ALL SELECT 3, 30 UNION ALL SELECT 4, 40;
        CREATE PERFETTO TABLE r AS
        SELECT 1 AS k, 'x' AS b UNION ALL SELECT 2, 'y' UNION ALL SELECT 3, 'z';
        FROM l |> LEFT JOIN r USING (k) |> WHERE b IS NULL |> WHERE a > 10
        |> SELECT k, b, a;
        """,
        out=Csv("""
        "k","b","a"
        4,"[NULL]",40
        """))

  # A comparison of a right side column with a left one drops the rows a LEFT
  # JOIN adds without a match, so the join runs as an inner join. Rows whose
  # right column is NULL in the table are still dropped, as SQL drops them.
  def test_residual_where_after_left_join_matches_sql(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE l AS
        SELECT 1 AS k, 10 AS a UNION ALL SELECT 2, 20
        UNION ALL SELECT 3, 30 UNION ALL SELECT 4, 40;
        CREATE PERFETTO TABLE r AS
        SELECT 1 AS k, 15 AS b UNION ALL SELECT 2, NULL UNION ALL SELECT 3, 25;

        CREATE PERFETTO TABLE piped AS
        FROM l |> LEFT JOIN r USING (k) |> WHERE b > a |> SELECT k, a, b;
        CREATE PERFETTO TABLE plain AS
        SELECT k, a, b FROM l LEFT JOIN r USING (k) WHERE b > a;

        SELECT
          (SELECT count(*) FROM piped) AS rows,
          (SELECT count(*) FROM (SELECT * FROM piped EXCEPT SELECT * FROM plain))
          + (SELECT count(*) FROM (SELECT * FROM plain EXCEPT SELECT * FROM piped))
          AS mismatches;
        """,
        out=Csv("""
        "rows","mismatches"
        1,0
        """))

  # An OR on one side's columns moves to that side, with the rows SQL gives.
  def test_where_or_after_join_matches_sql(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE l AS
        SELECT 1 AS k, 10 AS a UNION ALL SELECT 2, NULL
        UNION ALL SELECT 3, 30 UNION ALL SELECT 4, 40;
        CREATE PERFETTO TABLE r AS
        SELECT 1 AS k, 'x' AS b UNION ALL SELECT 2, 'y'
        UNION ALL SELECT 3, NULL UNION ALL SELECT 4, 'z';

        CREATE PERFETTO TABLE piped AS
        FROM l |> JOIN r USING (k) |> WHERE a < 15 OR a IS NULL OR a > 35
        |> WHERE b = 'x' OR NOT b < 'z' |> SELECT k, a, b;
        CREATE PERFETTO TABLE plain AS
        SELECT k, a, b FROM l JOIN r USING (k)
        WHERE (a < 15 OR a IS NULL OR a > 35) AND (b = 'x' OR NOT b < 'z');

        SELECT
          (SELECT count(*) FROM piped) AS rows,
          (SELECT count(*) FROM (SELECT * FROM piped EXCEPT SELECT * FROM plain))
          + (SELECT count(*) FROM (SELECT * FROM plain EXCEPT SELECT * FROM piped))
          AS mismatches;
        """,
        out=Csv("""
        "rows","mismatches"
        2,0
        """))

  def test_join_order_keeps_the_written_rows(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE fact AS
        WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n
                                WHERE i < 199)
        SELECT i AS id, i % 20 AS mid FROM n;
        CREATE PERFETTO TABLE mid AS
        WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n
                                WHERE i < 19)
        SELECT i AS mid, i % 4 AS dim FROM n;
        CREATE PERFETTO TABLE dim AS
        SELECT 1 AS dim, 'a' AS name UNION ALL SELECT 2, 'b';
        CREATE PERFETTO TABLE planned AS
        FROM fact |> JOIN mid USING (mid) |> JOIN dim USING (dim)
        |> WHERE name = 'b'
        |> AGGREGATE COUNT(*) AS n, SUM(id) AS s GROUP BY name;
        CREATE PERFETTO TABLE expected AS
        SELECT name, COUNT(*) AS n, SUM(id) AS s
        FROM fact JOIN mid USING (mid) JOIN dim USING (dim)
        WHERE name = 'b' GROUP BY name;
        SELECT p.name, p.n, p.s, e.n = p.n AND e.s = p.s AS same
        FROM planned p JOIN expected e USING (name);
        """,
        out=Csv("""
        "name","n","s","same"
        "b",50,5000,1
        """))

  # Inner joins reordered across LEFT JOINs give SQL's rows.
  def test_join_order_across_left_joins(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE fact AS
        WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n
                                WHERE i < 199)
        SELECT i AS id, i % 20 AS mid, IIF(i % 7 = 0, NULL, i % 5) AS tag
        FROM n;
        CREATE PERFETTO TABLE mid AS
        WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n
                                WHERE i < 19)
        SELECT i AS mid, i % 4 AS dim FROM n;
        CREATE PERFETTO TABLE dim AS
        SELECT 1 AS dim, 'a' AS name UNION ALL SELECT 2, 'b';
        CREATE PERFETTO TABLE note AS
        SELECT 1 AS tag, 10 AS w UNION ALL SELECT 1, 20 UNION ALL SELECT 3, 40;
        CREATE PERFETTO TABLE planned AS
        FROM fact |> LEFT JOIN note USING (tag) |> JOIN mid USING (mid)
        |> JOIN dim USING (dim) |> WHERE name = 'b'
        |> AGGREGATE COUNT(*) AS n, SUM(w) AS t, SUM(id) AS s;
        CREATE PERFETTO TABLE expected AS
        SELECT COUNT(*) AS n, SUM(w) AS t, SUM(id) AS s
        FROM fact LEFT JOIN note USING (tag) JOIN mid USING (mid)
        JOIN dim USING (dim) WHERE name = 'b';
        SELECT p.n = e.n AND p.t = e.t AND p.s = e.s AS same, p.n
        FROM planned p, expected e;
        """,
        out=Csv("""
        "same","n"
        1,59
        """))

  # An integer key equal to a double key isn't joined to other integer keys
  # through it: 9007199254740993 has no exact double.
  def test_join_order_keeps_integer_and_double_keys_apart(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE pa AS
        SELECT 9007199254740993 AS ax UNION ALL SELECT 5;
        CREATE PERFETTO TABLE pb AS
        WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n
                                WHERE i < 4999)
        SELECT i AS bx FROM n;
        CREATE PERFETTO TABLE pc AS SELECT 5.0 AS cd UNION ALL SELECT 7.0;
        FROM pb |> JOIN pa ON ax = bx |> JOIN pc ON cd = bx
        |> AGGREGATE COUNT(*) AS n;
        """,
        out=Csv("""
        "n"
        1
        """))

  def test_join_needs_on_or_using(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        FROM (SELECT 1 AS id) |> JOIN (SELECT 1 AS id) AS t;
        """,
        out=ExpectedError('ON or USING'))

  # Overlapping and abutting rows share a key, and a gap ends it. Rows without
  # bounds are kept, with no key.
  def test_interval_key_overlapping(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE spans AS
        SELECT 1 AS id, 0 AS ts, 10 AS dur, 'a' AS lane
        UNION ALL SELECT 2, 30, 5, 'a'
        UNION ALL SELECT 3, 5, 5, 'a'
        UNION ALL SELECT 4, 10, 2, 'a'
        UNION ALL SELECT 5, 5, 5, 'b'
        UNION ALL SELECT 6, NULL, 5, 'b';

        CREATE PERFETTO TABLE keyed AS
        FROM spans AS s
        |> INTERVAL KEY OVERLAPPING PER lane AS island
        |> SELECT s.id, island;

        SELECT
          a.id,
          a.island IS NULL AS no_key,
          (SELECT GROUP_CONCAT(b.id) FROM keyed b WHERE b.island = a.island)
            AS together
        FROM keyed a
        ORDER BY a.id;
        """,
        out=Csv("""
        "id","no_key","together"
        1,0,"1,3,4"
        2,0,"2"
        3,0,"1,3,4"
        4,0,"1,3,4"
        5,0,"5"
        6,1,"[NULL]"
        """))

  def test_interval_merge_overlapping(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE states AS
        SELECT 0 AS ts, 10 AS dur, 1 AS utid, 'R' AS state, 1 AS w
        UNION ALL SELECT 10, 5, 1, 'R', 2
        UNION ALL SELECT 15, 5, 1, 'S', 4
        UNION ALL SELECT 20, 5, 1, 'R', 8
        UNION ALL SELECT 40, 5, 1, 'R', 16
        UNION ALL SELECT 3, 4, 2, 'R', 32
        UNION ALL SELECT NULL, 4, 2, 'R', 64;

        CREATE PERFETTO TABLE by_thread AS
        FROM states
        |> INTERVAL MERGE OVERLAPPING PER utid
           AGGREGATE COUNT(*) AS n, SUM(w) AS w;

        CREATE PERFETTO TABLE runs AS
        FROM states
        |> INTERVAL MERGE OVERLAPPING PER utid, state
           AGGREGATE COUNT(*) AS n, SUM(w) AS w;

        SELECT 'thread' AS merged, ts, dur, utid, NULL AS state, n, w
        FROM by_thread
        UNION ALL
        SELECT 'run', * FROM runs
        ORDER BY merged, utid, ts;
        """,
        out=Csv("""
        "merged","ts","dur","utid","state","n","w"
        "run",0,15,1,"R",2,3
        "run",15,5,1,"S",1,4
        "run",20,5,1,"R",1,8
        "run",40,5,1,"R",1,16
        "run",3,4,2,"R",1,32
        "thread",0,25,1,"[NULL]",4,15
        "thread",40,5,1,"[NULL]",1,16
        "thread",3,4,2,"[NULL]",1,32
        """))

  def test_interval_merge_overlapping_matches_sql(self):
    return DiffTestBlueprint(
        trace=DataPath('example_android_trace_30s.pb'),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE finished AS
        SELECT ts, dur, utid, state FROM thread_state WHERE dur >= 0;

        CREATE PERFETTO TABLE merged AS
        FROM finished
        |> INTERVAL MERGE OVERLAPPING PER utid, state
           AGGREGATE COUNT(*) AS n;

        CREATE PERFETTO TABLE expected AS
        WITH bounds AS (
          SELECT ts, utid, state, ts + dur AS ts_end FROM finished
        ),
        starts AS (
          SELECT *,
            ts > IFNULL(MAX(ts_end) OVER (
              PARTITION BY utid, state ORDER BY ts
              ROWS BETWEEN UNBOUNDED PRECEDING AND 1 PRECEDING), -1) AS is_start
          FROM bounds
        ),
        islands AS (
          SELECT *, SUM(is_start) OVER (
            PARTITION BY utid, state ORDER BY ts ROWS UNBOUNDED PRECEDING
          ) AS island
          FROM starts
        )
        SELECT MIN(ts) AS ts, MAX(ts_end) - MIN(ts) AS dur, utid, state,
          COUNT(*) AS n
        FROM islands GROUP BY utid, state, island;

        SELECT
          (SELECT COUNT(*) FROM merged) > 0 AS has_rows,
          (SELECT COUNT(*) FROM merged) < (SELECT COUNT(*) FROM finished)
            AS some_merged,
          (SELECT COUNT(*) FROM (SELECT * FROM merged EXCEPT
            SELECT * FROM expected)) AS extra,
          (SELECT COUNT(*) FROM (SELECT * FROM expected EXCEPT
            SELECT * FROM merged)) AS missing;
        """,
        out=Csv("""
        "has_rows","some_merged","extra","missing"
        1,1,0,0
        """))

  def test_interval_merge_overlapping_refuses_unfinished_rows(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        FROM (SELECT 5 AS ts, -1 AS dur)
        |> INTERVAL MERGE OVERLAPPING AGGREGATE COUNT(*) AS n;
        """,
        out=ExpectedError('ts or dur is below zero'))

  def test_tree_merge_paths_order_by_is_not_supported_yet(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        FROM (SELECT 0 AS id, NULL AS parent_id, 1 AS a)
        |> TREE MERGE PATHS BY a ORDER BY id AGGREGATE COUNT(*) AS n;
        """,
        out=ExpectedError(
            'TREE MERGE PATHS with ORDER BY is not supported yet'))

  # Must match intervals built with LEAD(ts), the last of each track staying
  # open. Counter tracks here run to thousands of rows, so lanes cross batches.
  def test_intervals_from_events_matches_lead(self):
    return DiffTestBlueprint(
        trace=DataPath('example_android_trace_30s.pb'),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE piped AS
        FROM (SELECT ts, track_id, value FROM counter)
        |> INTERVALS FROM EVENTS PER track_id KEEPING LAST OPEN;

        CREATE PERFETTO TABLE expected AS
        SELECT
          ts,
          track_id,
          value,
          ifnull(lead(ts) OVER (PARTITION BY track_id ORDER BY ts) - ts, -1)
            AS dur
        FROM counter;

        SELECT
          (SELECT count(*) FROM piped) AS piped_rows,
          (SELECT count(*) FROM expected) AS expected_rows,
          (
            SELECT max(n) FROM (SELECT count(*) AS n FROM counter GROUP BY track_id)
          ) AS largest_track,
          (
            SELECT count(*) FROM (
              SELECT ts, track_id, value, dur FROM piped
              EXCEPT
              SELECT ts, track_id, value, dur FROM expected
            )
          ) AS only_piped,
          (
            SELECT count(*) FROM (
              SELECT ts, track_id, value, dur FROM expected
              EXCEPT
              SELECT ts, track_id, value, dur FROM piped
            )
          ) AS only_expected;
        """,
        out=Csv("""
        "piped_rows","expected_rows","largest_track","only_piped","only_expected"
        15457,15457,4380,0,0
        """))

  # Each event lasts until the next in its lane, and the last stays open with
  # dur -1. An input dur is replaced where it is.
  def test_intervals_from_events_keeping_last_open(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE events AS
        SELECT 'a' AS state, 10 AS ts, 99 AS dur, 0 AS cpu
        UNION ALL SELECT 'b', 20, 99, 0
        UNION ALL SELECT 'c', 15, 99, 0
        UNION ALL SELECT 'x', 12, 99, 1
        UNION ALL SELECT 'y', 30, 99, 1
        UNION ALL SELECT 'z', 7, 99, NULL;

        FROM events
        |> INTERVALS FROM EVENTS PER cpu KEEPING LAST OPEN
        |> ORDER BY cpu, ts;
        """,
        out=Csv("""
        "state","ts","dur","cpu"
        "z",7,-1,"[NULL]"
        "a",10,5,0
        "c",15,5,0
        "b",20,-1,0
        "x",12,18,1
        "y",30,-1,1
        """))

  # Only the bare dur is replaced: an alias keeps every value it had, including
  # another name for the same column and a column dropped since.
  def test_intervals_from_events_aliases_keep_their_columns(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE events AS
        SELECT 10 AS ts, 99 AS dur, 'a' AS x
        UNION ALL SELECT 15, 98, 'b';

        FROM events
        |> SELECT ts, dur, dur AS original, x
        |> AS e
        |> DROP x
        |> INTERVALS FROM EVENTS KEEPING LAST OPEN
        |> SELECT ts, dur, e.dur AS old_dur, e.original, e.x
        |> ORDER BY ts;
        """,
        out=Csv("""
        "ts","dur","old_dur","original","x"
        10,5,99,99,"a"
        15,-1,98,98,"b"
        """))

  def test_intervals_from_events_two_durs_errors(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE events AS SELECT 10 AS ts, 99 AS dur, 1 AS x;
        FROM events
        |> RENAME x AS dur
        |> INTERVALS FROM EVENTS KEEPING LAST OPEN;
        """,
        out=ExpectedError(
            "INTERVALS FROM EVENTS: expected the input to have only one 'dur' "
            "for this stage to replace: it could be `events.dur` or "))

  # Around a full batch of 2048 rows, an event's interval must reach the first
  # event of the next batch.
  def test_intervals_from_events_batch_boundaries(self):
    sizes = [2047, 2048, 2049]
    tables = ''.join(f"""
        CREATE PERFETTO TABLE lane_{n} AS
        FROM (
          WITH RECURSIVE r(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM r
            WHERE i + 1 < {n})
          SELECT 2 * i AS ts FROM r
        )
        |> INTERVALS FROM EVENTS CLOSING LAST AT ({2 * n - 1});
        """ for n in sizes)
    selects = '\n        UNION ALL '.join(
        f"SELECT {n} AS n, (SELECT count(*) FROM lane_{n} WHERE dur = 2) "
        f"AS twos, (SELECT ts FROM lane_{n} WHERE dur = 1) AS last_ts"
        for n in sizes)
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query=f"""
        PERFETTO PRAGMA pipelines = 1;
        {tables}
        {selects};
        """,
        out=Csv("""
        "n","twos","last_ts"
        2047,2046,4092
        2048,2047,4094
        2049,2048,4096
        """))

  def test_intervals_from_events_negative_ts_errors(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        FROM (SELECT -1 AS ts)
        |> INTERVALS FROM EVENTS KEEPING LAST OPEN;
        """,
        out=ExpectedError(
            'INTERVALS FROM EVENTS: the input has a row whose ts or dur is '
            'below zero'))

  def test_intervals_from_events_non_integer_close_errors(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        FROM (SELECT 1 AS ts)
        |> INTERVALS FROM EVENTS CLOSING LAST AT (1.5);
        """,
        out=ExpectedError(
            'INTERVALS FROM EVENTS: expected an integer timestamp to close '
            'the last interval at'))

  def test_intervals_from_events_close_refuses_columns(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        FROM (SELECT 1 AS ts, 5 AS end_ts)
        |> INTERVALS FROM EVENTS CLOSING LAST AT (end_ts);
        """,
        out=ExpectedError(
            'INTERVALS FROM EVENTS: expected a constant to close the last '
            'interval at, not an expression which reads columns'))

  def test_intervals_from_events_stop_is_not_supported_yet(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        FROM (SELECT 0 AS ts, 1 AS cpu)
        |> INTERVALS FROM EVENTS PER cpu STOP (SELECT 5 AS ts, 1 AS cpu)
           KEEPING LAST OPEN;
        """,
        out=ExpectedError('INTERVALS FROM EVENTS: STOP is not supported yet'))

  # Must match SQL's LIMIT and OFFSET after an ORDER BY, which the LIMIT
  # keeps in front of it.
  def test_limit_matches_sql(self):
    return DiffTestBlueprint(
        trace=DataPath('chrome_input_with_frame_view.pftrace'),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE piped AS
        FROM (SELECT id, dur FROM slice)
        |> WHERE dur > 0
        |> ORDER BY dur DESC, id
        |> LIMIT 5 OFFSET 2
        |> SELECT id;

        CREATE PERFETTO TABLE expected AS
        SELECT id FROM slice WHERE dur > 0 ORDER BY dur DESC, id
        LIMIT 5 OFFSET 2;

        SELECT
          (SELECT group_concat(id) FROM piped)
            = (SELECT group_concat(id) FROM expected) AS same_order,
          (SELECT count(*) FROM piped) AS rows;
        """,
        out=Csv("""
        "same_order","rows"
        1,5
        """))

  # Must keep the rows SQL numbers 2 to 4 within each track, by a window
  # function, in the order they arrive.
  def test_limit_per_matches_sql(self):
    return DiffTestBlueprint(
        trace=DataPath('chrome_input_with_frame_view.pftrace'),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE piped AS
        FROM (SELECT id, track_id, dur FROM slice)
        |> WHERE dur > 0
        |> ORDER BY dur DESC, id
        |> LIMIT 3 OFFSET 1 PER track_id
        |> SELECT id;

        CREATE PERFETTO TABLE expected AS
        SELECT id FROM (
          SELECT id, dur, row_number() OVER (
            PARTITION BY track_id ORDER BY dur DESC, id) AS rn
          FROM slice WHERE dur > 0)
        WHERE rn BETWEEN 2 AND 4
        ORDER BY dur DESC, id;

        SELECT
          (SELECT group_concat(id) FROM piped)
            = (SELECT group_concat(id) FROM expected) AS same_order,
          (SELECT count(*) FROM piped) > 0 AS some_rows;
        """,
        out=Csv("""
        "same_order","some_rows"
        1,1
        """))

  # Groups agree on every PER column, nulls are one group, and rows keep their
  # order.
  def test_limit_per_groups(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        FROM (
          SELECT 1 AS a, 'x' AS b, 10 AS v
          UNION ALL SELECT 1, 'y', 11
          UNION ALL SELECT NULL, 'x', 12
          UNION ALL SELECT 1, 'x', 13
          UNION ALL SELECT NULL, 'x', 14
          UNION ALL SELECT 1, 'x', 15
          UNION ALL SELECT 1, 'y', 16)
        |> LIMIT 2 PER a, b;
        """,
        out=Csv("""
        "a","b","v"
        1,"x",10
        1,"y",11
        "[NULL]","x",12
        1,"x",13
        "[NULL]","x",14
        1,"y",16
        """))

  # After a join, an alias says which side's column PER reads.
  def test_limit_per_a_qualified_column(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE a AS
        SELECT 1 AS id, 7 AS g UNION ALL SELECT 2, 7 UNION ALL SELECT 3, 8;
        CREATE PERFETTO TABLE b AS
        SELECT 1 AS id, 5 AS g UNION ALL SELECT 2, 6 UNION ALL SELECT 3, 5;

        FROM a
        |> JOIN b USING (id)
        |> ORDER BY id
        |> LIMIT 1 PER b.g
        |> SELECT id, a.g AS a_g, b.g AS b_g;
        """,
        out=Csv("""
        "id","a_g","b_g"
        1,7,5
        2,7,6
        """))

  # A string is never a number: comparing the two is a mistake to report rather
  # than a filter which keeps no rows, or every row.
  def test_where_refuses_a_string_for_a_number_column(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 5 AS n, 'x' AS s;
        FROM t |> WHERE n = '5';
        """,
        out=ExpectedError(
            'expected a number to compare with a numeric column, but got a string'
        ))

  def test_where_refuses_an_order_against_a_string_for_a_number_column(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 5 AS n, 'x' AS s;
        FROM t |> WHERE n < 'a';
        """,
        out=ExpectedError(
            'expected a number to compare with a numeric column, but got a string'
        ))

  def test_where_refuses_a_number_for_a_string_column(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 5 AS n, 'x' AS s;
        FROM t |> WHERE s = 5;
        """,
        out=ExpectedError(
            'expected a string to compare with a string column, but got a number'
        ))

  def test_where_refuses_a_string_in_an_in_list_for_a_number_column(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 5 AS n, 'x' AS s;
        FROM t |> WHERE n IN (5, 'a');
        """,
        out=ExpectedError(
            'expected a number to compare with a numeric column, but got a string'
        ))

  # The type of a SQL source's column is only known once it has run.
  def test_where_refuses_a_string_for_a_number_column_of_sql(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        FROM (SELECT 5 AS n) |> WHERE n = '5';
        """,
        out=ExpectedError(
            'expected a number to compare with a numeric column, but got a string'
        ))

  def test_where_refuses_a_string_for_a_computed_number(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 5 AS n, 'x' AS s;
        FROM t |> EXTEND n + 1 AS m |> WHERE m = 'a';
        """,
        out=ExpectedError(
            'expected a number to compare with a numeric column, but got a string'
        ))

  # A condition on an indexed column must not be answered by searching instead.
  def test_where_refuses_a_string_for_an_indexed_number_column(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 5 AS n, 'x' AS s;
        CREATE PERFETTO INDEX t_n ON t(n);
        FROM t |> WHERE n = '5' AND s = 'x';
        """,
        out=ExpectedError(
            'expected a number to compare with a numeric column, but got a string'
        ))

  # What a comparison with a literal of the column's kind does is unchanged, as
  # are GLOB and IS NULL, which do not compare values.
  def test_where_keeps_conditions_of_the_column_kind(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
        SELECT 5 AS n, 'x' AS s UNION ALL SELECT 7, NULL;
        CREATE PERFETTO TABLE a AS FROM t |> WHERE n = 5 AND s = 'x';
        CREATE PERFETTO TABLE b AS FROM t |> WHERE n > 5.5;
        CREATE PERFETTO TABLE c AS FROM t |> WHERE s GLOB 'x*';
        CREATE PERFETTO TABLE d AS FROM t |> WHERE s IS NULL;
        SELECT
          (SELECT count(*) FROM a) AS a,
          (SELECT count(*) FROM b) AS b,
          (SELECT count(*) FROM c) AS c,
          (SELECT count(*) FROM d) AS d;
        """,
        out=Csv("""
        "a","b","c","d"
        1,1,1,1
        """))

  # Must match SQL's WHERE and DISTINCT, including comparing an integer
  # column with a fraction.
  def test_where_and_distinct_match_sql(self):
    return DiffTestBlueprint(
        trace=DataPath('chrome_input_with_frame_view.pftrace'),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE piped AS
        FROM (SELECT track_id, depth, dur FROM slice)
        |> WHERE dur > 999.5 AND depth <= 2
        |> SELECT track_id, depth
        |> DISTINCT;

        CREATE PERFETTO TABLE expected AS
        SELECT DISTINCT track_id, depth FROM slice
        WHERE dur > 999.5 AND depth <= 2;

        SELECT
          (SELECT count(*) FROM piped) AS rows,
          (SELECT count(*) FROM expected) AS expected_rows,
          (SELECT count(*) FROM (
            SELECT * FROM piped EXCEPT SELECT * FROM expected))
          + (SELECT count(*) FROM (
            SELECT * FROM expected EXCEPT SELECT * FROM piped)) AS mismatches;
        """,
        out=Csv("""
        "rows","expected_rows","mismatches"
        126,126,0
        """))

  # Must match SQL's REGEXP, which matches part of a string unless anchored.
  def test_where_regexp_matches_sql(self):
    return DiffTestBlueprint(
        trace=DataPath('chrome_input_with_frame_view.pftrace'),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE piped AS
        FROM (SELECT id, name FROM slice)
        |> WHERE name REGEXP 'Pipeline' AND name REGEXP '(Swap|line)$'
        |> SELECT id;

        CREATE PERFETTO TABLE expected AS
        SELECT id FROM slice
        WHERE name REGEXP 'Pipeline' AND name REGEXP '(Swap|line)$';

        SELECT
          (SELECT count(*) FROM piped) AS rows,
          (SELECT count(*) FROM expected) AS expected_rows,
          (SELECT count(*) FROM (
            SELECT * FROM piped EXCEPT SELECT * FROM expected))
          + (SELECT count(*) FROM (
            SELECT * FROM expected EXCEPT SELECT * FROM piped)) AS mismatches;
        """,
        out=Csv("""
        "rows","expected_rows","mismatches"
        10151,10151,0
        """))

  # Must match SQL's WHERE on strings, GLOB, IN and IS NOT NULL.
  def test_where_strings_match_sql(self):
    return DiffTestBlueprint(
        trace=DataPath('chrome_input_with_frame_view.pftrace'),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE piped AS
        FROM (SELECT id, name, category, depth FROM slice)
        |> WHERE name GLOB 'Graphics.*' AND name != 'Graphics.Pipeline'
            AND category IS NOT NULL AND depth IN (0, 1)
        |> SELECT id;
        CREATE PERFETTO TABLE piped_in AS
        FROM (SELECT id, name FROM slice)
        |> WHERE name IN ('PipelineReporter', 'LatencyInfo.Flow', 'absent')
        |> SELECT id;

        CREATE PERFETTO TABLE expected AS
        SELECT id FROM slice
        WHERE name GLOB 'Graphics.*' AND name != 'Graphics.Pipeline'
          AND category IS NOT NULL AND depth IN (0, 1);
        CREATE PERFETTO TABLE expected_in AS
        SELECT id FROM slice
        WHERE name IN ('PipelineReporter', 'LatencyInfo.Flow', 'absent');

        SELECT
          (SELECT count(*) FROM piped) AS rows,
          (SELECT count(*) FROM expected) AS expected_rows,
          (SELECT count(*) FROM piped_in) AS in_rows,
          (SELECT count(*) FROM expected_in) AS expected_in_rows,
          (SELECT count(*) FROM (
            SELECT * FROM piped EXCEPT SELECT * FROM expected))
          + (SELECT count(*) FROM (
            SELECT * FROM expected EXCEPT SELECT * FROM piped))
          + (SELECT count(*) FROM (
            SELECT * FROM piped_in EXCEPT SELECT * FROM expected_in))
          + (SELECT count(*) FROM (
            SELECT * FROM expected_in EXCEPT SELECT * FROM piped_in))
            AS mismatches;
        """,
        out=Csv("""
        "rows","expected_rows","in_rows","expected_in_rows","mismatches"
        36,36,4537,4537,0
        """))

  # A WHERE on a table searches its sorted columns, looks up an index, or
  # reads nothing when no row can match: each must match SQL.
  def test_where_searches_match_sql(self):
    return DiffTestBlueprint(
        trace=DataPath('chrome_input_with_frame_view.pftrace'),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE s AS SELECT id, ts, dur, track_id, name FROM slice;
        CREATE PERFETTO INDEX s_track ON s(track_id);

        CREATE PERFETTO TABLE p_id AS FROM s |> WHERE id = 500 |> SELECT id;
        CREATE PERFETTO TABLE p_ts AS
        FROM s |> WHERE ts >= 1035866000000000 AND ts < 1035867000000000 AND dur > 0
        |> SELECT id;
        CREATE PERFETTO TABLE p_track AS FROM s |> WHERE track_id = 7 AND dur > 1000 |> SELECT id;
        CREATE PERFETTO TABLE p_none AS FROM s |> WHERE name = 'absent' AND dur > 0 |> SELECT id;

        CREATE PERFETTO TABLE e_id AS SELECT id FROM s WHERE id = 500;
        CREATE PERFETTO TABLE e_ts AS SELECT id FROM s
        WHERE ts >= 1035866000000000 AND ts < 1035867000000000 AND dur > 0;
        CREATE PERFETTO TABLE e_track AS SELECT id FROM s WHERE track_id = 7 AND dur > 1000;
        CREATE PERFETTO TABLE e_none AS SELECT id FROM s WHERE name = 'absent' AND dur > 0;

        SELECT
          (SELECT count(*) FROM p_id) AS id_rows,
          (SELECT count(*) FROM p_ts) AS ts_rows,
          (SELECT count(*) FROM p_track) AS track_rows,
          (SELECT count(*) FROM p_none) AS none_rows,
          (SELECT count(*) FROM (SELECT * FROM p_id EXCEPT SELECT * FROM e_id))
          + (SELECT count(*) FROM (SELECT * FROM e_id EXCEPT SELECT * FROM p_id))
          + (SELECT count(*) FROM (SELECT * FROM p_ts EXCEPT SELECT * FROM e_ts))
          + (SELECT count(*) FROM (SELECT * FROM e_ts EXCEPT SELECT * FROM p_ts))
          + (SELECT count(*) FROM (SELECT * FROM p_track EXCEPT SELECT * FROM e_track))
          + (SELECT count(*) FROM (SELECT * FROM e_track EXCEPT SELECT * FROM p_track))
          + (SELECT count(*) FROM (SELECT * FROM p_none EXCEPT SELECT * FROM e_none))
          + (SELECT count(*) FROM (SELECT * FROM e_none EXCEPT SELECT * FROM p_none))
            AS mismatches,
          (SELECT count(*) FROM e_ts) AS expected_ts_rows,
          (SELECT count(*) FROM e_track) AS expected_track_rows;
        """,
        out=Csv("""
        "id_rows","ts_rows","track_rows","none_rows","mismatches","expected_ts_rows","expected_track_rows"
        1,11815,26670,0,0,11815,26670
        """))

  # Conditions other than a column tested against literals: each must keep the
  # rows SQL's WHERE keeps.
  def test_where_any_condition_matches_sql(self):
    conditions = [
        "a > 2 OR b > 2",
        "NOT a > 2",
        "NOT (a > 2 OR b > 2)",
        "(a > 2 AND b IS NULL) OR (a IS NULL AND b > 2)",
        "a > 1 AND (b = 2 OR b = 5)",
        "a < b",
        "a + b > 5",
        "3 < a",
        "a IN (3, NULL)",
        "a NOT IN (3, NULL)",
        "a IN (NULL)",
        "b IN (2, 4) OR a IN (5)",
        "a != NULL OR b = 2",
        "a BETWEEN b AND 5",
        "a NOT BETWEEN 2 AND 4",
        "s NOT GLOB 'f*'",
        "s GLOB 'f*' OR s IS NULL",
        "s REGEXP '^f' OR a = 5",
        "s NOT REGEXP 'a'",
        "(a + b) IS NULL",
        "a",
        "NOT a - 3",
        "d",
        "d > 1.5 OR a = 1",
        "a < d OR b = d",
        "a != 0 AND 10 / a > 2",
        "NOT FALSE AND a > 2",
        "a IN (1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18) "
        "AND b IS NOT NULL",
    ]
    tables = "\n".join(f"""
        CREATE PERFETTO TABLE p{i} AS FROM t |> WHERE {c} |> SELECT id;
        CREATE PERFETTO TABLE e{i} AS SELECT id FROM t WHERE {c};"""
                       for i, c in enumerate(conditions))
    counts = " + ".join(
        f"(SELECT count(*) FROM p{i})" for i in range(len(conditions)))
    mismatches = " + ".join(
        f"(SELECT count(*) FROM (SELECT * FROM p{i} EXCEPT SELECT * FROM e{i}))"
        f" + (SELECT count(*) FROM (SELECT * FROM e{i} EXCEPT SELECT * FROM p{i}))"
        for i in range(len(conditions)))
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query=f"""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
        SELECT 0 AS id, 1 AS a, NULL AS b, 0.5 AS d, 'foo' AS s
        UNION ALL SELECT 1, NULL, 2, 2.0, 'bar'
        UNION ALL SELECT 2, 3, NULL, NULL, NULL
        UNION ALL SELECT 3, NULL, 4, 0.0, 'fig'
        UNION ALL SELECT 4, 5, 5, -1.5, 'baz'
        UNION ALL SELECT 5, 3, 1, 3.0, NULL
        UNION ALL SELECT 6, 0, 0, NULL, 'f';
        {tables}

        SELECT {counts} AS kept, {mismatches} AS mismatches;
        """,
        out=Csv("""
        "kept","mismatches"
        64,0
        """))

  # The conditions a search answers and those it cannot, together, on a table
  # with an index, a sorted column and many rows.
  def test_where_any_condition_on_a_table_matches_sql(self):
    return DiffTestBlueprint(
        trace=DataPath('chrome_input_with_frame_view.pftrace'),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE s AS SELECT id, ts, dur, track_id, depth, name FROM slice;
        CREATE PERFETTO INDEX s_track ON s(track_id);

        CREATE PERFETTO TABLE p_or AS
        FROM s |> WHERE track_id = 7 AND (dur > 1000 OR depth = 0) |> SELECT id;
        CREATE PERFETTO TABLE p_ts AS
        FROM s |> WHERE ts >= 1035866000000000 AND NOT (depth > 1 OR dur < 100)
        |> SELECT id;
        CREATE PERFETTO TABLE p_names AS
        FROM s |> WHERE name GLOB 'Graphics*' OR name IN ('PipelineReporter', 'x')
        |> SELECT id;

        CREATE PERFETTO TABLE e_or AS
        SELECT id FROM s WHERE track_id = 7 AND (dur > 1000 OR depth = 0);
        CREATE PERFETTO TABLE e_ts AS SELECT id FROM s
        WHERE ts >= 1035866000000000 AND NOT (depth > 1 OR dur < 100);
        CREATE PERFETTO TABLE e_names AS SELECT id FROM s
        WHERE name GLOB 'Graphics*' OR name IN ('PipelineReporter', 'x');

        SELECT
          (SELECT count(*) FROM p_or) AS or_rows,
          (SELECT count(*) FROM p_ts) AS ts_rows,
          (SELECT count(*) FROM p_names) AS name_rows,
          (SELECT count(*) FROM (SELECT * FROM p_or EXCEPT SELECT * FROM e_or))
          + (SELECT count(*) FROM (SELECT * FROM e_or EXCEPT SELECT * FROM p_or))
          + (SELECT count(*) FROM (SELECT * FROM p_ts EXCEPT SELECT * FROM e_ts))
          + (SELECT count(*) FROM (SELECT * FROM e_ts EXCEPT SELECT * FROM p_ts))
          + (SELECT count(*) FROM (SELECT * FROM p_names EXCEPT SELECT * FROM e_names))
          + (SELECT count(*) FROM (SELECT * FROM e_names EXCEPT SELECT * FROM p_names))
            AS mismatches;
        """,
        out=Csv("""
        "or_rows","ts_rows","name_rows","mismatches"
        26781,37350,11462,0
        """))

  def test_where_refuses_a_bare_string(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 'a' AS s;
        FROM t |> WHERE s;
        """,
        out=ExpectedError('expected numbers, not strings, as conditions'))

  # DISTINCT compares the columns a bare name finds, so two rows of `a`
  # meeting `b` over one region give one row.
  def test_distinct_after_intersection(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE a AS
        SELECT 0 AS ts, 10 AS dur, 1 AS k
        UNION ALL SELECT 1, 10, 1;
        CREATE PERFETTO TABLE b AS SELECT 5 AS ts, 2 AS dur;

        INTERVAL INTERSECTION OF (a AS x, b AS y)
        |> DISTINCT
        |> SELECT ts, dur, x.k;
        """,
        out=Csv("""
        "ts","dur","k"
        5,2,1
        """))

  # A column DISTINCT does not compare has no one value per row, so it is
  # gone from the aliases too.
  def test_distinct_drops_columns_it_does_not_compare(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 1 AS x, 2 AS y;

        FROM t AS t |> DROP x |> DISTINCT |> SELECT t.x;
        """,
        out=ExpectedError("no such column: 't.x'"))

  def test_a_pipeline_needs_the_pragma(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        FROM (SELECT 1 AS id, NULL AS parent_id)
        |> TREE ACCUMULATE UP SUM(id) AS total;
        """,
        out=ExpectedError('Pipelines are not enabled'))

  def test_the_pragma_admits_a_pipeline(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        FROM (SELECT 1 AS id, NULL AS parent_id, 7 AS self)
        |> TREE ACCUMULATE UP SUM(self) AS total;
        """,
        out=Csv("""
        "id","parent_id","self","total"
        1,"[NULL]",7,7
        """))

  def test_the_pragma_can_be_turned_back_off(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        PERFETTO PRAGMA pipelines = 0;
        FROM (SELECT 1 AS id, NULL AS parent_id)
        |> TREE ACCUMULATE UP SUM(id) AS total;
        """,
        out=ExpectedError('Pipelines are not enabled'))

  def test_an_unknown_pragma_says_so(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA nonsense = 1;
        """,
        out=ExpectedError("there is no setting 'nonsense'"))

  def test_a_pragma_takes_a_whole_number(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 'yes';
        """,
        out=ExpectedError('expected a whole number'))

  # The region carries its own bounds, and each operand's row comes along
  # under the name it was given.
  def test_interval_intersection_of_two_tables(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE a AS
        SELECT 0 AS ts, 30 AS dur, 7 AS freq
        UNION ALL SELECT 40, 10, 8;

        CREATE PERFETTO TABLE b AS
        SELECT 10 AS ts, 10 AS dur, 1 AS state
        UNION ALL SELECT 35, 10, 2;

        INTERVAL INTERSECTION OF (a AS x, b AS y)
        |> SELECT ts, dur, x.freq, y.state;
        """,
        out=Csv("""
        "ts","dur","freq","state"
        10,10,7,1
        40,5,8,2
        """))

  # An operand's own columns are still readable through its name, so a caller
  # which needs the whole interval rather than the region can have it.
  def test_interval_intersection_keeps_the_operand_bounds(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE a AS SELECT 0 AS ts, 30 AS dur;
        CREATE PERFETTO TABLE b AS SELECT 10 AS ts, 100 AS dur;

        INTERVAL INTERSECTION OF (a AS x, b AS y)
        |> SELECT ts, dur, x.ts AS x_ts, x.dur AS x_dur, y.ts AS y_ts;
        """,
        out=Csv("""
        "ts","dur","x_ts","x_dur","y_ts"
        10,20,0,30,10
        """))

  # A star gives the region's ts and dur, not each operand's.
  def test_interval_intersection_star_is_the_region(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE a AS SELECT 0 AS ts, 30 AS dur, 7 AS freq;
        CREATE PERFETTO TABLE b AS SELECT 10 AS ts, 100 AS dur, 1 AS state;

        INTERVAL INTERSECTION OF (a AS x, b AS y) |> SELECT *;
        """,
        out=Csv("""
        "ts","dur","freq","state"
        10,20,7,1
        """))

  def test_interval_intersection_without_a_stage_is_the_region(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE a AS SELECT 0 AS ts, 30 AS dur, 7 AS freq;
        CREATE PERFETTO TABLE b AS SELECT 10 AS ts, 100 AS dur, 1 AS state;

        INTERVAL INTERSECTION OF (a AS x, b AS y);
        """,
        out=Csv("""
        "ts","dur","freq","state"
        10,20,7,1
        """))

  def test_interval_intersection_operand_columns_by_bare_name(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE a AS SELECT 0 AS ts, 30 AS dur, 7 AS freq;
        CREATE PERFETTO TABLE b AS SELECT 10 AS ts, 100 AS dur, 1 AS state;

        INTERVAL INTERSECTION OF (a AS x, b AS y)
        |> SELECT ts, dur, freq, state, x.freq AS x_freq;
        """,
        out=Csv("""
        "ts","dur","freq","state","x_freq"
        10,20,7,1,7
        """))

  def test_interval_intersection_new_alias_is_the_region(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE a AS SELECT 0 AS ts, 30 AS dur, 7 AS freq;
        CREATE PERFETTO TABLE b AS SELECT 10 AS ts, 100 AS dur, 1 AS state;

        INTERVAL INTERSECTION OF (a AS x, b AS y)
        |> AS u
        |> SELECT u.ts, u.dur, u.freq;
        """,
        out=Csv("""
        "ts","dur","freq"
        10,20,7
        """))

  # A later operand's copy of a PER column is reached through its alias.
  def test_interval_intersection_per_column_of_a_later_operand(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE a AS SELECT 0 AS ts, 30 AS dur, 2 AS cpu;
        CREATE PERFETTO TABLE b AS SELECT 10 AS ts, 100 AS dur, 2 AS cpu;

        INTERVAL INTERSECTION OF (a AS x, b AS y) PER cpu
        |> SELECT *, y.cpu AS y_cpu;
        """,
        out=Csv("""
        "ts","dur","cpu","y_cpu"
        10,20,2,2
        """))

  # PER names a column of every operand, not of one.
  def test_interval_intersection_refuses_a_qualified_per_column(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE a AS SELECT 0 AS ts, 30 AS dur, 2 AS cpu;
        CREATE PERFETTO TABLE b AS SELECT 10 AS ts, 100 AS dur, 2 AS cpu;

        INTERVAL INTERSECTION OF (a AS x, b AS y) PER x.cpu;
        """,
        out=ExpectedError('a PER column without an alias'))

  def test_interval_intersection_shared_column_is_ambiguous(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE a AS SELECT 0 AS ts, 30 AS dur, 7 AS n;
        CREATE PERFETTO TABLE b AS SELECT 10 AS ts, 100 AS dur, 1 AS n;

        INTERVAL INTERSECTION OF (a AS x, b AS y) |> SELECT n;
        """,
        out=ExpectedError("column 'n' is ambiguous"))

  # PER confines regions to rows which agree on the columns named, and those
  # columns come out under their bare names.
  def test_interval_intersection_per_a_key(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE a AS
        SELECT 0 AS ts, 30 AS dur, 1 AS cpu
        UNION ALL SELECT 0, 30, 2;

        CREATE PERFETTO TABLE b AS
        SELECT 10 AS ts, 10 AS dur, 2 AS cpu
        UNION ALL SELECT 10, 10, 3;

        INTERVAL INTERSECTION OF (a AS x, b AS y) PER cpu
        |> SELECT ts, dur, cpu;
        """,
        out=Csv("""
        "ts","dur","cpu"
        10,10,2
        """))

  # Rows holding no value in a PER column agree on it, as they would under
  # GROUP BY, which is what the macro this replaces does.
  def test_interval_intersection_per_an_absent_key(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE a AS
        SELECT 0 AS ts, 30 AS dur, 1 AS cpu, 'one' AS name
        UNION ALL SELECT 0, 30, NULL, 'two';

        CREATE PERFETTO TABLE b AS
        SELECT 10 AS ts, 10 AS dur, 1 AS cpu
        UNION ALL SELECT 10, 10, NULL;

        CREATE PERFETTO TABLE met AS
        INTERVAL INTERSECTION OF (a AS x, b AS y) PER cpu
        |> SELECT ts, dur, cpu, x.name;

        SELECT ts, dur, cpu, name FROM met ORDER BY name;
        """,
        out=Csv("""
        "ts","dur","cpu","name"
        10,10,1,"one"
        10,10,"[NULL]","two"
        """))

  # -0.0 and 0.0 are the same key, as they are under GROUP BY.
  def test_interval_intersection_per_a_negative_zero_key(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE a AS
        SELECT 0 AS ts, 10 AS dur, 0.0 AS k, 'pos' AS name
        UNION ALL SELECT 0, 10, -0.0, 'neg';

        CREATE PERFETTO TABLE b AS SELECT 0 AS ts, 10 AS dur, 0.0 AS k;

        CREATE PERFETTO TABLE met AS
        INTERVAL INTERSECTION OF (a AS x, b AS y) PER k
        |> SELECT ts, dur, x.name;

        SELECT ts, dur, name FROM met ORDER BY name;
        """,
        out=Csv("""
        "ts","dur","name"
        0,10,"neg"
        0,10,"pos"
        """))

  # A row with no duration has no bounds, so it covers nothing; the last row
  # of a table built with `lead(ts) - ts` is usually one of these.
  def test_interval_intersection_skips_a_row_without_bounds(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE a AS
        SELECT 0 AS ts, 10 AS dur, 1 AS n
        UNION ALL SELECT 10, NULL, 2
        UNION ALL SELECT NULL, 10, 3;

        CREATE PERFETTO TABLE b AS SELECT 0 AS ts, 100 AS dur;

        INTERVAL INTERSECTION OF (a AS x, b AS y) |> SELECT ts, dur, x.n;
        """,
        out=Csv("""
        "ts","dur","n"
        0,10,1
        """))

  # Two intervals meet over the instants they share, so touching end to start
  # is no meeting at all.
  def test_interval_intersection_touching_is_no_meeting(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE a AS SELECT 0 AS ts, 10 AS dur;
        CREATE PERFETTO TABLE b AS SELECT 10 AS ts, 10 AS dur;

        INTERVAL INTERSECTION OF (a AS x, b AS y) |> SELECT ts, dur;
        """,
        out=Csv("""
        "ts","dur"
        """))

  # A row of no width is a point: it meets an interval holding the instant it
  # sits at, and the interval's end is not such an instant.
  def test_interval_intersection_point_positions(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        #        5    10   15   19   20   25
        # o:          [--------------)
        # p:     .    .    .    .    .    .
        # res:        x    x    x
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE o AS SELECT 10 AS ts, 10 AS dur;

        CREATE PERFETTO TABLE p AS
        SELECT 5 AS ts, 0 AS dur
        UNION ALL SELECT 10, 0
        UNION ALL SELECT 15, 0
        UNION ALL SELECT 19, 0
        UNION ALL SELECT 20, 0
        UNION ALL SELECT 25, 0;

        CREATE PERFETTO TABLE met AS
        INTERVAL INTERSECTION OF (p AS x, o AS y) |> SELECT ts, dur;

        SELECT ts, dur FROM met ORDER BY ts;
        """,
        out=Csv("""
        "ts","dur"
        10,0
        15,0
        19,0
        """))

  # Narrowing an interval down to a point keeps the point, and a point which
  # no longer meets anything takes the region with it.
  def test_interval_intersection_through_three_tables(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE a AS SELECT 0 AS ts, 100 AS dur;
        CREATE PERFETTO TABLE b AS SELECT 20 AS ts, 10 AS dur;
        CREATE PERFETTO TABLE c AS
        SELECT 25 AS ts, 0 AS dur UNION ALL SELECT 60, 0;

        INTERVAL INTERSECTION OF (a AS x, b AS y, c AS z)
        |> SELECT ts, dur;
        """,
        out=Csv("""
        "ts","dur"
        25,0
        """))

  # A duration which never ends is refused rather than read as a span.
  def test_interval_intersection_refuses_a_negative_duration(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE a AS SELECT 0 AS ts, 10 AS dur;
        CREATE PERFETTO TABLE b AS SELECT 5 AS ts, -1 AS dur;

        INTERVAL INTERSECTION OF (a AS x, b AS y) |> SELECT ts, dur;
        """,
        out=ExpectedError('ts or dur is below zero'))

  def test_interval_intersection_refuses_an_overflowing_end(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE a AS SELECT 9223372036854775800 AS ts, 100 AS dur;
        CREATE PERFETTO TABLE b AS SELECT 0 AS ts, 10 AS dur;

        INTERVAL INTERSECTION OF (a AS x, b AS y) |> SELECT ts, dur;
        """,
        out=ExpectedError('integer overflow'))

  def test_interval_intersection_needs_the_pragma(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        CREATE PERFETTO TABLE a AS SELECT 0 AS ts, 10 AS dur;
        CREATE PERFETTO TABLE b AS SELECT 5 AS ts, 10 AS dur;

        INTERVAL INTERSECTION OF (a AS x, b AS y) |> SELECT ts, dur;
        """,
        out=ExpectedError('Pipelines are not enabled'))

  # Must match the macro, which this is meant to replace.
  def test_interval_intersection_matches_the_macro(self):
    return DiffTestBlueprint(
        trace=DataPath('android_postboot_unlock.pftrace'),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        INCLUDE PERFETTO MODULE intervals.intersect;

        CREATE PERFETTO TABLE running AS
        SELECT id, ts, dur, cpu FROM sched WHERE dur > 0;

        CREATE PERFETTO TABLE freq AS
        SELECT * FROM (
          SELECT
            c.id,
            c.ts,
            lead(c.ts) OVER (PARTITION BY t.cpu ORDER BY c.ts) - c.ts AS dur,
            t.cpu,
            cast_int!(c.value) AS freq
          FROM counter c
          JOIN cpu_counter_track t ON c.track_id = t.id
          WHERE t.name = 'cpufreq'
        ) WHERE dur > 0;

        CREATE PERFETTO TABLE piped AS
        INTERVAL INTERSECTION OF (running AS r, freq AS f) PER cpu
        |> SELECT ts, dur, cpu, r.id AS sched_id, f.freq;

        CREATE PERFETTO TABLE macroed AS
        SELECT ii.ts, ii.dur, ii.cpu, r.id AS sched_id, f.freq
        FROM _interval_intersect!((running, freq), (cpu)) ii
        JOIN running r ON r.id = ii.id_0
        JOIN freq f ON f.id = ii.id_1;

        SELECT
          (SELECT count(*) FROM piped) AS rows,
          (
            SELECT count(*) FROM (
              SELECT * FROM piped EXCEPT SELECT * FROM macroed
              UNION ALL
              SELECT * FROM macroed EXCEPT SELECT * FROM piped
            )
          ) AS mismatches;
        """,
        out=Csv("""
        "rows","mismatches"
        45728,0
        """))

  # A SQL source asked for fewer columns still runs, whether it is read by a
  # tree fold or an intersection.
  def test_pruned_sql_sources_run(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE folded AS
        FROM (
          SELECT 0 AS id, NULL AS parent_id, 5 AS self, 'root' AS name
          UNION ALL SELECT 1, 0, 7, 'a'
        ) AS t
        |> TREE ACCUMULATE UP SUM(self) AS total
        |> SELECT id, total;

        CREATE PERFETTO TABLE regions AS
        INTERVAL INTERSECTION OF (
          (SELECT 0 AS ts, 30 AS dur, 7 AS freq, 'x' AS unused) AS a,
          (SELECT 10 AS ts, 100 AS dur, 1 AS state) AS b
        )
        |> SELECT ts, dur, a.freq;

        SELECT
          (SELECT group_concat(id || ':' || total) FROM (SELECT * FROM folded ORDER BY id))
            AS folded,
          (SELECT group_concat(ts || ':' || dur || ':' || freq) FROM regions)
            AS regions;
        """,
        out=Csv("""
        "folded","regions"
        "0:12,1:7","10:20:7"
        """))

  # The select-like stages only change which columns the row has and what
  # they are called; the values follow the columns they name.
  def test_select_like_stages(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE tree AS
        SELECT 0 AS id, NULL AS parent_id, 'root' AS name, 10 AS self
        UNION ALL SELECT 1, 0, 'a', 20
        UNION ALL SELECT 2, 0, 'b', 30;

        CREATE PERFETTO TABLE shaped AS
        FROM tree AS t
        |> TREE ACCUMULATE UP SUM(self) AS total
        |> DROP self
        |> RENAME total AS subtree
        |> EXTEND t.self AS own
        |> SET name = t.name
        |> AS s
        |> SELECT s.* EXCEPT (parent_id) REPLACE (own AS id);

        SELECT * FROM shaped ORDER BY name;
        """,
        out=Csv("""
        "id","name","subtree","own"
        20,"a",20,20
        30,"b",30,30
        10,"root",60,10
        """))

  # Stages naming bare columns see the region's ts and dur, not an operand's.
  def test_select_like_stages_after_intersection(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE a AS SELECT 0 AS ts, 30 AS dur, 7 AS freq;
        CREATE PERFETTO TABLE b AS SELECT 10 AS ts, 100 AS dur, 1 AS state;

        INTERVAL INTERSECTION OF (a AS x, b AS y)
        |> RENAME ts AS start
        |> EXTEND x.ts AS x_start
        |> SELECT start, dur, x_start, y.state;
        """,
        out=Csv("""
        "start","dur","x_start","state"
        10,20,0,1
        """))

  # Rows which never overlap within a cpu, filled over the trace, tile the
  # trace exactly on every cpu.
  def test_interval_fill_gaps_tiles_the_trace(self):
    return DiffTestBlueprint(
        trace=DataPath('android_boot.pftrace'),
        query="""
        PERFETTO PRAGMA pipelines = 1;

        CREATE PERFETTO TABLE sched_rows AS
        SELECT ts, dur, cpu, utid FROM sched WHERE dur > 0 AND utid != 0;

        CREATE PERFETTO TABLE piped AS
        FROM sched_rows
        |> INTERVAL FILL GAPS WITH (
             SELECT trace_start() AS ts, trace_dur() AS dur
           ) PER cpu;

        SELECT
          (SELECT count(*) FROM piped WHERE utid IS NULL) AS fillers,
          (
            SELECT count(*) FROM (
              SELECT cpu FROM piped GROUP BY cpu HAVING sum(dur) != trace_dur()
            )
          ) AS untiled_cpus,
          (
            SELECT count(*) FROM (
              SELECT
                ts + dur > lead(ts) OVER (PARTITION BY cpu ORDER BY ts)
                  AS overlaps
              FROM piped
            )
            WHERE overlaps
          ) AS overlaps;
        """,
        out=Csv("""
        "fillers","untiled_cpus","overlaps"
        76331,0,0
        """))

  # Without PER, a filler takes the background's columns by name and its own
  # bounds.
  def test_interval_fill_gaps_takes_the_background_by_name(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE spans AS
        SELECT 2 AS ts, 3 AS dur, 'run' AS state
        UNION ALL SELECT 6, 1, 'run';

        FROM spans
        |> INTERVAL FILL GAPS WITH (SELECT 0 AS ts, 10 AS dur, 'idle' AS state)
        |> ORDER BY ts;
        """,
        out=Csv("""
        "ts","dur","state"
        0,2,"idle"
        2,3,"run"
        5,1,"idle"
        6,1,"run"
        7,3,"idle"
        """))

  # A background without the PER columns fills every lane of the input, and a
  # filler takes its lane's PER values.
  def test_interval_fill_gaps_shares_the_background_across_lanes(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE spans AS
        SELECT 2 AS ts, 3 AS dur, 0 AS cpu, 'run' AS state
        UNION ALL SELECT 1, 2, 1, 'sleep';

        FROM spans
        |> INTERVAL FILL GAPS WITH (SELECT 0 AS ts, 10 AS dur) PER cpu
        |> ORDER BY cpu, ts;
        """,
        out=Csv("""
        "ts","dur","cpu","state"
        0,2,0,"[NULL]"
        2,3,0,"run"
        5,5,0,"[NULL]"
        0,1,1,"[NULL]"
        1,2,1,"sleep"
        3,7,1,"[NULL]"
        """))

  # A background with the PER columns names the lanes: one without input is
  # filled whole, and input in a lane it does not name fills nothing.
  def test_interval_fill_gaps_background_names_the_lanes(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE spans AS
        SELECT 2 AS ts, 3 AS dur, 0 AS cpu, 'run' AS state
        UNION ALL SELECT 1, 2, 1, 'sleep';
        CREATE PERFETTO TABLE lanes AS
        SELECT 0 AS ts, 10 AS dur, 0 AS cpu, 'idle' AS state
        UNION ALL SELECT 0, 4, 2, 'off';

        FROM spans
        |> INTERVAL FILL GAPS WITH lanes PER cpu
        |> ORDER BY cpu, ts;
        """,
        out=Csv("""
        "ts","dur","cpu","state"
        0,2,0,"idle"
        2,3,0,"run"
        5,5,0,"idle"
        1,2,1,"sleep"
        0,4,2,"off"
        """))

  # A filler has its lane's PER value even in a column only its alias reaches.
  def test_interval_fill_gaps_per_a_qualified_column(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE a AS SELECT 2 AS ts, 9 AS dur, 4 AS cpu;
        CREATE PERFETTO TABLE b AS SELECT 0 AS ts, 5 AS dur, 4 AS cpu;

        INTERVAL INTERSECTION OF (a AS x, b AS y) PER cpu
        |> INTERVAL FILL GAPS WITH (SELECT 0 AS ts, 10 AS dur, 4 AS cpu)
           PER y.cpu
        |> SELECT ts, dur, y.cpu AS cpu
        |> ORDER BY ts;
        """,
        out=Csv("""
        "ts","dur","cpu"
        0,2,4
        2,3,4
        5,5,4
        """))

  # Without input, the background is filled whole.
  def test_interval_fill_gaps_without_input(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE spans AS
        SELECT 0 AS ts, 0 AS dur, 'run' AS state WHERE 0;

        FROM spans
        |> INTERVAL FILL GAPS WITH (SELECT 0 AS ts, 4 AS dur, 'idle' AS state);
        """,
        out=Csv("""
        "ts","dur","state"
        0,4,"idle"
        """))

  # Overlapping input covers its union, and a row with a null ts covers
  # nothing.
  def test_interval_fill_gaps_coverage(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE spans AS
        SELECT 2 AS ts, 3 AS dur, 1 AS id
        UNION ALL SELECT 4, 3, 2
        UNION ALL SELECT NULL, 5, 4;

        FROM spans
        |> INTERVAL FILL GAPS WITH (
             SELECT 0 AS ts, 10 AS dur UNION ALL SELECT 20, 10)
        |> ORDER BY ts, id;
        """,
        out=Csv("""
        "ts","dur","id"
        "[NULL]",5,4
        0,2,"[NULL]"
        2,3,1
        4,3,2
        7,3,"[NULL]"
        20,10,"[NULL]"
        """))

  # An alias still reaches its columns.
  def test_interval_fill_gaps_keeps_aliases(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE spans AS SELECT 2 AS ts, 3 AS dur, 'run' AS state;

        FROM spans AS s
        |> INTERVAL FILL GAPS WITH (SELECT 0 AS ts, 10 AS dur, 'idle' AS state)
        |> SELECT s.ts, s.state
        |> ORDER BY ts;
        """,
        out=Csv("""
        "ts","state"
        0,"idle"
        2,"run"
        5,"idle"
        """))

  # A dataframe column and a SQL one are brought to one type.
  def test_interval_fill_gaps_unifies_types(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE spans AS
        SELECT 1 AS ts, 2 AS dur, 1 AS cpu, 1.5 AS weight;

        FROM spans
        |> INTERVAL FILL GAPS WITH (SELECT 0 AS ts, 5 AS dur, 0 AS weight)
        |> ORDER BY ts;
        """,
        out=Csv("""
        "ts","dur","cpu","weight"
        0,1,"[NULL]",0.000000
        1,2,1,1.500000
        3,2,"[NULL]",0.000000
        """))

  # PER columns are brought to one type even when they are not output.
  def test_interval_fill_gaps_unifies_unused_per_types(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE spans AS
        SELECT 2 AS ts, 3 AS dur, 0 AS cpu
        UNION ALL SELECT 1, 2, 1;
        CREATE PERFETTO TABLE lanes AS
        SELECT 0 AS ts, 10 AS dur, 0.0 AS cpu
        UNION ALL SELECT 0, 4, 1.0;

        FROM spans
        |> INTERVAL FILL GAPS WITH lanes PER cpu
        |> SELECT ts, dur
        |> ORDER BY ts, dur;
        """,
        out=Csv("""
        "ts","dur"
        0,1
        0,2
        1,2
        2,3
        3,1
        5,5
        """))

  def test_interval_fill_gaps_needs_background_bounds(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        FROM (SELECT 0 AS ts, 1 AS dur)
        |> INTERVAL FILL GAPS WITH (SELECT 0 AS dur);
        """,
        out=ExpectedError('expected the background to have a ts'))

  def test_interval_fill_gaps_needs_every_per_column_or_none(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        FROM (SELECT 0 AS ts, 1 AS dur, 0 AS cpu, 0 AS state)
        |> INTERVAL FILL GAPS WITH (SELECT 0 AS ts, 1 AS dur, 0 AS cpu)
           PER cpu, state;
        """,
        out=ExpectedError('every PER column or none'))

  def test_interval_fill_gaps_needs_background_columns_in_the_input(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        FROM (SELECT 0 AS ts, 1 AS dur)
        |> INTERVAL FILL GAPS WITH (SELECT 0 AS ts, 5 AS dur, 1 AS filled);
        """,
        out=ExpectedError("the input to have the background's 'filled'"))

  def test_interval_fill_gaps_refuses_strings_meeting_numbers(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE spans AS SELECT 2 AS ts, 3 AS dur, 'run' AS state;

        FROM spans
        |> INTERVAL FILL GAPS WITH (SELECT 0 AS ts, 10 AS dur, 1 AS state);
        """,
        out=ExpectedError('holds strings in one input and numbers in another'))

  # As every interval stage, FILL GAPS refuses a dur of -1.
  def test_interval_fill_gaps_refuses_an_unfinished_interval(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        FROM (SELECT 5 AS ts, -1 AS dur)
        |> INTERVAL FILL GAPS WITH (SELECT 0 AS ts, 10 AS dur);
        """,
        out=ExpectedError(
            'INTERVAL FILL GAPS: the input has a row whose ts or dur is '
            'below zero'))

  def test_interval_fill_gaps_refuses_overlapping_background(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        FROM (SELECT 0 AS ts, 1 AS dur)
        |> INTERVAL FILL GAPS WITH (
             SELECT 0 AS ts, 10 AS dur UNION ALL SELECT 5, 10);
        """,
        out=ExpectedError('overlap within a lane'))

  # Each computed column must match what SQLite computes for the same SQL,
  # nulls and division by zero included.
  def test_computed_columns_match_sqlite(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
        SELECT 1 AS id, 10 AS a, 3 AS b
        UNION ALL SELECT 2, 20, 0
        UNION ALL SELECT 3, NULL, 4
        UNION ALL SELECT 4, -7, 2;

        CREATE PERFETTO TABLE piped AS
        FROM t
        |> EXTEND a + b AS total, a / b AS quot, a % b AS rem,
                  a * 1.5 AS scaled, -a AS neg, a + NULL AS nulled
        |> SET b = b * 2
        |> SELECT id, total, quot, rem, scaled, neg, nulled, b;

        CREATE PERFETTO TABLE plain AS
        SELECT id, a + b AS total, a / b AS quot, a % b AS rem,
          a * 1.5 AS scaled, -a AS neg, a + NULL AS nulled, b * 2 AS b
        FROM t;

        SELECT
          p.*,
          (SELECT count(*) FROM (
            SELECT * FROM piped EXCEPT SELECT * FROM plain)) AS mismatches
        FROM piped AS p
        ORDER BY id;
        """,
        out=Csv("""
        "id","total","quot","rem","scaled","neg","nulled","b","mismatches"
        1,13,3,1,15.000000,-10,"[NULL]",6,0
        2,20,"[NULL]","[NULL]",30.000000,-20,"[NULL]",0,0
        3,"[NULL]","[NULL]","[NULL]","[NULL]","[NULL]","[NULL]",8,0
        4,-5,-3,-1,-10.500000,7,"[NULL]",4,0
        """))

  def test_computed_columns_match_sqlite_on_a_trace(self):
    return DiffTestBlueprint(
        trace=DataPath('chrome_input_with_frame_view.pftrace'),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE piped AS
        FROM slice
        |> EXTEND ts + dur AS end_ts, dur * 2 / 3 AS frac,
                  depth + 0.5 AS half, -dur AS neg
        |> SELECT id, end_ts, frac, half, neg;

        CREATE PERFETTO TABLE plain AS
        SELECT id, ts + dur AS end_ts, dur * 2 / 3 AS frac,
          depth + 0.5 AS half, -dur AS neg
        FROM slice;

        SELECT
          (SELECT count(*) FROM piped) AS rows,
          (SELECT count(*) FROM (
            SELECT * FROM piped EXCEPT SELECT * FROM plain)) AS extra,
          (SELECT count(*) FROM (
            SELECT * FROM plain EXCEPT SELECT * FROM piped)) AS missing;
        """,
        out=Csv("""
        "rows","extra","missing"
        74228,0,0
        """))

  # A string literal is a value like any other: later stages can compare, group
  # and sort by it, including a string no table holds.
  def test_computed_string_literals(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 1 AS id UNION ALL SELECT 2;
        FROM t
        |> EXTEND 'only in this query' AS s, 'it''s' AS q, '' AS empty
        |> WHERE s = 'only in this query'
        |> ORDER BY id DESC;
        """,
        out=Csv("""
        "id","s","q","empty"
        2,"only in this query","it's",""
        1,"only in this query","it's",""
        """))

  def test_computed_string_literal_groups(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 1 AS id UNION ALL SELECT 2;
        CREATE PERFETTO TABLE p AS
        FROM t |> EXTEND 'a' AS s |> AGGREGATE COUNT(*) AS n GROUP BY s;
        SELECT * FROM p;
        """,
        out=Csv("""
        "s","n"
        "a",2
        """))

  def test_computed_number_literals_are_unchanged(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 1 AS id;
        FROM t
        |> EXTEND 0x10 AS h, -5 AS n, 2.5 AS d, -2.5 AS e, -9223372036854775808 AS m;
        """,
        out=Csv("""
        "id","h","n","d","e","m"
        1,16,-5,2.500000,-2.500000,-9223372036854775808
        """))

  def test_computed_string_refuses_arithmetic(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 1 AS id;
        FROM t |> EXTEND 'a' + 1 AS s;
        """,
        out=ExpectedError('numbers, not strings, in arithmetic'))

  def test_computed_string_refuses_negation(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 1 AS id;
        FROM t |> EXTEND -'a' AS s;
        """,
        out=ExpectedError('numbers, not strings, in arithmetic'))

  # A comparison must match what SQLite computes for the same SQL, including
  # nulls, fractions and integers a double can't hold exactly.
  def test_computed_comparisons_match_sqlite(self):
    query = """
        id, n > 5 AS a, n = 5 AS b, n != 5 AS c, n <> 5 AS d, n == 5 AS e,
        n <= 5 AS f, n >= 5 AS g, n < 5 AS h,
        n > 5.5 AS i, n < 5.5 AS j, n >= 5.5 AS k, n <= 5.5 AS l,
        n = 5.5 AS m, n != 5.5 AS o, n = 5.0 AS p, n < 1e30 AS q, n > 1e30 AS r,
        5 < n AS s, 5.5 > n AS t, n = m2 AS u, n < m2 AS v, d2 > 1 AS w,
        d2 = 2.5 AS x, 3 > d2 AS y, d2 < e2 AS z,
        s1 = 'foo' AS aa, s1 != 'foo' AS ab, s1 < 'c' AS ac, s1 >= 'foo' AS ad,
        s1 = 'absent' AS ae, 'c' > s1 AS af, s1 = s2 AS ag, s1 < s2 AS ah,
        big = 9007199254740992.0 AS ai, big > 9007199254740992.0 AS aj,
        n + 1 > 5 AS ak, (n > 5) + 1 AS al, n > NULL AS am
        """
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query=f"""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
        SELECT 1 AS id, 5 AS n, 6 AS m2, 2.5 AS d2, 3.5 AS e2, 'foo' AS s1,
          'foo' AS s2, 9007199254740993 AS big
        UNION ALL SELECT 2, NULL, 6, NULL, 1.0, NULL, 'bar', 1
        UNION ALL SELECT 3, 7, 7, 0.5, NULL, 'bar', NULL, 9007199254740992
        UNION ALL SELECT 4, -1, 0, 3.0, 3.0, 'a', 'b', -9007199254740993;

        CREATE PERFETTO TABLE plain AS SELECT {query} FROM t;
        CREATE PERFETTO TABLE piped AS FROM t |> SELECT {query};

        SELECT
          (SELECT count(*) FROM piped) AS n,
          (SELECT count(*) FROM (SELECT * FROM piped EXCEPT SELECT * FROM plain))
          + (SELECT count(*) FROM (SELECT * FROM plain EXCEPT SELECT * FROM piped))
            AS mismatches;
        """,
        out=Csv("""
        "n","mismatches"
        4,0
        """))

  def test_computed_comparison_reads_a_later_where(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
        SELECT 1 AS id, 'foo' AS s UNION ALL SELECT 2, 'bar'
        UNION ALL SELECT 3, 'foo';
        FROM t
        |> WHERE id > 1
        |> EXTEND s = 'foo' AS is_foo
        |> WHERE is_foo = 1
        |> SELECT id, is_foo;
        """,
        out=Csv("""
        "id","is_foo"
        3,1
        """))

  def test_computed_comparison_refuses_a_string_for_a_number(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 5 AS n;
        FROM t |> EXTEND n = '5' AS a;
        """,
        out=ExpectedError('values of one kind to compare'))

  def test_computed_glob_and_is_null_match_sqlite(self):
    query = """
        id, s GLOB 'f*' AS a, s GLOB '*o' AS b, s GLOB '[a-f]?r' AS c,
        s GLOB 'absent' AS d, s GLOB '*' AS e, 'foo' GLOB 'f*' AS f,
        s IS NULL AS g, s IS NOT NULL AS h, s NOTNULL AS i, s ISNULL AS j,
        n IS NULL AS k, n + 1 IS NULL AS l, NULL IS NULL AS m, n / 0 IS NULL AS o,
        n > 5 IS NOT NULL AS p, d IS NULL AS q, (s GLOB 'f*') + 1 AS r
        """
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query=f"""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
        SELECT 1 AS id, 'foo' AS s, 5 AS n, 2.5 AS d
        UNION ALL SELECT 2, NULL, NULL, NULL
        UNION ALL SELECT 3, 'bar', 7, 0.5
        UNION ALL SELECT 4, '', 0, 0.0;

        CREATE PERFETTO TABLE plain AS SELECT {query} FROM t;
        CREATE PERFETTO TABLE piped AS FROM t |> SELECT {query};

        SELECT
          (SELECT count(*) FROM piped) AS n,
          (SELECT count(*) FROM (SELECT * FROM piped EXCEPT SELECT * FROM plain))
          + (SELECT count(*) FROM (SELECT * FROM plain EXCEPT SELECT * FROM piped))
            AS mismatches;
        """,
        out=Csv("""
        "n","mismatches"
        4,0
        """))

  def test_computed_glob_refuses_a_number(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 5 AS n;
        FROM t |> EXTEND n GLOB 'x' AS a;
        """,
        out=ExpectedError('expected a string to match with GLOB'))

  def test_computed_glob_needs_a_string_pattern(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 'a' AS s;
        FROM t |> EXTEND s GLOB 5 AS a;
        """,
        out=ExpectedError('a string as the pattern of GLOB'))

  def test_computed_coalesce_and_iif_match_sqlite(self):
    query = """
        id, coalesce(s, '') AS a, coalesce(s, u, 'none') AS b, ifnull(n, 7) AS c,
        COALESCE(d, 1.5) AS e, coalesce(n, m) AS f, coalesce(NULL, n) AS g,
        coalesce(n, NULL) AS h, coalesce(NULL, NULL) AS i, coalesce(n * 2, 0) AS j,
        iif(n, s, 'x') AS k, iif(d, 1, 2) AS l, iif(n > 2, NULL, id) AS o,
        iif(n, id, NULL) AS p, iif(NULL, 1, 2) AS q, iif(n IS NULL, 'y', s) AS r,
        iif(s = 'foo', d, 0.5) AS t, coalesce(iif(n, s, NULL), u) AS v,
        coalesce(s, 'q') GLOB 'f*' AS w, iif(s GLOB 'f*', NULL, 1) AS x,
        iif(d, n + 0.5, 0.0) AS y, coalesce(s, u) = 'a' AS z
        """
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query=f"""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
        SELECT 1 AS id, 5 AS n, 6 AS m, 2.5 AS d, 'foo' AS s, 'a' AS u
        UNION ALL SELECT 2, NULL, 6, 0.0, NULL, 'b'
        UNION ALL SELECT 3, 0, NULL, NULL, 'bar', NULL
        UNION ALL SELECT 4, NULL, NULL, 0.5, NULL, NULL;

        CREATE PERFETTO TABLE plain AS SELECT {query} FROM t;
        CREATE PERFETTO TABLE piped AS FROM t |> SELECT {query};

        SELECT
          (SELECT count(*) FROM piped) AS n,
          (SELECT count(*) FROM (SELECT * FROM piped EXCEPT SELECT * FROM plain))
          + (SELECT count(*) FROM (SELECT * FROM plain EXCEPT SELECT * FROM piped))
            AS mismatches;
        """,
        out=Csv("""
        "n","mismatches"
        4,0
        """))

  def test_computed_max_and_min_match_sqlite(self):
    query = """
        id, max(n, m) AS a, min(n, m, id) AS b, max(d, 1.0, 0.25) AS c,
        MIN(n, d) AS e, max(n * 2, m + 1) AS f, max(min(n, 3), id) AS g,
        max(n, NULL) AS h, max(coalesce(n, 0), id) AS i,
        coalesce(max(n, m), -1) AS j, max(n, m) > 5 AS k,
        iif(max(n, id) = id, 'id', 'n') AS l
        """
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query=f"""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
        SELECT 1 AS id, 5 AS n, 6 AS m, 2.5 AS d
        UNION ALL SELECT 2, NULL, 6, 0.0
        UNION ALL SELECT 3, -4, NULL, NULL
        UNION ALL SELECT 4, 9, 7, -0.5;

        CREATE PERFETTO TABLE plain AS
        SELECT {query} FROM t WHERE max(id, n) > 1;
        CREATE PERFETTO TABLE piped AS
        FROM t |> WHERE max(id, n) > 1 |> SELECT {query};

        SELECT
          (SELECT count(*) FROM piped) AS n,
          (SELECT count(*) FROM (SELECT * FROM piped EXCEPT SELECT * FROM plain))
          + (SELECT count(*) FROM (SELECT * FROM plain EXCEPT SELECT * FROM piped))
            AS mismatches;
        """,
        out=Csv("""
        "n","mismatches"
        3,0
        """))

  def test_computed_max_refuses_strings(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 5 AS n, 'a' AS s;
        FROM t |> EXTEND max(n, s) AS a;
        """,
        out=ExpectedError('expected arguments of types MAX takes'))

  def test_computed_max_needs_two_arguments(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 5 AS n;
        FROM t |> EXTEND max(n) AS a;
        """,
        out=ExpectedError('MAX to have at least 2 arguments'))

  # More rows than one word of validity holds, with nulls on both sides and not
  # lined up with a word, so the choice between them crosses words.
  def test_computed_coalesce_and_iif_match_sqlite_across_words(self):
    query = """
        id, coalesce(a, b) AS c1, coalesce(s, t) AS c2, coalesce(a, 0) AS c3,
        iif(a, b, id) AS c4, iif(b, a, b) AS c5, iif(a, s, t) AS c6,
        iif(a, NULL, b) AS c7, iif(d, e, 0.5) AS c8, a IS NULL AS c9,
        a IS NOT NULL AS c10, s GLOB '*7' AS c11, a != b AS c12, a > b AS c13,
        a >= b AS c14, s != t AS c15, coalesce(id, a) AS c16,
        coalesce(a, id, b) AS c17
        """
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query=f"""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
        WITH RECURSIVE n(id) AS (SELECT 1 UNION ALL SELECT id + 1 FROM n WHERE id < 5000)
        SELECT
          id,
          iif(id % 3 = 0, NULL, id % 5) AS a,
          iif(id % 7 = 0, NULL, id % 4) AS b,
          iif(id % 11 = 0, NULL, id * 0.5) AS d,
          iif(id % 13 = 0, NULL, id * 0.25) AS e,
          iif(id % 17 = 0, NULL, 's' || (id % 40)) AS s,
          iif(id % 19 = 0, NULL, 't' || (id % 30)) AS t
        FROM n;

        CREATE PERFETTO TABLE plain AS SELECT {query} FROM t;
        CREATE PERFETTO TABLE piped AS FROM t |> WHERE id > 3 |> SELECT {query};

        SELECT
          (SELECT count(*) FROM piped) AS n,
          (SELECT count(*) FROM (SELECT * FROM piped EXCEPT SELECT * FROM plain))
            AS mismatches;
        """,
        out=Csv("""
        "n","mismatches"
        4997,0
        """))

  # Conditions must give what SQLite does, nulls included, over rows spanning
  # many 64-row words.
  def test_computed_conditions_match_sqlite(self):
    query = """
        id, a AND b AS c1, a OR b AS c2, NOT a AS c3, a > 1 AND b < 2 AS c4,
        NOT (a = 2 OR b IS NULL) AS c5, d AND a AS c6, d OR NULL AS c7,
        NULL AND 0 AS c8, NULL OR 1 AS c9, NOT NULL AS c10, TRUE AS c11,
        false OR a AS c12, a IN (1, 3) AS c13, a NOT IN (1, NULL) AS c14,
        d IN (0.5, 2) AS c15, a BETWEEN b AND 3 AS c16,
        a NOT BETWEEN 1 AND 2 AS c17, s NOT GLOB 'f*' AS c18,
        s REGEXP 'o$' AS c19, s IN ('foo', 'x') AS c20, a < d AS c21, b = d AS c22,
        a IN (TRUE, (3), -1) AS c23, a IS (NULL) AS c24, a IS NOT (NULL) AS c25,
        a NOTNULL AS c26, NOT a IS NULL AS c27
        """
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query=f"""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
        WITH RECURSIVE n(id) AS (SELECT 1 UNION ALL SELECT id + 1 FROM n WHERE id < 5000)
        SELECT
          id,
          iif(id % 3 = 0, NULL, id % 5) AS a,
          iif(id % 7 = 0, NULL, id % 4) AS b,
          iif(id % 11 = 0, NULL, (id % 6) * 0.5) AS d,
          iif(id % 13 = 0, NULL, iif(id % 2 = 0, 'foo', 'bar')) AS s
        FROM n;

        CREATE PERFETTO TABLE plain AS SELECT {query} FROM t WHERE id > 3;
        CREATE PERFETTO TABLE piped AS FROM t |> WHERE id > 3 |> SELECT {query};

        SELECT
          (SELECT count(*) FROM piped) AS n,
          (SELECT count(*) FROM (SELECT * FROM piped EXCEPT SELECT * FROM plain))
          + (SELECT count(*) FROM (SELECT * FROM plain EXCEPT SELECT * FROM piped))
            AS mismatches;
        """,
        out=Csv("""
        "n","mismatches"
        4997,0
        """))

  def test_computed_in_empty_list_refuses_a_missing_column(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 1 AS n;
        FROM t |> EXTEND missing IN () AS a;
        """,
        out=ExpectedError("no such column: 'missing'"))

  def test_computed_logic_refuses_a_string(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 'a' AS s, 1 AS n;
        FROM t |> EXTEND n AND s AS a;
        """,
        out=ExpectedError('expected numbers, not strings, as conditions'))

  # CASE, iif, ifnull and coalesce give what SQLite's do.
  def test_computed_case_matches_sqlite(self):
    query = """
        id,
        CASE WHEN a > 2 THEN a * 10 WHEN b THEN b ELSE -1 END AS c1,
        CASE a WHEN 1 THEN 'one' WHEN 3 THEN 'three' END AS c2,
        CASE WHEN a IS NULL THEN b END AS c3,
        CASE WHEN d THEN d WHEN NULL THEN 1.0 ELSE d * 2 END AS c4,
        iif(a = b, a + b, a - b) AS c5,
        ifnull(a, b * 3) AS c6,
        coalesce(a, b, id) AS c7,
        CASE WHEN a > 1 THEN CASE WHEN b > 1 THEN 'x' ELSE s END END AS c8
        """
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query=f"""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
        WITH RECURSIVE n(id) AS (SELECT 1 UNION ALL SELECT id + 1 FROM n WHERE id < 500)
        SELECT
          id,
          iif(id % 3 = 0, NULL, id % 5) AS a,
          iif(id % 7 = 0, NULL, id % 4) AS b,
          iif(id % 11 = 0, NULL, (id % 6) * 0.5) AS d,
          iif(id % 13 = 0, NULL, 's' || (id % 3)) AS s
        FROM n;

        CREATE PERFETTO TABLE plain AS SELECT {query} FROM t;
        CREATE PERFETTO TABLE piped AS FROM t |> SELECT {query};

        SELECT
          (SELECT count(*) FROM piped) AS n,
          (SELECT count(*) FROM (SELECT * FROM piped EXCEPT SELECT * FROM plain))
          + (SELECT count(*) FROM (SELECT * FROM plain EXCEPT SELECT * FROM piped))
            AS mismatches;
        """,
        out=Csv("""
        "n","mismatches"
        500,0
        """))

  # A choice between an integer and a double is a double.
  def test_computed_choices_widen_integers_to_doubles(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 5 AS n UNION ALL SELECT NULL;
        FROM t |> EXTEND coalesce(n, 0.5) AS a,
          CASE WHEN n > 9 THEN 1.5 ELSE n END AS b;
        """,
        out=Csv("""
        "n","a","b"
        5,5.000000,5.000000
        "[NULL]",0.500000,"[NULL]"
        """))

  def test_computed_case_refuses_a_string_and_a_number(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 5 AS n;
        FROM t |> EXTEND iif(n, 1, 'x') AS a;
        """,
        out=ExpectedError(
            'expected values of one kind to choose from, but got a number and a string'
        ))

  def test_computed_case_refuses_a_string_condition(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 'a' AS s;
        FROM t |> EXTEND CASE WHEN s THEN 1 ELSE 2 END AS a;
        """,
        out=ExpectedError('expected numbers, not strings, as conditions'))

  def test_computed_coalesce_needs_two_arguments(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 5 AS n;
        FROM t |> EXTEND coalesce(n) AS a;
        """,
        out=ExpectedError('COALESCE to have at least 2 arguments'))

  # A computed column's type is only known once the source's is, so later
  # stages must see it then.
  def test_computed_columns_feed_later_stages(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE sorted AS
        FROM (SELECT 1 AS a UNION ALL SELECT 3 UNION ALL SELECT 2)
        |> EXTEND a * 1.5 AS d
        |> ORDER BY d DESC;

        CREATE PERFETTO TABLE summed AS
        FROM (SELECT 1 AS a UNION ALL SELECT 3 UNION ALL SELECT 2)
        |> EXTEND a % 2 AS odd, a * 10 AS big
        |> AGGREGATE SUM(big) AS total GROUP BY odd;

        SELECT 'sorted' AS t, a AS k, d AS v FROM sorted
        UNION ALL
        SELECT 'summed', odd, total FROM (SELECT * FROM summed ORDER BY odd);
        """,
        out=Csv("""
        "t","k","v"
        "sorted",3,4.500000
        "sorted",2,3.000000
        "sorted",1,1.500000
        "summed",0,20
        "summed",1,40
        """))

  # SQLite would answer with a double; a pipeline refuses rather than differ.
  def test_integer_overflow_is_an_error(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        FROM (SELECT 9223372036854775807 AS a)
        |> EXTEND a + 1 AS b;
        """,
        out=ExpectedError('integer overflow'))

  def test_arithmetic_on_strings_is_an_error(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        FROM (SELECT 'x' AS s)
        |> EXTEND s + 1 AS t;
        """,
        out=ExpectedError('expected numbers, not strings, in arithmetic'))

  def test_negating_a_string_is_an_error(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        FROM (SELECT 'x' AS s)
        |> EXTEND -s AS t;
        """,
        out=ExpectedError('expected numbers, not strings, in arithmetic'))

  def test_functions_are_not_supported_yet(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        FROM (SELECT -1 AS a)
        |> EXTEND abs(a) AS b;
        """,
        out=ExpectedError('calling this function is not supported yet'))

  def test_a_computed_column_needs_a_name(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        FROM (SELECT 1 AS a)
        |> EXTEND a + 1;
        """,
        out=ExpectedError('a name for the computed column'))

  def test_subpipeline_as_from_source(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
        SELECT 1 AS id, 10 AS self
        UNION ALL SELECT 2, 20
        UNION ALL SELECT 3, 30;

        FROM (FROM t |> WHERE self > 10)
        |> AGGREGATE SUM(self) AS total, COUNT(*) AS n;
        """,
        out=Csv("""
        "total","n"
        50,2
        """))

  def test_subpipeline_as_intersection_operand(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE a AS
        SELECT 0 AS ts, 30 AS dur, 7 AS freq
        UNION ALL SELECT 40, 10, 8;

        CREATE PERFETTO TABLE b AS
        SELECT 10 AS ts, 10 AS dur, 1 AS state
        UNION ALL SELECT 35, 10, 2;

        INTERVAL INTERSECTION OF ((FROM a |> WHERE freq > 7) AS x, b AS y)
        |> SELECT ts, dur, x.freq, y.state;
        """,
        out=Csv("""
        "ts","dur","freq","state"
        40,5,8,2
        """))

  # The background may only hold columns the input has, so a subpipeline
  # narrows a wider table without a SQL subquery.
  def test_subpipeline_as_fill_gaps_background(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE rows AS SELECT 10 AS ts, 10 AS dur, 1 AS v;
        CREATE PERFETTO TABLE extent AS
        SELECT 0 AS ts, 50 AS dur, 'x' AS name;

        FROM rows
        |> INTERVAL FILL GAPS WITH (FROM extent |> SELECT ts, dur)
        |> ORDER BY ts;
        """,
        out=Csv("""
        "ts","dur","v"
        0,10,"[NULL]"
        10,10,1
        20,30,"[NULL]"
        """))

  def test_subpipeline_starting_with_an_intersection(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE a AS
        SELECT 0 AS ts, 30 AS dur, 7 AS freq
        UNION ALL SELECT 40, 10, 8;

        CREATE PERFETTO TABLE b AS
        SELECT 10 AS ts, 10 AS dur, 1 AS state
        UNION ALL SELECT 35, 10, 2;

        FROM (INTERVAL INTERSECTION OF (a AS x, b AS y) |> SELECT ts, dur)
        |> AGGREGATE SUM(dur) AS total;
        """,
        out=Csv("""
        "total"
        15
        """))

  def test_subpipeline_reading_sql(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        FROM (FROM (SELECT 1 AS a UNION ALL SELECT 2) |> WHERE a > 1)
        |> SELECT a;
        """,
        out=Csv("""
        "a"
        2
        """))

  def test_subpipeline_aliases_stay_inside(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 1 AS a;
        FROM (FROM t AS inner_t |> SELECT a) |> SELECT inner_t.a;
        """,
        out=ExpectedError("no such column: 'inner_t.a'"))

  def test_subpipeline_errors_point_inside(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        FROM (FROM no_such_table) |> DISTINCT;
        """,
        out=ExpectedError("'no_such_table' is not known"))

  # LEAD and LAG must match SQLite's on input with no ties.
  def test_window_lead_lag_match_sql(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
        SELECT 1 AS id, 10 AS ts, 'a' AS k, 5 AS v
        UNION ALL SELECT 2, 20, 'b', 6
        UNION ALL SELECT 3, 35, 'a', NULL
        UNION ALL SELECT 4, 40, 'b', 8
        UNION ALL SELECT 5, 50, 'a', 9
        UNION ALL SELECT 6, 45, 'c', 1;

        CREATE PERFETTO TABLE w AS
        FROM t
        |> EXTEND LAG(ts) OVER (PARTITION BY k ORDER BY ts) AS prev_ts,
             ts - LAG(ts) OVER (PARTITION BY k ORDER BY ts) AS gap,
             LEAD(v, 1, -1) OVER (PARTITION BY k ORDER BY ts) AS next_v,
             LAG(k, 2, 'none') OVER (ORDER BY ts DESC) AS k2,
             LEAD(v * 2, 0) OVER (PARTITION BY k ORDER BY ts) AS same;

        SELECT * FROM w ORDER BY id;
        """,
        out=Csv("""
        "id","ts","k","v","prev_ts","gap","next_v","k2","same"
        1,10,"a",5,"[NULL]","[NULL]","[NULL]","a",10
        2,20,"b",6,"[NULL]","[NULL]",8,"b",12
        3,35,"a","[NULL]",10,25,9,"c","[NULL]"
        4,40,"b",8,20,20,-1,"a",16
        5,50,"a",9,35,15,-1,"none",18
        6,45,"c",1,"[NULL]","[NULL]",-1,"none",2
        """))

  # Rows already in the window's order are not sorted again.
  def test_window_over_arranged_rows(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
        SELECT 1 AS id, 10 AS ts, 'a' AS k
        UNION ALL SELECT 2, 20, 'b'
        UNION ALL SELECT 3, 35, 'a'
        UNION ALL SELECT 4, 40, 'b'
        UNION ALL SELECT 5, 50, 'a';

        CREATE PERFETTO TABLE w AS
        FROM t
        |> ORDER BY k, ts
        |> SELECT id, LEAD(id, 2) OVER (PARTITION BY k ORDER BY ts) AS after2;

        SELECT * FROM w ORDER BY id;
        """,
        out=Csv("""
        "id","after2"
        1,5
        2,"[NULL]"
        3,"[NULL]"
        4,"[NULL]"
        5,"[NULL]"
        """))

  # A WHERE after a window filters its output, not the rows it reads.
  def test_window_then_where(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
        SELECT 1 AS id, 10 AS ts, 'a' AS k
        UNION ALL SELECT 2, 20, 'b'
        UNION ALL SELECT 3, 35, 'a'
        UNION ALL SELECT 6, 45, 'c'
        UNION ALL SELECT 5, 50, 'a';

        CREATE PERFETTO TABLE w AS
        FROM t
        |> EXTEND LAG(id) OVER (ORDER BY ts) AS prev_id
        |> WHERE k = 'a';

        SELECT id, prev_id FROM w ORDER BY id;
        """,
        out=Csv("""
        "id","prev_id"
        1,"[NULL]"
        3,2
        5,6
        """))

  # Partitions spanning batches of 2048 rows, with nulls and offsets past
  # their ends, as SQLite computes them.
  def test_window_partitions_across_batches(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE big AS
        WITH RECURSIVE r(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM r
          WHERE i + 1 < 5000)
        SELECT i, i % 3 AS p, IIF(i % 7 = 0, NULL, i) AS v FROM r;

        CREATE PERFETTO TABLE w AS
        FROM big
        |> ORDER BY i DESC
        |> EXTEND LAG(v, 2) OVER (PARTITION BY p ORDER BY i) AS prev,
             LEAD(v, 1000, 0) OVER (PARTITION BY p ORDER BY i) AS nxt;

        SELECT count(*) AS n, sum(prev) AS sum_prev, sum(nxt) AS sum_next,
          count(prev) AS prevs, count(nxt) AS nexts
        FROM w;
        """,
        out=Csv("""
        "n","sum_prev","sum_next","prevs","nexts"
        5000,10685734,6854857,4280,4714
        """))

  # With ORDER BY an aggregate runs over the rows so far, with tied rows added
  # together, and without it covers the partition.
  def test_window_aggregates(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
        SELECT 1 AS id, 'a' AS k, 10 AS ts, 5 AS v, 1.5 AS d, 'x' AS s, 1 AS w
        UNION ALL SELECT 2, 'a', 20, NULL, 2.5, 'b', 1
        UNION ALL SELECT 3, 'a', 20, 7, NULL, NULL, 1
        UNION ALL SELECT 4, 'a', 30, -1, 0.5, 'c', 1
        UNION ALL SELECT 5, 'b', 10, NULL, NULL, NULL, 1
        UNION ALL SELECT 6, 'b', 15, 4, 4.0, 'z', 1;

        CREATE PERFETTO TABLE o AS
        FROM t
        |> SELECT id,
             COUNT(*) OVER (PARTITION BY k ORDER BY ts) AS n,
             COUNT(v) OVER (PARTITION BY k ORDER BY ts) AS c,
             SUM(v) OVER (PARTITION BY k ORDER BY ts) AS total,
             SUM(v) OVER (PARTITION BY k) AS part,
             SUM(d) OVER (PARTITION BY k ORDER BY ts) AS dbl,
             MIN(s) OVER (PARTITION BY k ORDER BY ts) AS lo,
             MAX(s) OVER () AS hi,
             ARG_MAX(id, v) OVER (PARTITION BY k ORDER BY ts) AS top,
             ARG_MAX(id, w) OVER (PARTITION BY k ORDER BY ts) AS top_tied;

        SELECT * FROM o ORDER BY id;
        """,
        out=Csv("""
        "id","n","c","total","part","dbl","lo","hi","top","top_tied"
        1,1,1,5,11,1.500000,"x","z",1,1
        2,3,2,12,11,4.000000,"b","z",3,1
        3,3,2,12,11,4.000000,"b","z",3,1
        4,4,3,11,11,4.500000,"b","z",3,1
        5,1,0,"[NULL]",4,"[NULL]","[NULL]","z","[NULL]",5
        6,2,1,4,4,4.000000,"z","z",6,5
        """))

  def test_window_aggregates_match_sql(self):
    return DiffTestBlueprint(
        trace=DataPath('chrome_input_with_frame_view.pftrace'),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE s AS
        SELECT id, track_id, depth, dur, name FROM slice;

        CREATE PERFETTO TABLE piped AS
        FROM s
        |> SELECT id,
             COUNT(*) OVER (PARTITION BY track_id ORDER BY depth) AS n,
             SUM(dur) OVER (PARTITION BY track_id ORDER BY depth) AS total,
             MIN(name) OVER (PARTITION BY track_id ORDER BY depth DESC) AS lo,
             MAX(dur) OVER (PARTITION BY name ORDER BY track_id, depth) AS hi,
             SUM(dur) OVER (ORDER BY depth) AS by_depth,
             MAX(dur) OVER () AS longest;

        CREATE PERFETTO TABLE expected AS
        SELECT id,
          COUNT(*) OVER (PARTITION BY track_id ORDER BY depth) AS n,
          SUM(dur) OVER (PARTITION BY track_id ORDER BY depth) AS total,
          MIN(name) OVER (PARTITION BY track_id ORDER BY depth DESC) AS lo,
          MAX(dur) OVER (PARTITION BY name ORDER BY track_id, depth) AS hi,
          SUM(dur) OVER (ORDER BY depth) AS by_depth,
          MAX(dur) OVER () AS longest
        FROM s;

        SELECT
          (SELECT count(*) FROM piped) = (SELECT count(*) FROM s) AS all_rows,
          (SELECT count(*) FROM (
            SELECT * FROM piped EXCEPT SELECT * FROM expected)) AS wrong,
          (SELECT count(*) FROM (
            SELECT * FROM expected EXCEPT SELECT * FROM piped)) AS missing;
        """,
        out=Csv("""
        "all_rows","wrong","missing"
        1,0,0
        """))

  def test_window_aggregate_overflow(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
        SELECT 1 AS ts, 9223372036854775807 AS v UNION ALL SELECT 2, 1;
        FROM t |> EXTEND SUM(v) OVER (ORDER BY ts) AS total;
        """,
        out=ExpectedError('OVER: integer overflow'))

  def test_order_by_negative_zero_equals_zero(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
        SELECT -0.0 AS x, 2 AS y UNION ALL SELECT 0.0, 1;
        FROM t |> ORDER BY x, y |> SELECT y;
        """,
        out=Csv("""
        "y"
        1
        2
        """))

  def test_aggregate_null_string_key_stays_null(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
        SELECT 1 AS id, NULL AS k
        UNION ALL SELECT 2, 'a'
        UNION ALL SELECT 3, NULL;
        FROM t
        |> AGGREGATE COUNT(*) AS c GROUP BY k
        |> EXTEND k IS NULL AS n, coalesce(k, 'z') AS z
        |> ORDER BY z;
        """,
        out=Csv("""
        "k","c","n","z"
        "a",1,0,"a"
        "[NULL]",2,1,"z"
        """))

  def test_nan_is_null(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
        SELECT 1 AS id, NULL AS d
        UNION ALL SELECT 2, 2.0
        UNION ALL SELECT 3, 3.0;
        FROM t
        |> EXTEND d * 1e308 * 1e308 AS inf
        |> EXTEND inf - inf AS nan
        |> AGGREGATE COUNT(*) AS c GROUP BY nan
        |> EXTEND nan IS NULL AS n;
        """,
        out=Csv("""
        "nan","c","n"
        "[NULL]",3,1
        """))

  def test_integer_literals_out_of_range(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 9223372036854775807 AS mx;
        FROM t
        |> EXTEND -9223372036854775808 AS mn,
             99999999999999999999 AS big,
             mx = 9223372036854775808 AS eq
        |> SELECT mn, big > 1e19 AS big_is_double, eq
        |> LIMIT -9223372036854775808;
        """,
        out=Csv("""
        "mn","big_is_double","eq"
        -9223372036854775808,1,0
        """))

  def test_where_in_empty_list(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 1 AS x UNION ALL SELECT NULL;
        CREATE PERFETTO TABLE kept AS FROM t |> WHERE x IN ();
        SELECT count(*) AS n FROM kept;
        """,
        out=Csv("""
        "n"
        0
        """))

  def test_where_glob_needs_a_string_column(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 1 AS x;
        FROM t |> WHERE x GLOB '1*';
        """,
        out=ExpectedError('expected a string column to match with GLOB'))

  def test_aggregate_more_than_64_keys(self):
    cols = ', '.join(f'{i} AS c{i}' for i in range(65))
    keys = ', '.join(f'c{i}' for i in range(65))
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query=f"""
        PERFETTO PRAGMA pipelines = 1;
        FROM (SELECT {cols}, 0 AS ts, 1 AS dur)
        |> AGGREGATE COUNT(*) AS n GROUP BY {keys};
        """,
        out=ExpectedError('more than 64 key columns'))

  def test_lag_refuses_a_negative_offset(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 1 AS x;
        FROM t |> EXTEND LAG(x, -1) OVER (ORDER BY x) AS p;
        """,
        out=ExpectedError('LAG: expected an offset'))

  def test_lag_refuses_a_column_offset(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 1 AS x;
        FROM t |> EXTEND LAG(x, x) OVER (ORDER BY x) AS p;
        """,
        out=ExpectedError('a value other than a literal'))

  def test_lead_takes_at_most_three_arguments(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 1 AS x;
        FROM t |> EXTEND LEAD(x, 1, 2, 3) OVER (ORDER BY x) AS p;
        """,
        out=ExpectedError('expected LEAD to have 1 to 3 arguments'))

  def test_aggregate_without_arguments(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 1 AS x;
        FROM t |> AGGREGATE SUM() AS s;
        """,
        out=ExpectedError('expected SUM to have 1 argument'))

  def test_pipe_source_relation_argument_refused(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        FROM &1(x) |> WHERE x > 1;
        """,
        out=ExpectedError('&1 cannot be written in SQL'))

  def test_pipe_source_table_function_refused(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        FROM f(1) |> WHERE x > 1;
        """,
        out=ExpectedError('reading a table function'))

  def test_pipeline_in_subquery(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
          SELECT 1 AS a UNION ALL SELECT 2 UNION ALL SELECT 3;
        SELECT SUM(a) AS s FROM (FROM t |> WHERE a > 1);
        """,
        out=Csv("""
        "s"
        5
        """))

  def test_pipeline_in_view(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
          SELECT 1 AS a UNION ALL SELECT 2 UNION ALL SELECT 3;
        CREATE PERFETTO VIEW v AS FROM t |> WHERE a < 3;
        SELECT COUNT(*) AS n FROM v;
        """,
        out=Csv("""
        "n"
        2
        """))

  def test_pipeline_in_function(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
          SELECT 1 AS a UNION ALL SELECT 2 UNION ALL SELECT 3;
        CREATE PERFETTO FUNCTION above(x INT) RETURNS INT AS
          SELECT COUNT(*) FROM (FROM t |> WHERE a > $x);
        SELECT a, above(a) AS n FROM t ORDER BY a;
        """,
        out=Csv("""
        "a","n"
        1,2
        2,1
        3,0
        """))

  def test_pipeline_in_table_function(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
          SELECT 1 AS a, 'p' AS s UNION ALL SELECT 2, 'q' UNION ALL SELECT 3, 'q';
        CREATE PERFETTO FUNCTION named(n STRING, lo INT)
        RETURNS TABLE(a INT) AS
          SELECT * FROM (FROM t |> WHERE s = $n AND a > $lo |> SELECT a);
        SELECT a FROM named('q', 1) ORDER BY a;
        """,
        out=Csv("""
        "a"
        2
        3
        """))

  def test_pipeline_parameters_anywhere(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
          SELECT 1 AS a, 'p' AS s UNION ALL SELECT 2, 'q' UNION ALL SELECT 3, 'qq';
        CREATE PERFETTO FUNCTION shifted(d INT, x STRING, y STRING, p STRING)
        RETURNS TABLE(a INT, b INT, c INT) AS
          SELECT * FROM (
            FROM t
            |> WHERE s IN ($x, $y) AND s GLOB $p
            |> EXTEND a + $d AS b, -$d AS c
            |> SELECT a, b, c);
        SELECT
          (SELECT GROUP_CONCAT(a || ':' || b || ':' || c)
           FROM shifted(10, 'q', 'qq', 'q*')) AS shifted,
          (SELECT COUNT(*) FROM shifted(NULL, 'q', 'qq', 'q*')
           WHERE b IS NULL AND c IS NULL) AS nulls;
        """,
        out=Csv("""
        "shifted","nulls"
        "2:12:-10,3:13:-10",2
        """))

  # As in SQLite, a parameter nothing binds is NULL.
  def test_pipeline_parameter_values(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
          SELECT 1 AS a, 'p' AS s UNION ALL SELECT 2, 'q' UNION ALL SELECT 3, 'r';
        CREATE PERFETTO FUNCTION f(x DOUBLE, y STRING, z INT)
        RETURNS TABLE(a INT, s STRING, tag STRING, hit INT) AS
          SELECT * FROM (
            FROM t
            |> WHERE a > $x AND s IN ('r', $y, NULL)
            |> EXTEND $y AS tag, a = $z AS hit
            |> SELECT a, s, tag, hit);
        SELECT
          (SELECT GROUP_CONCAT(a || s || tag || hit) FROM f(1.5, 'q', 2)) AS one,
          (SELECT GROUP_CONCAT(a || s || tag || hit) FROM f(0, 'p', 3)) AS two,
          (SELECT COUNT(*) FROM f(0, NULL, NULL) WHERE tag IS NULL) AS three;
        """,
        out=Csv("""
        "one","two","three"
        "2qq1,3rq0","1pp0,3rp1",1
        """))

  def test_pipeline_parameter_with_pushed_condition(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
          SELECT 1 AS a, 'p' AS s UNION ALL SELECT 2, 'q' UNION ALL SELECT 3, 'r';
        CREATE PERFETTO FUNCTION f(x INT, tag STRING)
        RETURNS TABLE(a INT, s STRING, tag STRING) AS
          SELECT * FROM (FROM t |> WHERE a >= $x |> EXTEND $tag AS tag
            |> SELECT a, s, tag);
        SELECT k.s, f.a, f.tag
        FROM (SELECT 'q' AS s UNION ALL SELECT 'r' UNION ALL SELECT 'p') k
        JOIN f(2, 'z') f USING (s)
        ORDER BY f.a;
        """,
        out=Csv("""
        "s","a","tag"
        "q",2,"z"
        "r",3,"z"
        """))

  def test_pipeline_parameter_pattern_outside_condition(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 'p' AS s;
        CREATE PERFETTO FUNCTION g(p STRING) RETURNS TABLE(m INT) AS
          SELECT * FROM (FROM t |> SELECT s GLOB $p AS m);
        """,
        out=ExpectedError('a parameter as the pattern of GLOB'))

  def test_pipeline_parameter_of_unreadable_type(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 1 AS a;
        CREATE PERFETTO FUNCTION h(b BYTES) RETURNS TABLE(a INT) AS
          SELECT * FROM (FROM t |> WHERE a = $b);
        """,
        out=ExpectedError('an argument of type'))

  def test_pipeline_parameter_outside_function(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 1 AS a;
        FROM t |> EXTEND $x IS NULL AS unbound;
        """,
        out=ExpectedError('$x is not bound'))

  def test_pipeline_parameter_in_view(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 1 AS a;
        CREATE PERFETTO VIEW v AS SELECT * FROM (FROM t |> WHERE a = $x);
        """,
        out=ExpectedError('$x is not bound'))

  def test_pipeline_parameter_not_an_argument(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 1 AS a;
        CREATE PERFETTO FUNCTION f(x INT) RETURNS TABLE(a INT) AS
          SELECT * FROM (FROM t |> WHERE a = $y);
        """,
        out=ExpectedError('$y is not bound'))

  def test_pipeline_unnamed_parameter(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 1 AS a;
        SELECT * FROM (FROM t |> WHERE a > ?);
        """,
        out=ExpectedError('a named parameter'))

  def test_pipeline_in_expressions(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
          SELECT 1 AS a UNION ALL SELECT 2 UNION ALL SELECT 3;
        SELECT
          (SELECT COUNT(*) FROM t WHERE a IN (FROM t |> WHERE a > 2)) AS in_,
          EXISTS (FROM t |> WHERE a > 3) AS exists_,
          (FROM t |> AGGREGATE MAX(a) AS m) AS scalar;
        """,
        out=Csv("""
        "in_","exists_","scalar"
        1,0,3
        """))

  def test_pipeline_reads_cte(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
          SELECT 1 AS a UNION ALL SELECT 2 UNION ALL SELECT 3;
        WITH q AS (SELECT a * 10 AS b FROM t)
        SELECT SUM(b) AS s FROM (FROM q |> WHERE b > 10);
        """,
        out=Csv("""
        "s"
        50
        """))

  def test_pipeline_in_cte_reads_earlier_cte(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
          SELECT 1 AS a UNION ALL SELECT 2 UNION ALL SELECT 3;
        WITH q AS (SELECT a FROM t WHERE a > 1),
             r AS (FROM q |> EXTEND a * 2 AS b)
        SELECT SUM(b) AS s FROM r;
        """,
        out=Csv("""
        "s"
        10
        """))

  def test_pipeline_in_recursive_cte(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
          SELECT 1 AS a UNION ALL SELECT 2 UNION ALL SELECT 3;
        WITH RECURSIVE n(x) AS (
          SELECT * FROM (FROM t |> WHERE a = 1 |> SELECT a AS x)
          UNION ALL
          SELECT x + 1 FROM n WHERE x < 4)
        SELECT SUM(x) AS s FROM n;
        """,
        out=Csv("""
        "s"
        10
        """))

  def test_pipeline_in_dml(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
          SELECT 1 AS a UNION ALL SELECT 2 UNION ALL SELECT 3;
        CREATE TABLE w(a INT);
        INSERT INTO w FROM t |> WHERE a > 1;
        SELECT SUM(a) AS s FROM w;
        """,
        out=Csv("""
        "s"
        5
        """))

  def test_pipeline_in_macro(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
          SELECT 1 AS a UNION ALL SELECT 2 UNION ALL SELECT 3;
        CREATE PERFETTO MACRO above(x Expr) RETURNS TableOrSubquery AS
          (SELECT * FROM (FROM t |> WHERE a > $x));
        SELECT COUNT(*) AS n FROM above!(1);
        """,
        out=Csv("""
        "n"
        2
        """))

  def test_pipeline_as_macro_arg(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
          SELECT 1 AS a UNION ALL SELECT 2 UNION ALL SELECT 3;
        CREATE PERFETTO MACRO total(r TableOrSubquery) RETURNS Expr AS
          (SELECT SUM(a) FROM $r);
        SELECT total!((FROM t |> WHERE a > 1)) AS s;
        """,
        out=Csv("""
        "s"
        5
        """))

  def test_pipeline_reads_macro(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
          SELECT 1 AS a UNION ALL SELECT 2 UNION ALL SELECT 3;
        CREATE PERFETTO MACRO big(x Expr) RETURNS TableOrSubquery AS
          (SELECT a FROM t WHERE a > $x);
        SELECT COUNT(*) AS n FROM (FROM big!(1) |> WHERE a < 3);
        """,
        out=Csv("""
        "n"
        1
        """))

  def test_pipeline_reads_empty_cte(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
          SELECT 1 AS a UNION ALL SELECT 2 UNION ALL SELECT 3;
        WITH q AS (SELECT a FROM t WHERE a > 5)
        SELECT COUNT(*) AS n FROM (FROM q |> WHERE a > 1);
        """,
        out=Csv("""
        "n"
        0
        """))

  def test_pipeline_intersects_sql_tables(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
          SELECT 1 AS a UNION ALL SELECT 2 UNION ALL SELECT 3;
        CREATE TABLE x(ts INT, dur INT);
        INSERT INTO x VALUES (0, 10);
        CREATE TABLE y(ts INT, dur INT);
        INSERT INTO y VALUES (5, 10);
        INTERVAL INTERSECTION OF (x, y) |> SELECT ts, dur;
        """,
        out=Csv("""
        "ts","dur"
        5,5
        """))

  def test_pipeline_nested_in_pipeline_source(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
          SELECT 1 AS a UNION ALL SELECT 2 UNION ALL SELECT 3;
        WITH q AS (SELECT a FROM t)
        SELECT COUNT(*) AS n
        FROM (FROM (SELECT * FROM (FROM q |> WHERE a > 1)) |> WHERE a < 3);
        """,
        out=Csv("""
        "n"
        1
        """))

  def test_pipeline_source_reads_cte_through_pipeline(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
          SELECT 1 AS a UNION ALL SELECT 2 UNION ALL SELECT 3;
        WITH q AS (SELECT a FROM t)
        SELECT COUNT(*) AS n
        FROM (FROM (SELECT * FROM (FROM q |> WHERE a > 1)) |> WHERE a < 3);
        """,
        out=Csv("""
        "n"
        1
        """))

  def test_pipeline_compiled_again_after_table_changes(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS SELECT 1 AS a, 2 AS b;
        CREATE PERFETTO VIEW v AS FROM t |> SELECT b;
        CREATE PERFETTO TABLE r1 AS SELECT b FROM v;
        CREATE OR REPLACE PERFETTO TABLE t AS SELECT 'x' AS b;
        CREATE PERFETTO TABLE r2 AS SELECT b FROM v;
        DROP TABLE t;
        CREATE PERFETTO VIEW t AS SELECT 3.5 AS b;
        CREATE PERFETTO TABLE r3 AS SELECT b FROM v;
        SELECT * FROM r1 UNION ALL SELECT * FROM r2 UNION ALL SELECT * FROM r3;
        """,
        out=Csv("""
        "b"
        2
        "x"
        3.500000
        """))

  def test_pipeline_reads_pipeline_view(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
          SELECT 1 AS a UNION ALL SELECT 2 UNION ALL SELECT 3;
        CREATE PERFETTO VIEW v AS FROM t |> WHERE a > 1;
        CREATE PERFETTO VIEW w AS FROM v |> EXTEND a * 10 AS b;
        FROM w |> AGGREGATE SUM(b) AS s;
        """,
        out=Csv("""
        "s"
        50
        """))

  def test_pipeline_reads_view_dropped_and_made_again(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
          SELECT 1 AS a UNION ALL SELECT 2 UNION ALL SELECT 3;
        CREATE PERFETTO VIEW v AS FROM t |> WHERE a > 1;
        DROP VIEW v;
        CREATE VIEW v AS SELECT a FROM t WHERE a > 2;
        FROM v |> AGGREGATE COUNT(*) AS n;
        """,
        out=Csv("""
        "n"
        1
        """))

  def test_pipeline_view_reads_replaced_table(self):
    return DiffTestBlueprint(
        trace=TextProto(r''),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        CREATE PERFETTO TABLE t AS
          SELECT 1 AS a UNION ALL SELECT 2 UNION ALL SELECT 3;
        CREATE PERFETTO VIEW v AS FROM t |> WHERE a > 1;
        DROP TABLE t;
        CREATE PERFETTO VIEW t AS SELECT 5 AS a;
        SELECT a FROM v;
        """,
        out=Csv("""
        "a"
        5
        """))
