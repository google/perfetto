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

from python.generators.diff_tests.testing import Csv, TextProto
from python.generators.diff_tests.testing import DiffTestBlueprint
from python.generators.diff_tests.testing import TestSuite


class CompactPower(TestSuite):

  def test_compact_power_counters(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          ftrace_events {
            cpu: 2
            compact_power {
              idle_timestamp: 1000
              idle_timestamp: 500
              idle_timestamp: 750
              # idle_state is stored as (state + 1) mod 2^32:
              # 1 -> 0 (C0), 0 -> 4294967295 (active/exit), 2 -> 1 (C1).
              idle_state: 1
              idle_state: 0
              idle_state: 2
              freq_timestamp: 1100
              freq_timestamp: 900
              freq_state: 1800000
              freq_state: 2400000
              # Shared policy / cross-CPU frequency updates: cpu_id != bundle cpu.
              freq_cpu_id: 0
              freq_cpu_id: 2
            }
          }
        }
        """),
        query="""
        SELECT
          t.name,
          t.cpu,
          c.ts,
          CAST(c.value AS INT) AS value
        FROM counter c
        JOIN cpu_counter_track t ON c.track_id = t.id
        ORDER BY t.name, t.cpu, c.ts
        """,
        out=Csv("""
        "name","cpu","ts","value"
        "cpufreq",0,1100,1800000
        "cpufreq",2,2000,2400000
        "cpuidle",2,1000,0
        "cpuidle",2,1500,4294967295
        "cpuidle",2,2250,1
        """))

  def test_compact_power_raw_ftrace_events(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          ftrace_events {
            cpu: 2
            compact_power {
              idle_timestamp: 1000
              idle_timestamp: 500
              idle_state: 0
              idle_state: 2
              freq_timestamp: 1200
              freq_state: 1800000
              freq_cpu_id: 0
            }
          }
        }
        """),
        query="""
        SELECT
          e.ts,
          e.name,
          e.cpu AS bundle_cpu,
          EXTRACT_ARG(e.arg_set_id, 'state') AS state,
          EXTRACT_ARG(e.arg_set_id, 'cpu_id') AS cpu_id
        FROM ftrace_event e
        ORDER BY e.ts, e.name
        """,
        out=Csv("""
        "ts","name","bundle_cpu","state","cpu_id"
        1000,"cpu_idle",2,4294967295,2
        1200,"cpu_frequency",2,1800000,0
        1500,"cpu_idle",2,1,2
        """))

  def test_compact_power_parse_errors(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          ftrace_events {
            cpu: 0
            compact_power {
              # Mismatched idle lengths (2 timestamps vs 1 state).
              idle_timestamp: 1000
              idle_timestamp: 500
              idle_state: 1
              # Mismatched freq lengths (1 timestamp vs 2 states vs 1 cpu_id).
              freq_timestamp: 2000
              freq_state: 1800000
              freq_state: 2400000
              freq_cpu_id: 0
            }
          }
        }
        """),
        query="""
        SELECT name, value
        FROM stats
        WHERE name = 'compact_power_has_parse_errors'
        """,
        out=Csv("""
        "name","value"
        "compact_power_has_parse_errors",2
        """))

  def test_compact_power_out_of_range_freq_cpu_id(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          ftrace_events {
            cpu: 0
            compact_power {
              freq_timestamp: 1000
              freq_timestamp: 500
              freq_state: 1800000
              freq_state: 2400000
              # Second entry has an out-of-range target CPU ID (> kMaxCpuCount).
              freq_cpu_id: 0
              freq_cpu_id: 5000
            }
          }
        }
        """),
        query="""
        SELECT 'counter' AS kind, CAST(c.value AS INT) AS val
        FROM counter c
        JOIN cpu_counter_track t ON c.track_id = t.id
        WHERE t.name = 'cpufreq'
        UNION ALL
        SELECT 'parse_errors' AS kind, value AS val
        FROM stats
        WHERE name = 'compact_power_has_parse_errors'
        ORDER BY kind
        """,
        out=Csv("""
        "kind","val"
        "counter",1800000
        "parse_errors",1
        """))

  def test_compact_power_idle_only_and_freq_only(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          ftrace_events {
            cpu: 1
            compact_power {
              idle_timestamp: 1000
              idle_state: 0
            }
          }
        }
        packet {
          ftrace_events {
            cpu: 1
            compact_power {
              freq_timestamp: 2000
              freq_state: 1500000
              freq_cpu_id: 1
            }
          }
        }
        """),
        query="""
        SELECT t.name, t.cpu, c.ts, CAST(c.value AS INT) AS value
        FROM counter c
        JOIN cpu_counter_track t ON c.track_id = t.id
        UNION ALL
        SELECT name, 0, 0, value
        FROM stats
        WHERE name = 'compact_power_has_parse_errors'
        ORDER BY name, ts
        """,
        out=Csv("""
        "name","cpu","ts","value"
        "compact_power_has_parse_errors",0,0,0
        "cpufreq",1,2000,1500000
        "cpuidle",1,1000,4294967295
        """))

  def test_compact_power_hard_drop_before_tracing_start(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000
          service_event {
            tracing_started: true
          }
        }
        packet {
          ftrace_events {
            cpu: 0
            compact_power {
              idle_timestamp: 500
              idle_timestamp: 700
              idle_state: 1
              idle_state: 0
              freq_timestamp: 600
              freq_timestamp: 700
              freq_state: 1000000
              freq_state: 2000000
              freq_cpu_id: 0
              freq_cpu_id: 0
            }
          }
        }
        """),
        query="""
        SELECT 'counter' AS kind, t.name, c.ts, CAST(c.value AS INT) AS val
        FROM counter c
        JOIN cpu_counter_track t ON c.track_id = t.id
        UNION ALL
        SELECT 'raw' AS kind, e.name, e.ts, EXTRACT_ARG(e.arg_set_id, 'state') AS val
        FROM ftrace_event e
        UNION ALL
        SELECT 'stat' AS kind, name, 0, value
        FROM stats
        WHERE name = 'ftrace_packet_before_tracing_start'
        ORDER BY kind, name, ts
        """,
        out=Csv("""
        "kind","name","ts","val"
        "counter","cpufreq",1300,2000000
        "counter","cpuidle",1200,4294967295
        "raw","cpu_frequency",1300,2000000
        "raw","cpu_idle",1200,4294967295
        "stat","ftrace_packet_before_tracing_start",0,2
        """))
