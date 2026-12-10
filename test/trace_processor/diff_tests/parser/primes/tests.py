#!/usr/bin/env python3
# Copyright (C) 2023 The Android Open Source Project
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
from python.generators.diff_tests.testing import Csv
from python.generators.diff_tests.testing import DiffTestBlueprint
from python.generators.diff_tests.testing import TestSuite


class PrimesTraceParser(TestSuite):

  def test_primes_trace_slice_smoke(self):
    return DiffTestBlueprint(
        trace=DataPath('primes_trace_for_test.primestrace'),
        query="""
          SELECT id, ts, dur, track_id, name, slice_id
          FROM slice
          ORDER BY dur DESC
          LIMIT 10
        """,
        out=Csv('''
          "id","ts","dur","track_id","name","slice_id"
          0,1770756106884713625,207370958,0,"Trace_1",0
          5,1770756106899977333,178825250,2,"Entity_3",5
          414,1770756106965413042,97789916,5,"Entity_170",414
          183,1770756106935184042,62630250,79,"Entity_94",183
          8,1770756106903541417,53630958,4,"Entity_6",8
          477,1770756106974937250,53480042,151,"Entity_189",477
          9,1770756106903668833,51949459,5,"Entity_7",9
          481,1770756106975265833,51887000,152,"Entity_190",481
          11,1770756106903803083,51811834,6,"Entity_9",11
          482,1770756106975287625,36242792,154,"Entity_191",482
        '''))

  def test_primes_trace_track_smoke(self):
    return DiffTestBlueprint(
        trace=DataPath('primes_trace_for_test.primestrace'),
        query="""
        SELECT id, name, track_group_id
        FROM track
        WHERE name IS NOT null
        LIMIT 10;
      """,
        out=Csv('''
        "id","name","track_group_id"
        0,"Executor_1",0
        14,"Executor_2",1
        18,"Executor_3",2
        19,"Executor_4",3
        21,"Executor_5",4
        28,"Executor_6",5
        31,"Executor_7",6
        55,"Executor_8",7
        65,"Executor_9",8
        73,"Executor_10",9
      '''))

  def test_primes_trace_flow_counts(self):
    return DiffTestBlueprint(
        trace=DataPath('primes_trace_for_test.primestrace'),
        query="""
          SELECT
            COUNT(*) AS total_flows,
            SUM(CASE WHEN s_out.dur = 0 THEN 1 ELSE 0 END) AS mark_out,
            SUM(CASE WHEN s_in.dur = 0 THEN 1 ELSE 0 END) AS mark_in,
            COUNT(DISTINCT f.trace_id) AS distinct_trace_ids
          FROM flow AS f
          JOIN slice AS s_out ON f.slice_out = s_out.id
          JOIN slice AS s_in ON f.slice_in = s_in.id
        """,
        out=Csv('''
          "total_flows","mark_out","mark_in","distinct_trace_ids"
          363,88,88,289
        '''))

  def test_primes_trace_flow_smoke(self):
    return DiffTestBlueprint(
        trace=DataPath('primes_trace_for_test.primestrace'),
        query="""
          SELECT
            s_out.name AS out_name,
            s_out.ts AS out_ts,
            s_out.dur AS out_dur,
            s_in.name AS in_name,
            s_in.ts AS in_ts,
            s_in.dur AS in_dur,
            f.trace_id
          FROM flow AS f
          JOIN slice AS s_out ON f.slice_out = s_out.id
          JOIN slice AS s_in ON f.slice_in = s_in.id
          ORDER BY s_out.ts, s_in.ts, out_name, in_name, f.trace_id
          LIMIT 10
        """,
        out=Csv('''
          "out_name","out_ts","out_dur","in_name","in_ts","in_dur","trace_id"
          "Entity_5",1770756106900042708,2750,"Entity_356",1770756107077882250,1917,8
          "Entity_26",1770756106905094667,0,"Entity_27",1770756106905125917,2625,31
          "Entity_27",1770756106905125917,2625,"Entity_28",1770756106905134000,0,32
          "Entity_27",1770756106905125917,2625,"Entity_27",1770756106908778583,3167,32
          "Entity_25",1770756106908069792,734541,"Entity_236",1770756106995011833,1834,49
          "Entity_37",1770756106908183333,4420334,"Entity_52",1770756106912611458,3099542,50
          "Entity_39",1770756106908285708,50709,"Entity_39",1770756106912649875,13958,52
          "Entity_26",1770756106908766667,0,"Entity_27",1770756106908778583,3167,53
          "Entity_27",1770756106908778583,3167,"Entity_28",1770756106908785917,0,54
          "Entity_27",1770756106908778583,3167,"Entity_27",1770756106929157875,2458,54
        '''))
