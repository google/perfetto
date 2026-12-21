#!/usr/bin/env python3
# Copyright (C) 2024 The Android Open Source Project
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
from python.generators.diff_tests.testing import Csv, TextProto
from python.generators.diff_tests.testing import DiffTestBlueprint
from python.generators.diff_tests.testing import TestSuite


class StdlibCounterIntervals(TestSuite):

  def test_intervals_counter_leading(self):
    return DiffTestBlueprint(
        trace=DataPath('counters.json'),
        query="""
        INCLUDE PERFETTO MODULE counters.intervals;

          WITH data(id, ts, value, track_id) AS (
            VALUES
            (0, 0, 10, 1),
            (1, 0, 10, 2),
            (2, 10, 10, 1),
            (3, 10, 20, 2),
            (4, 20, 30, 1)
          )
          SELECT * FROM counter_leading_intervals!(data);
        """,
        out=Csv("""
        "id","ts","dur","track_id","value","next_value","delta_value"
        0,0,10,1,10.000000,10.000000,"[NULL]"
        2,10,10,1,10.000000,30.000000,0.000000
        4,20,19980,1,30.000000,"[NULL]",20.000000
        1,0,10,2,10.000000,20.000000,"[NULL]"
        3,10,19990,2,20.000000,"[NULL]",10.000000
        """))

  def test_intervals_counter_leading_zero_deltas(self):
    return DiffTestBlueprint(
        trace=DataPath('counters.json'),
        query="""
        INCLUDE PERFETTO MODULE counters.intervals;

          WITH data(id, ts, value, track_id) AS (
            VALUES
            (1, 10, 10, 1),
            (2, 20, 11, 1),
            (3, 30, 11, 1),
            (4, 40, 11, 1),
            (5, 50, 11, 1),
            (6, 60, 12, 1)
          )
          SELECT * FROM counter_leading_intervals!(data);
        """,
        out=Csv("""
        "id","ts","dur","track_id","value","next_value","delta_value"
        1,10,10,1,10.000000,11.000000,"[NULL]"
        2,20,10,1,11.000000,11.000000,1.000000
        3,30,20,1,11.000000,11.000000,0.000000
        5,50,10,1,11.000000,12.000000,0.000000
        6,60,19940,1,12.000000,"[NULL]",1.000000
        """))

  def test_intervals_counter_leading_nulls(self):
    return DiffTestBlueprint(
        trace=DataPath('counters.json'),
        query="""
        INCLUDE PERFETTO MODULE counters.intervals;

          WITH data(id, ts, value, track_id) AS (
            VALUES
            (0, 0, 0, 1),
            (1, 10, 0, 1),
            (2, 20, 0, 1),
            (3, 30, NULL, 1),
            (4, 40, 10, 1),
            (5, 50, 25, 1),
            (6, 60, NULL, 1)
          )
          SELECT * FROM counter_leading_intervals!(data);
        """,
        out=Csv("""
        "id","ts","dur","track_id","value","next_value","delta_value"
        0,0,10,1,0.000000,0.000000,"[NULL]"
        1,10,10,1,0.000000,0.000000,0.000000
        2,20,10,1,0.000000,"[NULL]",0.000000
        3,30,10,1,"[NULL]",10.000000,"[NULL]"
        4,40,10,1,10.000000,25.000000,"[NULL]"
        5,50,10,1,25.000000,"[NULL]",15.000000
        6,60,19940,1,"[NULL]","[NULL]","[NULL]"
        """))

  # A run of NULLs is collapsed like a run of any other value: the first, the
  # last and one row merging the rest.
  def test_intervals_counter_leading_null_run(self):
    return DiffTestBlueprint(
        trace=DataPath('counters.json'),
        query="""
        INCLUDE PERFETTO MODULE counters.intervals;

          WITH data(id, ts, value, track_id) AS (
            VALUES
            (0, 0, 5, 1),
            (1, 10, NULL, 1),
            (2, 20, NULL, 1),
            (3, 30, NULL, 1),
            (4, 40, NULL, 1),
            (5, 50, 7, 1)
          )
          SELECT * FROM counter_leading_intervals!(data);
        """,
        out=Csv("""
        "id","ts","dur","track_id","value","next_value","delta_value"
        0,0,10,1,5.000000,"[NULL]","[NULL]"
        1,10,10,1,"[NULL]","[NULL]","[NULL]"
        2,20,20,1,"[NULL]","[NULL]","[NULL]"
        4,40,10,1,"[NULL]",7.000000,"[NULL]"
        5,50,19950,1,7.000000,"[NULL]","[NULL]"
        """))

  # A counter track nested under another track should expose its parent via
  # counter_track.parent_id, mirroring the track table.
  def test_counter_track_parent_id(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 0
          track_descriptor {
            uuid: 1
            name: "parent_track"
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 0
          track_descriptor {
            uuid: 2
            parent_uuid: 1
            name: "child_counter"
            counter {}
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 100
          track_event {
            type: TYPE_COUNTER
            track_uuid: 2
            counter_value: 10
          }
        }
        """),
        query="""
        SELECT
          ct.name,
          ct.parent_id = parent.id AS parent_matches,
          parent.name AS parent_name
        FROM counter_track ct
        JOIN track parent ON ct.parent_id = parent.id
        WHERE ct.name = 'child_counter';
        """,
        out=Csv("""
        "name","parent_matches","parent_name"
        "child_counter",1,"parent_track"
        """))

  def test_counter_mipmap_nulls(self):
    return DiffTestBlueprint(
        trace=TextProto(''),
        query="""
        CREATE VIRTUAL TABLE mipmap USING __intrinsic_counter_mipmap((
          WITH data(ts, value) AS (
            VALUES
              (100, 10.0),
              (200, 25.0),
              (300, NULL),
              (400, 18.0),
              (500, NULL)
          )
          SELECT ts, value FROM data
        ));

        CREATE VIRTUAL TABLE empty_mipmap USING __intrinsic_counter_mipmap((
          SELECT 0 AS ts, 0.0 AS value WHERE 0
        ));

        SELECT 'fine' AS mode, min_value, max_value, last_ts, last_value
        FROM mipmap(0, 600, 100)
        UNION ALL
        SELECT 'coarse' AS mode, min_value, max_value, last_ts, last_value
        FROM mipmap(0, 600, 300)
        UNION ALL
        SELECT 'global' AS mode, min_value, max_value, last_ts, last_value
        FROM mipmap(0, 1000, 1000)
        UNION ALL
        SELECT 'empty' AS mode, min_value, max_value, last_ts, last_value
        FROM empty_mipmap(0, 1000, 1000);
        """,
        out=Csv("""
        "mode","min_value","max_value","last_ts","last_value"
        "fine",10.000000,10.000000,100,10.000000
        "fine",25.000000,25.000000,200,25.000000
        "fine","[NULL]","[NULL]",300,"[NULL]"
        "fine",18.000000,18.000000,400,18.000000
        "fine","[NULL]","[NULL]",500,"[NULL]"
        "coarse",10.000000,25.000000,200,25.000000
        "coarse",18.000000,18.000000,500,"[NULL]"
        "global",10.000000,25.000000,500,"[NULL]"
        """))
