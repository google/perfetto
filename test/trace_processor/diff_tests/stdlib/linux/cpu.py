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

from python.generators.diff_tests.testing import Csv, DataPath, Systrace, TextProto
from python.generators.diff_tests.testing import DiffTestBlueprint
from python.generators.diff_tests.testing import TestSuite

_UTILIZATION_COUNTS = """
INCLUDE PERFETTO MODULE linux.cpu.utilization.system;
INCLUDE PERFETTO MODULE linux.cpu.utilization.thread;
INCLUDE PERFETTO MODULE linux.cpu.utilization.process;

SELECT
  (SELECT count(*) FROM sched WHERE dur = -1) AS unfinished,
  (SELECT count(*) FROM cpu_utilization_per_second) AS system_second,
  (SELECT count(*) FROM cpu_utilization_per_period(2000000000)) AS system_period,
  (SELECT count(*) FROM cpu_thread_utilization_per_second(
    (SELECT utid FROM thread WHERE tid = 10))) AS thread_second,
  (SELECT count(*) FROM cpu_thread_utilization_per_period(
    2000000000, (SELECT utid FROM thread WHERE tid = 10))) AS thread_period,
  (SELECT count(*) FROM cpu_process_utilization_per_second(
    (SELECT upid FROM process WHERE pid = 10))) AS process_second,
  (SELECT count(*) FROM cpu_process_utilization_per_period(
    2000000000, (SELECT upid FROM process WHERE pid = 10))) AS process_period;
"""


class LinuxCpu(TestSuite):

  def test_cpu_utilization_per_second(self):
    return DiffTestBlueprint(
        trace=DataPath('example_android_trace_30s.pb'),
        query="""
        INCLUDE PERFETTO MODULE linux.cpu.utilization.system;

        SELECT * FROM cpu_utilization_per_second;
        """,
        out=Csv("""
        "ts","utilization","unnormalized_utilization"
        70000000000,0.004545,0.036362
        71000000000,0.022596,0.180764
        72000000000,0.163393,1.307146
        73000000000,0.453258,3.626062
        74000000000,0.527736,4.221890
        75000000000,0.390014,3.120112
        76000000000,0.433817,3.470539
        77000000000,0.201144,1.609153
        78000000000,0.280287,2.242299
        79000000000,0.345474,2.763794
        80000000000,0.303263,2.426105
        81000000000,0.488163,3.905302
        82000000000,0.080551,0.644412
        83000000000,0.362450,2.899601
        84000000000,0.076475,0.611801
        85000000000,0.110689,0.885514
        86000000000,0.681513,5.452106
        87000000000,0.808549,6.468389
        88000000000,0.942015,7.536117
        89000000000,0.481033,3.848267
        90000000000,0.453297,3.626379
        91000000000,0.280389,2.243113
        92000000000,0.006381,0.051049
        93000000000,0.030991,0.247932
        94000000000,0.032888,0.263105
        95000000000,0.028373,0.226986
        96000000000,0.063066,0.504529
        97000000000,0.023847,0.190773
        98000000000,0.011291,0.090328
        99000000000,0.024173,0.193383
        100000000000,0.001964,0.015711
        """))

  def test_cpu_process_utilization_per_second(self):
    return DiffTestBlueprint(
        trace=DataPath('example_android_trace_30s.pb'),
        query="""
        INCLUDE PERFETTO MODULE linux.cpu.utilization.process;

        SELECT *
        FROM cpu_process_utilization_per_second(10);
        """,
        out=Csv("""
        "ts","utilization","unnormalized_utilization"
        72000000000,0.000187,0.001495
        73000000000,0.000182,0.001460
        77000000000,0.000072,0.000579
        78000000000,0.000275,0.002204
        82000000000,0.000300,0.002404
        83000000000,0.000004,0.000034
        87000000000,0.000133,0.001065
        88000000000,0.000052,0.000416
        89000000000,0.000212,0.001697
        92000000000,0.000207,0.001658
        97000000000,0.000353,0.002823
        """))

  def test_cpu_thread_utilization_per_second(self):
    return DiffTestBlueprint(
        trace=DataPath('example_android_trace_30s.pb'),
        query="""
        INCLUDE PERFETTO MODULE linux.cpu.utilization.thread;

        SELECT *
        FROM cpu_thread_utilization_per_second(10);
        """,
        out=Csv("""
        "ts","utilization","unnormalized_utilization"
        70000000000,0.000024,0.000195
        72000000000,0.000025,0.000200
        73000000000,0.000053,0.000420
        74000000000,0.000044,0.000352
        75000000000,0.000058,0.000461
        76000000000,0.000075,0.000603
        77000000000,0.000051,0.000407
        78000000000,0.000047,0.000374
        79000000000,0.000049,0.000396
        80000000000,0.000084,0.000673
        81000000000,0.000041,0.000329
        82000000000,0.000048,0.000383
        83000000000,0.000040,0.000323
        84000000000,0.000018,0.000145
        85000000000,0.000053,0.000421
        86000000000,0.000121,0.000972
        87000000000,0.000049,0.000392
        88000000000,0.000036,0.000285
        89000000000,0.000033,0.000266
        90000000000,0.000050,0.000401
        91000000000,0.000025,0.000201
        92000000000,0.000009,0.000071
        """))

  def test_cpu_utilization_sparse_periods(self):
    # Two switches span three one-second periods.
    return DiffTestBlueprint(
        trace=Systrace("""# tracer: nop
#
  <idle>-0  (    0) [000] d..3 100.500000: sched_switch: prev_comm=swapper prev_pid=0 prev_prio=120 prev_state=R ==> next_comm=busy next_pid=10 next_prio=120
    busy-10 (   10) [000] d..3 103.000000: sched_switch: prev_comm=busy prev_pid=10 prev_prio=120 prev_state=S ==> next_comm=other next_pid=11 next_prio=120
        """),
        query="""
        INCLUDE PERFETTO MODULE linux.cpu.utilization.system;
        INCLUDE PERFETTO MODULE linux.cpu.utilization.thread;
        INCLUDE PERFETTO MODULE linux.cpu.utilization.process;

        SELECT 'system' AS scope, 1000000000 AS period, *
        FROM cpu_utilization_per_second
        UNION ALL
        SELECT 'system', 2000000000, *
        FROM cpu_utilization_per_period(2000000000)
        UNION ALL
        SELECT 'thread', 1000000000, *
        FROM cpu_thread_utilization_per_second(
          (SELECT utid FROM thread WHERE tid = 10))
        UNION ALL
        SELECT 'thread', 2000000000, *
        FROM cpu_thread_utilization_per_period(
          2000000000, (SELECT utid FROM thread WHERE tid = 10))
        UNION ALL
        SELECT 'process', 1000000000, *
        FROM cpu_process_utilization_per_second(
          (SELECT upid FROM process WHERE pid = 10))
        UNION ALL
        SELECT 'process', 2000000000, *
        FROM cpu_process_utilization_per_period(
          2000000000, (SELECT upid FROM process WHERE pid = 10))
        ORDER BY scope, period, ts;
        """,
        out=Csv("""
        "scope","period","ts","utilization","unnormalized_utilization"
        "process",1000000000,100000000000,0.500000,0.500000
        "process",1000000000,101000000000,1.000000,1.000000
        "process",1000000000,102000000000,1.000000,1.000000
        "process",2000000000,100000000000,0.750000,0.750000
        "process",2000000000,102000000000,0.500000,0.500000
        "system",1000000000,100000000000,0.500000,0.500000
        "system",1000000000,101000000000,1.000000,1.000000
        "system",1000000000,102000000000,1.000000,1.000000
        "system",2000000000,100000000000,0.750000,0.750000
        "system",2000000000,102000000000,0.500000,0.500000
        "thread",1000000000,100000000000,0.500000,0.500000
        "thread",1000000000,101000000000,1.000000,1.000000
        "thread",1000000000,102000000000,1.000000,1.000000
        "thread",2000000000,100000000000,0.750000,0.750000
        "thread",2000000000,102000000000,0.500000,0.500000
        """))

  def test_cpu_utilization_thread_migrates(self):
    # The next task on CPU 1 shares the 102-104 s period with busy.
    # Only system utilization should include its extra 250 ms.
    return DiffTestBlueprint(
        trace=TextProto("""
        packet {
          timestamp: 100000000000
          process_tree {
            processes { pid: 10 cmdline: "busy_process" }
            threads { tid: 10 tgid: 10 name: "busy" }
          }
        }
        packet { ftrace_events {
          cpu: 0
          event { timestamp: 100000000000 pid: 0 sched_switch {
            prev_pid: 0 prev_state: 0 next_comm: "busy" next_pid: 10
          }}
          event { timestamp: 101500000000 pid: 10 sched_switch {
            prev_pid: 10 prev_state: 0 next_comm: "swapper/0" next_pid: 0
          }}
        }}
        packet { ftrace_events {
          cpu: 1
          event { timestamp: 101500000000 pid: 0 sched_switch {
            prev_pid: 0 prev_state: 0 next_comm: "busy" next_pid: 10
          }}
          event { timestamp: 103000000000 pid: 10 sched_switch {
            prev_pid: 10 prev_state: 1 next_comm: "other" next_pid: 12
          }}
          event { timestamp: 103250000000 pid: 12 sched_switch {
            prev_pid: 12 prev_state: 1 next_comm: "swapper/1" next_pid: 0
          }}
        }}
        """),
        query="""
        INCLUDE PERFETTO MODULE linux.cpu.utilization.system;
        INCLUDE PERFETTO MODULE linux.cpu.utilization.thread;
        INCLUDE PERFETTO MODULE linux.cpu.utilization.process;

        SELECT 'system' AS scope, * FROM cpu_utilization_per_second
        UNION ALL
        SELECT 'thread', * FROM cpu_thread_utilization_per_second(
          (SELECT utid FROM thread WHERE name = 'busy'))
        UNION ALL
        SELECT 'process', * FROM cpu_process_utilization_per_second(
          (SELECT upid FROM process WHERE name = 'busy_process'))
        UNION ALL
        SELECT 'system_2s', * FROM cpu_utilization_per_period(2000000000)
        UNION ALL
        SELECT 'thread_2s', * FROM cpu_thread_utilization_per_period(
          2000000000, (SELECT utid FROM thread WHERE name = 'busy'))
        UNION ALL
        SELECT 'process_2s', * FROM cpu_process_utilization_per_period(
          2000000000, (SELECT upid FROM process WHERE name = 'busy_process'))
        ORDER BY scope, ts;
        """,
        out=Csv("""
        "scope","ts","utilization","unnormalized_utilization"
        "process",100000000000,0.500000,1.000000
        "process",101000000000,0.500000,1.000000
        "process",102000000000,0.500000,1.000000
        "process_2s",100000000000,0.500000,1.000000
        "process_2s",102000000000,0.250000,0.500000
        "system",100000000000,0.500000,1.000000
        "system",101000000000,0.500000,1.000000
        "system",102000000000,0.500000,1.000000
        "system",103000000000,0.125000,0.250000
        "system_2s",100000000000,0.500000,1.000000
        "system_2s",102000000000,0.312500,0.625000
        "thread",100000000000,0.500000,1.000000
        "thread",101000000000,0.500000,1.000000
        "thread",102000000000,0.500000,1.000000
        "thread_2s",100000000000,0.500000,1.000000
        "thread_2s",102000000000,0.250000,0.500000
        """))

  def test_cpu_utilization_excludes_unfinished_slices(self):
    # In a 100 ns period, counting dur = -1 would change 0.50 to 0.49.
    return DiffTestBlueprint(
        trace=TextProto("""
        packet {
          timestamp: 100
          process_tree {
            processes { pid: 10 cmdline: "busy_process" }
            threads { tid: 10 tgid: 10 name: "busy_main" }
            threads { tid: 11 tgid: 10 name: "busy_worker" }
          }
        }
        packet { ftrace_events {
          cpu: 0
          event { timestamp: 100 pid: 0 sched_switch {
            prev_pid: 0 prev_state: 0 next_comm: "busy_main" next_pid: 10
          }}
          event { timestamp: 150 pid: 10 sched_switch {
            prev_pid: 10 prev_state: 1 next_comm: "swapper/0" next_pid: 0
          }}
          event { timestamp: 175 pid: 0 sched_switch {
            prev_pid: 0 prev_state: 0 next_comm: "busy_main" next_pid: 10
          }}
        }}
        packet { ftrace_events {
          cpu: 1
          event { timestamp: 100 pid: 0 sched_switch {
            prev_pid: 0 prev_state: 0 next_comm: "busy_worker" next_pid: 11
          }}
          event { timestamp: 150 pid: 11 sched_switch {
            prev_pid: 11 prev_state: 1 next_comm: "swapper/1" next_pid: 0
          }}
          event { timestamp: 175 pid: 0 sched_switch {
            prev_pid: 0 prev_state: 0 next_comm: "busy_worker" next_pid: 11
          }}
        }}
        """),
        query="""
        INCLUDE PERFETTO MODULE linux.cpu.utilization.system;
        INCLUDE PERFETTO MODULE linux.cpu.utilization.thread;
        INCLUDE PERFETTO MODULE linux.cpu.utilization.process;

        SELECT 'system' AS scope, * FROM cpu_utilization_per_period(100)
        UNION ALL
        SELECT 'thread', * FROM cpu_thread_utilization_per_period(
          100, (SELECT utid FROM thread WHERE name = 'busy_main'))
        UNION ALL
        SELECT 'process', * FROM cpu_process_utilization_per_period(
          100, (SELECT upid FROM process WHERE name = 'busy_process'))
        ORDER BY scope, ts;
        """,
        out=Csv("""
        "scope","ts","utilization","unnormalized_utilization"
        "process",100,0.500000,1.000000
        "system",100,0.500000,1.000000
        "thread",100,0.250000,0.500000
        """))

  def test_cpu_utilization_unfinished_before_completed_slice(self):
    # The missing switch from tid 10 to tid 11 leaves tid 10 unfinished.
    return DiffTestBlueprint(
        trace=TextProto("""
        packet {
          timestamp: 125
          process_tree {
            processes { pid: 12 cmdline: "workload" }
            threads { tid: 10 tgid: 12 name: "unfinished" }
            threads { tid: 12 tgid: 12 name: "completed" }
          }
        }
        packet { ftrace_events {
          cpu: 0
          event { timestamp: 125 pid: 0 sched_switch {
            prev_pid: 0 prev_state: 0 next_comm: "unfinished" next_pid: 10
          }}
          event { timestamp: 150 pid: 11 sched_switch {
            prev_pid: 11 prev_state: 1 next_comm: "completed" next_pid: 12
          }}
          event { timestamp: 250 pid: 12 sched_switch {
            prev_pid: 12 prev_state: 1 next_comm: "swapper/0" next_pid: 0
          }}
        }}
        """),
        query="""
        INCLUDE PERFETTO MODULE linux.cpu.utilization.system;
        INCLUDE PERFETTO MODULE linux.cpu.utilization.thread;
        INCLUDE PERFETTO MODULE linux.cpu.utilization.process;

        WITH utilization AS (
          SELECT 'system' AS scope, * FROM cpu_utilization_per_period(100)
          UNION ALL
          SELECT 'thread', * FROM cpu_thread_utilization_per_period(
            100, (SELECT utid FROM thread WHERE name = 'completed'))
          UNION ALL
          SELECT 'process', * FROM cpu_process_utilization_per_period(
            100, (SELECT upid FROM process WHERE name = 'workload'))
        )
        SELECT *, (
          SELECT count(*) FROM sched
          WHERE dur = -1 AND utid IN (
            SELECT utid FROM thread WHERE name = 'unfinished')
        ) AS unfinished_slices
        FROM utilization
        ORDER BY scope, ts;
        """,
        out=Csv("""
        "scope","ts","utilization","unnormalized_utilization","unfinished_slices"
        "process",100,0.500000,0.500000,1
        "process",200,0.500000,0.500000,1
        "system",100,0.500000,0.500000,1
        "system",200,0.500000,0.500000,1
        "thread",100,0.500000,0.500000,1
        "thread",200,0.500000,0.500000,1
        """))

  def test_cpu_utilization_only_unfinished_slices(self):
    return DiffTestBlueprint(
        trace=TextProto("""
        packet {
          timestamp: 100100000000
          process_tree {
            processes { pid: 10 cmdline: "busy_process" }
            threads { tid: 10 tgid: 10 name: "busy" }
          }
        }
        packet { ftrace_events {
          cpu: 0
          event { timestamp: 100100000000 pid: 0 sched_switch {
            prev_pid: 0 prev_state: 0 next_comm: "busy" next_pid: 10
          }}
        }}
        """),
        query=_UTILIZATION_COUNTS,
        out=Csv("""
        "unfinished","system_second","system_period","thread_second","thread_period","process_second","process_period"
        1,0,0,0,0,0,0
        """))

  def test_cpu_utilization_empty_trace(self):
    return DiffTestBlueprint(
        trace=TextProto(""),
        query=_UTILIZATION_COUNTS,
        out=Csv("""
        "unfinished","system_second","system_period","thread_second","thread_period","process_second","process_period"
        0,0,0,0,0,0,0
        """))

  def test_cpu_utilization_idle_only(self):
    return DiffTestBlueprint(
        trace=TextProto("""
        packet { ftrace_events {
          cpu: 0
          event { timestamp: 100000000000 pid: 0 sched_switch {
            prev_pid: 0 prev_state: 0 next_comm: "swapper/0" next_pid: 0
          }}
          event { timestamp: 101000000000 pid: 0 sched_switch {
            prev_pid: 0 prev_state: 0 next_comm: "swapper/0" next_pid: 0
          }}
        }}
        """),
        query="""
        INCLUDE PERFETTO MODULE linux.cpu.utilization.system;

        SELECT 'idle_input' AS source, count(*) AS count
        FROM sched
        WHERE dur > 0 AND utid IN (SELECT utid FROM thread WHERE is_idle)
        UNION ALL
        SELECT 'system_second', count(*) FROM cpu_utilization_per_second
        UNION ALL
        SELECT 'system_period', count(*) FROM cpu_utilization_per_period(2000000000)
        ORDER BY source;
        """,
        out=Csv("""
        "source","count"
        "idle_input",1
        "system_period",0
        "system_second",0
        """))

  def test_cpu_utilization_overlapping_slices(self):
    return DiffTestBlueprint(
        trace=TextProto(""),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        INCLUDE PERFETTO MODULE linux.cpu.utilization.general;

        WITH intervals(ts, ts_end) AS (
          -- Zero and unknown durations must leave their periods empty.
          VALUES (105, 125), (112, 114), (95, 103), (128, 135),
                 (95, 100), (130, 135), (140, 140), (151, 150)
        )
        SELECT ts, unnormalized_utilization
        FROM _cpu_avg_utilization_per_period!(10, intervals)
        ORDER BY ts;
        """,
        out=Csv("""
        "ts","unnormalized_utilization"
        90,1.000000
        100,0.800000
        110,1.200000
        120,0.700000
        130,1.000000
        """))

  def test_cpu_utilization_period_boundaries(self):
    # Above 2^53, floating-point rounding can shift a period boundary.
    return DiffTestBlueprint(
        trace=TextProto(""),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        INCLUDE PERFETTO MODULE linux.cpu.utilization.general;

        WITH intervals(ts, ts_end) AS (
          VALUES (0, 7), (7, 14), (21, 28),
                 (9007199254741103, 9007199254741126)
        )
        SELECT ts, unnormalized_utilization
        FROM _cpu_avg_utilization_per_period!(7, intervals)
        ORDER BY ts;
        """,
        out=Csv("""
        "ts","unnormalized_utilization"
        0,1.000000
        7,1.000000
        21,1.000000
        9007199254741100,0.571429
        9007199254741107,1.000000
        9007199254741114,1.000000
        9007199254741121,0.714286
        """))

  def test_cpu_utilization_large_period(self):
    # The second period ends past INT64_MAX, even though the slice fits.
    return DiffTestBlueprint(
        trace=TextProto(""),
        query="""
        PERFETTO PRAGMA pipelines = 1;
        INCLUDE PERFETTO MODULE linux.cpu.utilization.general;

        WITH intervals(ts, ts_end) AS (
          VALUES (4999999999999999999, 5000000000000000001)
        )
        SELECT ts, unnormalized_utilization * 5e18 AS runtime
        FROM _cpu_avg_utilization_per_period!(5000000000000000000, intervals)
        ORDER BY ts;
        """,
        out=Csv("""
        "ts","runtime"
        0,1.000000
        5000000000000000000,1.000000
        """))

  def test_cpu_cycles(self):
    return DiffTestBlueprint(
        trace=DataPath('android_postboot_unlock.pftrace'),
        query=("""
             INCLUDE PERFETTO MODULE linux.cpu.utilization.system;

             SELECT
              millicycles,
              megacycles,
              runtime,
              min_freq,
              max_freq,
              avg_freq
             FROM cpu_cycles;
             """),
        out=Csv("""
        "millicycles","megacycles","runtime","min_freq","max_freq","avg_freq"
        36093928491870,36093,17131594098,500000,2850000,2106863
            """))

  def test_cpu_cycles_in_interval(self):
    return DiffTestBlueprint(
        trace=DataPath('android_cpu_eos.pb'),
        query=("""
             INCLUDE PERFETTO MODULE linux.cpu.utilization.system;

             SELECT
              millicycles,
              megacycles,
              runtime,
              awake_runtime,
              min_freq,
              max_freq,
              avg_freq
             FROM cpu_cycles_in_interval(TRACE_START(), TRACE_DUR() / 10);
             """),
        out=Csv("""
          "millicycles","megacycles","runtime","awake_runtime","min_freq","max_freq","avg_freq"
          31636287288,31,76193077,76193077,614400,1708800,660492
            """))

  def test_cpu_utilization_in_interval(self):
    return DiffTestBlueprint(
        trace=DataPath('android_cpu_eos.pb'),
        query=("""
             INCLUDE PERFETTO MODULE linux.cpu.utilization.system;

             SELECT
              awake_dur,
              awake_utilization,
              awake_unnormalized_utilization
             FROM cpu_utilization_in_interval(TRACE_START(), TRACE_DUR());
             """),
        out=Csv("""
          "awake_dur","awake_utilization","awake_unnormalized_utilization"
          7814964417,22.490000,89.960000
            """))

  def test_cpu_cycles_per_cpu(self):
    return DiffTestBlueprint(
        trace=DataPath('android_postboot_unlock.pftrace'),
        query=("""
             INCLUDE PERFETTO MODULE linux.cpu.utilization.system;

             SELECT
              cpu,
              millicycles,
              megacycles,
              runtime,
              min_freq,
              max_freq,
              avg_freq
             FROM cpu_cycles_per_cpu;
             """),
        out=Csv("""
          "cpu","millicycles","megacycles","runtime","min_freq","max_freq","avg_freq"
          0,4007488375822,4007,2260291804,930000,1803000,1772996
          1,3985923237512,3985,2247149674,930000,1803000,1773769
          2,4047926756581,4047,2276274170,930000,1803000,1778312
          3,3992276081242,3992,2248956757,930000,1803000,1775168
          4,5134318459625,5134,2203887266,553000,2348000,2329665
          5,5615703220380,5615,2438499077,553000,2348000,2302934
          6,4715590442538,4715,1737264802,500000,2850000,2714377
          7,4594701918170,4594,1719270548,500000,2850000,2672472
            """))

  def test_cpu_cycles_per_cpu_in_interval(self):
    return DiffTestBlueprint(
        trace=DataPath('android_cpu_eos.pb'),
        query=("""
             INCLUDE PERFETTO MODULE linux.cpu.utilization.system;

             SELECT
              cpu,
              millicycles,
              megacycles,
              runtime,
              min_freq,
              max_freq,
              avg_freq
             FROM cpu_cycles_per_cpu_in_interval(TRACE_START(), TRACE_DUR() / 10);
             """),
        out=Csv("""
          "cpu","millicycles","megacycles","runtime","min_freq","max_freq","avg_freq"
          0,27811901835,27,50296201,614400,1708800,665261
          1,2893791427,2,4709947,614400,614400,614523
          2,177750720,0,3718178,864000,864000,867076
          3,752843306,0,17468751,614400,864000,640717
            """))

  def test_cpu_cycles_per_thread(self):
    return DiffTestBlueprint(
        trace=DataPath('android_cpu_eos.pb'),
        query=("""
             INCLUDE PERFETTO MODULE linux.cpu.utilization.thread;

             SELECT
              utid,
              millicycles,
              megacycles,
              runtime,
              min_freq,
              max_freq,
              avg_freq
             FROM cpu_cycles_per_thread
             WHERE utid < 10
             """),
        out=Csv("""
        "utid","millicycles","megacycles","runtime","min_freq","max_freq","avg_freq"
        1,39042295612,39,28747861,614400,1708800,1358134
        2,286312857,0,167552,1708800,1708800,1714448
        8,124651656403,124,99592232,614400,1708800,1251623
            """))

  def test_cpu_cycles_per_thread_in_interval(self):
    return DiffTestBlueprint(
        trace=DataPath('android_cpu_eos.pb'),
        query=("""
             INCLUDE PERFETTO MODULE linux.cpu.utilization.thread;

             SELECT
              utid,
              millicycles,
              megacycles,
              runtime,
              awake_runtime,
              min_freq,
              max_freq,
              avg_freq
             FROM cpu_cycles_per_thread_in_interval(TRACE_START(), TRACE_DUR() / 10)
             WHERE utid < 100
             """),
        out=Csv("""
            "utid","millicycles","megacycles","runtime","awake_runtime","min_freq","max_freq","avg_freq"
            1,1226879384,1,1996874,1996874,614400,614400,614669
            14,1247778191,1,2446930,2446930,614400,614400,614669
            15,1407232193,1,2384063,2384063,614400,614400,614511
            16,505278870,0,1142238,1142238,614400,614400,614694
            30,29888102,0,48646,48646,614400,614400,622668
            37,"[NULL]","[NULL]",222814,222814,"[NULL]","[NULL]","[NULL]"
            38,"[NULL]","[NULL]",2915520,2915520,"[NULL]","[NULL]","[NULL]"
            45,"[NULL]","[NULL]",2744688,2744688,"[NULL]","[NULL]","[NULL]"
            54,"[NULL]","[NULL]",8614114,8614114,"[NULL]","[NULL]","[NULL]"
            61,151616101,0,246771,246771,614400,614400,616325
            62,58740000,0,8307552,8307552,1708800,1708800,1727647
            92,243675648,0,962397,962397,864000,864000,864098
            """))

  def test_cpu_cycles_per_thread_per_cpu(self):
    return DiffTestBlueprint(
        trace=DataPath('android_cpu_eos.pb'),
        query=("""
             INCLUDE PERFETTO MODULE linux.cpu.utilization.thread;

             SELECT
              utid,
              cpu,
              millicycles,
              megacycles,
              runtime,
              min_freq,
              max_freq,
              avg_freq
             FROM cpu_cycles_per_thread_per_cpu
             WHERE utid < 10
             """),
        out=Csv("""
        "utid","cpu","millicycles","megacycles","runtime","min_freq","max_freq","avg_freq"
        1,0,21613219642,21,17794320,614400,1708800,1214635
        1,1,2497607711,2,1461615,1708800,1708800,1709519
        1,2,4364824719,4,3151458,614400,1708800,1385218
        1,3,10566643540,10,6340468,1363200,1708800,1666663
        2,3,286312857,0,167552,1708800,1708800,1714448
        8,0,46170039382,46,43358479,614400,1708800,1064856
        8,1,14938296493,14,9838169,614400,1708800,1518428
        8,2,47599704832,47,35501050,614400,1708800,1340798
        8,3,15943615696,15,10894534,614400,1708800,1463522
        """))

  def test_cpu_cycles_per_thread_per_cpu_in_interval(self):
    return DiffTestBlueprint(
        trace=DataPath('android_cpu_eos.pb'),
        query=("""
           INCLUDE PERFETTO MODULE linux.cpu.utilization.thread;

           SELECT
            utid,
            cpu,
            millicycles,
            megacycles,
            runtime,
            min_freq,
            max_freq,
            avg_freq
           FROM cpu_cycles_per_thread_per_cpu_in_interval(TRACE_START(), TRACE_DUR() / 10)
           WHERE utid < 100
           """),
        out=Csv("""
          "utid","cpu","millicycles","megacycles","runtime","min_freq","max_freq","avg_freq"
          1,0,1226879384,1,1996874,614400,614400,614669
          14,0,1133538499,1,2049326,614400,614400,614717
          14,1,114239692,0,185937,614400,614400,617511
          14,2,"[NULL]","[NULL]",211667,"[NULL]","[NULL]","[NULL]"
          15,0,980352605,0,1595626,614400,614400,614641
          15,1,426879588,0,694791,614400,614400,615100
          15,3,"[NULL]","[NULL]",93646,"[NULL]","[NULL]","[NULL]"
          16,0,505278870,0,822394,614400,614400,614694
          16,2,"[NULL]","[NULL]",319844,"[NULL]","[NULL]","[NULL]"
          30,1,29888102,0,48646,614400,614400,622668
          37,0,"[NULL]","[NULL]",157397,"[NULL]","[NULL]","[NULL]"
          37,2,"[NULL]","[NULL]",65417,"[NULL]","[NULL]","[NULL]"
          38,2,"[NULL]","[NULL]",2915520,"[NULL]","[NULL]","[NULL]"
          45,0,"[NULL]","[NULL]",2690990,"[NULL]","[NULL]","[NULL]"
          45,3,"[NULL]","[NULL]",53698,"[NULL]","[NULL]","[NULL]"
          54,0,"[NULL]","[NULL]",3688906,"[NULL]","[NULL]","[NULL]"
          54,3,"[NULL]","[NULL]",4925208,"[NULL]","[NULL]","[NULL]"
          61,0,151616101,0,246771,614400,614400,616325
          62,0,58740000,0,34375,1708800,1708800,1727647
          62,3,"[NULL]","[NULL]",8273177,"[NULL]","[NULL]","[NULL]"
          92,0,243675648,0,962397,864000,864000,864098
          """))

  def test_cpu_thread_utilization_in_interval(self):
    return DiffTestBlueprint(
        trace=DataPath('android_cpu_eos.pb'),
        query=("""
              INCLUDE PERFETTO MODULE linux.cpu.utilization.thread;

              SELECT
                upid,
                utid,
                thread_name,
                awake_dur,
                awake_utilization,
                awake_unnormalized_utilization
              FROM cpu_thread_utilization_in_interval(TRACE_START(), TRACE_DUR())
              WHERE thread_name LIKE 'kswapd%'
              """),
        out=Csv("""
            "upid","utid","thread_name","awake_dur","awake_utilization","awake_unnormalized_utilization"
            62,62,"kswapd0",125991305,0.362560,1.450240
              """))

  def test_cpu_cycles_per_process(self):
    return DiffTestBlueprint(
        trace=DataPath('android_cpu_eos.pb'),
        query=("""
             INCLUDE PERFETTO MODULE linux.cpu.utilization.process;

             SELECT
              upid,
              millicycles,
              megacycles,
              runtime,
              min_freq,
              max_freq,
              avg_freq
             FROM cpu_cycles_per_process
             WHERE upid < 10
             """),
        out=Csv("""
        "upid","millicycles","megacycles","runtime","min_freq","max_freq","avg_freq"
        1,79550724630,79,56977346,614400,1708800,1396190
        2,286312857,0,167552,1708800,1708800,1714448
        8,124651656403,124,99592232,614400,1708800,1251623
            """))

  def test_cpu_cycles_per_process_in_interval(self):
    return DiffTestBlueprint(
        trace=DataPath('android_cpu_eos.pb'),
        query=("""
             INCLUDE PERFETTO MODULE linux.cpu.utilization.process;

             SELECT
              upid,
              millicycles,
              megacycles,
              runtime,
              awake_runtime,
              min_freq,
              max_freq,
              avg_freq
             FROM cpu_cycles_per_process_in_interval(TRACE_START(), TRACE_DUR() / 10)
             WHERE upid < 30;
             """),
        out=Csv("""
          "upid","millicycles","megacycles","runtime","awake_runtime","min_freq","max_freq","avg_freq"
          1,2163648305,2,3521563,3521563,614400,614400,614498
          14,1247778191,1,2446930,2446930,614400,614400,614669
          15,1407232193,1,2384063,2384063,614400,614400,614511
          16,505278870,0,1142238,1142238,614400,614400,614694
            """))

  def test_cpu_process_utilization_in_interval(self):
    return DiffTestBlueprint(
        trace=DataPath('android_cpu_eos.pb'),
        query=("""
             INCLUDE PERFETTO MODULE linux.cpu.utilization.process;

             SELECT
              upid,
              process_name,
              awake_dur,
              awake_utilization,
              awake_unnormalized_utilization
             FROM cpu_process_utilization_in_interval(TRACE_START(), TRACE_DUR())
             WHERE process_name LIKE 'kswapd%';
             """),
        out=Csv("""
          "upid","process_name","awake_dur","awake_utilization","awake_unnormalized_utilization"
          62,"kswapd0",125991305,0.362560,1.450240
            """))

  def test_cpu_cycles_per_thread_slice(self):
    return DiffTestBlueprint(
        trace=DataPath('android_postboot_unlock.pftrace'),
        query=("""
             INCLUDE PERFETTO MODULE linux.cpu.utilization.slice;

             SELECT
              id,
              utid,
              millicycles,
              megacycles
             FROM cpu_cycles_per_thread_slice
             WHERE millicycles IS NOT NULL
             ORDER BY id
             LIMIT 10
             """),
        out=Csv("""
        "id","utid","millicycles","megacycles"
        110,17,13022368,0
        121,17,9618704,0
        125,6,6375728,0
        126,6,8699728,0
        128,6,5565648,0
        129,6,5565648,0
        146,24,6916224,0
        151,26,5296064,0
        203,17,150060016,0
        214,6,7132688,0
            """))

  def test_cpu_cycles_per_thread_slice_in_interval(self):
    return DiffTestBlueprint(
        trace=DataPath('android_postboot_unlock.pftrace'),
        query=("""
             INCLUDE PERFETTO MODULE linux.cpu.utilization.slice;

             SELECT
              id,
              utid,
              millicycles,
              megacycles
             FROM cpu_cycles_per_thread_slice_in_interval(TRACE_START(), TRACE_DUR() / 10)
             WHERE millicycles IS NOT NULL
             ORDER BY id
             LIMIT 10
             """),
        out=Csv("""
        "id","utid","millicycles","megacycles"
        110,17,13022368,0
        121,17,9618704,0
        125,6,6375728,0
        126,6,8699728,0
        128,6,5565648,0
        129,6,5565648,0
        146,24,6916224,0
        151,26,5296064,0
        203,17,150060016,0
        214,6,7132688,0
            """))

  # Test CPU frequency counter grouping.
  def test_cpu_eos_counters_freq(self):
    return DiffTestBlueprint(
        trace=DataPath('android_cpu_eos.pb'),
        query=("""
          INCLUDE PERFETTO MODULE linux.cpu.frequency;
          select
            freq,
            cpu,
            sum(dur) as dur
          from cpu_frequency_counters
          GROUP BY freq, cpu
        """),
        out=Csv("""
          "freq","cpu","dur"
          614400,0,4755967239
          614400,1,4755971561
          614400,2,4755968228
          614400,3,4755964320
          864000,0,442371195
          864000,1,442397134
          864000,2,442417916
          864000,3,442434530
          1363200,0,897122398
          1363200,1,897144167
          1363200,2,897180154
          1363200,3,897216772
          1708800,0,2553979530
          1708800,1,2553923073
          1708800,2,2553866772
          1708800,3,2553814688
        """))

  # Test CPU idle state counter grouping.
  def test_cpu_eos_counters_idle(self):
    return DiffTestBlueprint(
        trace=DataPath('android_cpu_eos.pb'),
        query=("""
             INCLUDE PERFETTO MODULE linux.cpu.idle;
             select
               idle,
               cpu,
               sum(dur) as dur
             from cpu_idle_counters
             GROUP BY idle, cpu
             """),
        out=Csv("""
          "idle","cpu","dur"
          -1,0,2839828332
          -1,1,1977033843
          -1,2,1800498713
          -1,3,1884366297
          0,0,1833971336
          0,1,2285260950
          0,2,1348416182
          0,3,1338508968
          1,0,4013820433
          1,1,4386917600
          1,2,5532102915
          1,3,5462026920
        """))

  def test_linux_cpu_idle_stats(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
          packet {
            ftrace_events {
              cpu: 0
              event: {
                timestamp: 200000000000
                pid: 2
                cpu_frequency: {
                  state : 1704000
                  cpu_id: 0
                }
              }
              event: {
                timestamp: 200000000000
                pid: 2
                cpu_idle: {
                  state: 4294967295
                  cpu_id: 0
                }
              }
              event {
                timestamp: 200001000000
                pid: 2
                cpu_idle: {
                  state : 1
                  cpu_id: 0
                }
              }
              event: {
                timestamp: 200002000000
                pid  : 2
                cpu_idle: {
                  state : 4294967295
                  cpu_id: 0
                }
              }
              event {
                timestamp: 200003000000
                pid: 2
                cpu_idle: {
                  state : 1
                  cpu_id: 0
                }
              }
              event: {
                timestamp: 200004000000
                pid: 2
                cpu_idle: {
                  state : 4294967295
                  cpu_id: 0
                }
              }
              event: {
                timestamp: 200005000000
                pid: 2
                cpu_frequency: {
                  state: 300000
                  cpu_id: 0
                }
              }
            }
            trusted_uid: 9999
            trusted_packet_sequence_id: 2
          }
         """),
        query="""
         INCLUDE PERFETTO MODULE linux.cpu.idle_stats;
         SELECT * FROM cpu_idle_stats;
         """,
        out=Csv("""
         "cpu","state","count","dur","avg_dur","idle_percent"
         0,2,2,2000000,1000000,40.000000
         """))

  def test_linux_per_cpu_idle_time_in_state(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          sys_stats {
            cpuidle_state {
              cpu_id: 0
              cpuidle_state_entry {
                state: "C8"
                duration_us: 1000000
              }
            }
          }
          timestamp: 200000000000
          trusted_packet_sequence_id: 2
        }
        packet {
          sys_stats {
            cpuidle_state {
              cpu_id: 1
              cpuidle_state_entry {
                state: "C8"
                duration_us: 1000000
              }
            }
          }
          timestamp: 200000000000
          trusted_packet_sequence_id: 2
        }
        packet {
          sys_stats {
            cpuidle_state {
              cpu_id: 0
              cpuidle_state_entry {
                state: "C8"
                duration_us: 1000100
              }
            }
          }
          timestamp: 200001000000
          trusted_packet_sequence_id: 2
        }
        packet {
          sys_stats {
            cpuidle_state {
              cpu_id: 1
              cpuidle_state_entry {
                state: "C8"
                duration_us: 1000100
              }
            }
          }
          timestamp: 200001000000
          trusted_packet_sequence_id: 2
        }
        packet {
          sys_stats {
            cpuidle_state {
              cpu_id: 0
              cpuidle_state_entry {
                state: "C8"
                duration_us: 1000200
              }
            }
          }
          timestamp: 200002000000
          trusted_packet_sequence_id: 2
        }
        packet {
          sys_stats {
            cpuidle_state {
              cpu_id: 1
              cpuidle_state_entry {
                state: "C8"
                duration_us: 1000200
              }
            }
          }
          timestamp: 200002000000
          trusted_packet_sequence_id: 2
        }
         """),
        query="""
         INCLUDE PERFETTO MODULE linux.cpu.idle_time_in_state;
         SELECT * FROM linux_per_cpu_idle_time_in_state_counters;
         """,
        out=Csv("""
          "ts","machine_id","state","cpu","idle_percentage","total_residency","time_slice"
          200001000000,0,"C8",0,10.000000,100.000000,1000
          200002000000,0,"C8",0,10.000000,100.000000,1000
          200001000000,0,"C8",1,10.000000,100.000000,1000
          200002000000,0,"C8",1,10.000000,100.000000,1000
          200001000000,0,"C0",0,90.000000,900.000000,1000
          200001000000,0,"C0",1,90.000000,900.000000,1000
          200002000000,0,"C0",0,90.000000,900.000000,1000
          200002000000,0,"C0",1,90.000000,900.000000,1000
         """))

  def test_linux_cpu_idle_time_in_state(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          sys_stats {
            cpuidle_state {
              cpu_id: 0
              cpuidle_state_entry {
                state: "C8"
                duration_us: 1000000
              }
            }
          }
          timestamp: 200000000000
          trusted_packet_sequence_id: 2
        }
        packet {
          sys_stats {
            cpuidle_state {
              cpu_id: 0
              cpuidle_state_entry {
                state: "C8"
                duration_us: 1000100
              }
            }
          }
          timestamp: 200001000000
          trusted_packet_sequence_id: 2
        }
        packet {
          sys_stats {
            cpuidle_state {
              cpu_id: 0
              cpuidle_state_entry {
                state: "C8"
                duration_us: 1000200
              }
            }
          }
          timestamp: 200002000000
          trusted_packet_sequence_id: 2
        }
         """),
        query="""
         INCLUDE PERFETTO MODULE linux.cpu.idle_time_in_state;
         SELECT * FROM linux_cpu_idle_time_in_state_counters;
         """,
        out=Csv("""
          "ts","machine_id","state","idle_percentage","total_residency","time_slice"
          200001000000,0,"C0",90.000000,900.000000,1000
          200001000000,0,"C8",10.000000,100.000000,1000
          200002000000,0,"C0",90.000000,900.000000,1000
          200002000000,0,"C8",10.000000,100.000000,1000
         """))
