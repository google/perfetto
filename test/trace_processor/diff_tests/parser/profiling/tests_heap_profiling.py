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

from python.generators.diff_tests.testing import Path, DataPath, Metric
from python.generators.diff_tests.testing import Csv, Json, TextProto
from python.generators.diff_tests.testing import DiffTestBlueprint
from python.generators.diff_tests.testing import TestSuite


class ProfilingHeapProfiling(TestSuite):

  def test_heap_profile_jit(self):
    return DiffTestBlueprint(
        trace=Path('heap_profile_jit.textproto'),
        query="""
        SELECT name, mapping, rel_pc FROM stack_profile_frame ORDER BY name;
        """,
        out=Csv("""
        "name","mapping","rel_pc"
        "java_frame_1",0,4096
        "java_frame_2",0,4096
        """))

  def test_heap_profile_deobfuscate(self):
    return DiffTestBlueprint(
        trace=Path('heap_profile_deobfuscate.textproto'),
        query=Path('heap_profile_deobfuscate_test.sql'),
        out=Csv("""
        "deobfuscated_name","mapping","rel_pc"
        "Bar.function1",0,4096
        """))

  def test_heap_profile_deobfuscate_2(self):
    return DiffTestBlueprint(
        trace=Path('heap_profile_deobfuscate_memfd.textproto'),
        query=Path('heap_profile_deobfuscate_test.sql'),
        out=Csv("""
        "deobfuscated_name","mapping","rel_pc"
        "Bar.function1",0,4096
        """))

  def test_heap_profile_dump_max_legacy(self):
    return DiffTestBlueprint(
        trace=Path('heap_profile_dump_max_legacy.textproto'),
        query="""
        SELECT id, ts, upid, heap_name, callsite_id, count, size
        FROM heap_profile_allocation;
        """,
        out=Csv("""
        "id","ts","upid","heap_name","callsite_id","count","size"
        0,-10,2,"unknown",2,0,1000
        1,-10,2,"unknown",3,0,90
        """))

  def test_heap_profile_dump_max(self):
    return DiffTestBlueprint(
        trace=Path('heap_profile_dump_max.textproto'),
        query="""
        SELECT id, ts, upid, heap_name, callsite_id, count, size
        FROM heap_profile_allocation;
        """,
        out=Csv("""
        "id","ts","upid","heap_name","callsite_id","count","size"
        0,-10,2,"unknown",2,6,1000
        1,-10,2,"unknown",3,1,90
        """))

  # A single dump: retained/allocated/delta are just that dump's totals (both
  # callsites allocate, nothing freed, so all three coincide).
  def test_heap_profile_intervals(self):
    return DiffTestBlueprint(
        trace=Path('heap_profile_dump_max.textproto'),
        query="""
        INCLUDE PERFETTO MODULE android.memory.heap_profile.intervals;
        SELECT heap_name, retained, allocated, delta
        FROM _android_heap_profile_intervals;
        """,
        out=Csv("""
        "heap_name","retained","allocated","delta"
        "unknown",1090,1090,1090
        """))

  # Frees across dumps make retained, allocated and delta all differ. See the
  # trace for the per-dump breakdown.
  def test_heap_profile_intervals_frees(self):
    return DiffTestBlueprint(
        trace=Path('heap_profile_window_frees.textproto'),
        query="""
        INCLUDE PERFETTO MODULE android.memory.heap_profile.intervals;
        SELECT heap_name, retained, allocated, delta
        FROM _android_heap_profile_intervals
        ORDER BY ts;
        """,
        out=Csv("""
        "heap_name","retained","allocated","delta"
        "unknown",1000,1000,1000
        "unknown",1000,1000,0
        "unknown",0,0,-1000
        """))

  # A dump with start_timestamp populates heap_profile, and allocations join it
  # via (upid, ts = ts_end).
  def test_heap_profile_window(self):
    return DiffTestBlueprint(
        trace=Path('heap_profile_window.textproto'),
        query="""
        SELECT hp.ts, hp.ts_end, hp.dur, a.ts AS alloc_ts, a.size
        FROM heap_profile AS hp
        JOIN heap_profile_allocation AS a
          ON hp.upid = a.upid AND a.ts = hp.ts_end;
        """,
        out=Csv("""
        "ts","ts_end","dur","alloc_ts","size"
        5,20,15,20,1000
        """))

  # Without start_timestamp the window collapses to a point at the dump time.
  def test_heap_profile_window_legacy(self):
    return DiffTestBlueprint(
        trace=Path('heap_profile_dump_max.textproto'),
        query="""
        SELECT ts, ts_end, dur FROM heap_profile;
        """,
        out=Csv("""
        "ts","ts_end","dur"
        -10,-10,0
        """))

  # With start_timestamp, the interval comes straight from heap_profile.
  def test_heap_profile_intervals_window(self):
    return DiffTestBlueprint(
        trace=Path('heap_profile_window.textproto'),
        query="""
        INCLUDE PERFETTO MODULE android.memory.heap_profile.intervals;
        SELECT heap_name, ts, dur FROM _android_heap_profile_intervals;
        """,
        out=Csv("""
        "heap_name","ts","dur"
        "unknown",5,15
        """))

  # Without start_timestamp, a dump's interval falls back to the previous dump
  # of the same heap, so continuous dumps still render as non-zero intervals.
  def test_heap_profile_intervals_legacy(self):
    return DiffTestBlueprint(
        trace=Path('heap_profile_continuous_legacy.textproto'),
        query="""
        INCLUDE PERFETTO MODULE android.memory.heap_profile.intervals;
        SELECT heap_name, ts, dur, ts + dur AS ts_end
        FROM _android_heap_profile_intervals
        ORDER BY ts_end;
        """,
        out=Csv("""
        "heap_name","ts","dur","ts_end"
        "unknown",20,0,20
        "unknown",21,19,40
        """))

  def test_heap_profile_unwinding_time_histogram(self):
    # heapprofd reports ProcessStats as cumulative lifetime totals per pid, so a
    # later dump supersedes an earlier one (counts never decrease). The
    # ProfilePacket `index` is a per-sequence packet counter used to detect
    # drops and must be consecutive; it is unrelated to the stats `idx` (pid).
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          clock_snapshot {
            clocks: {
              clock_id: 6 # BOOTTIME
              timestamp: 0
            }
            clocks: {
              clock_id: 4 # MONOTONIC_COARSE
              timestamp: 10
            }
          }
        }
        packet {
          trusted_packet_sequence_id: 999
          timestamp: 10
          profile_packet {
            index: 0
            process_dumps {
              pid: 42
              stats {
                total_unwinding_time_us: 100
                heap_samples: 10
                client_spinlock_blocked_us: 7
                unwinding_errors: 1
                map_reparses: 2
                stale_map_samples: 3
                stale_map_after_reparse_samples: 1
                unknown_mapping_samples: 2
                unknown_mapping_frames: 5
                unknown_frame_samples: 6
                unknown_frames: 20
                unwinding_time_us {
                  buckets { upper_limit: 2 count: 3 }
                  buckets { upper_limit: 4 count: 5 }
                  buckets { max_bucket: true count: 1 }
                }
              }
            }
            process_dumps {
              pid: 43
              stats {
                total_unwinding_time_us: 10
              }
            }
          }
        }
        packet {
          trusted_packet_sequence_id: 999
          timestamp: 20
          profile_packet {
            index: 1
            process_dumps {
              pid: 42
              stats {
                total_unwinding_time_us: 150
                heap_samples: 20
                client_spinlock_blocked_us: 15
                unwinding_errors: 3
                map_reparses: 4
                stale_map_samples: 5
                stale_map_after_reparse_samples: 1
                unknown_mapping_samples: 4
                unknown_mapping_frames: 9
                unknown_frame_samples: 8
                unknown_frames: 30
                unwinding_time_us {
                  buckets { upper_limit: 2 count: 4 }
                  buckets { upper_limit: 4 count: 7 }
                  buckets { max_bucket: true count: 1 }
                }
              }
            }
          }
        }
        packet {
          trusted_packet_sequence_id: 999
          timestamp: 30
          profile_packet {
            index: 2
            process_dumps {
              pid: 42
              rejected_concurrent: true
            }
          }
        }
        """),
        query="""
        SELECT s.name, s.idx, s.value, b.lower_bound, b.upper_bound, b.count
        FROM stats s
        LEFT JOIN stats_histogram_bucket b ON b.stat_id = s.id
        WHERE s.name IN ('heapprofd_unwind_time_us',
                         'heapprofd_unwind_time_us_histogram',
                         'heapprofd_stale_map_samples',
                         'heapprofd_stale_map_after_reparse_samples',
                         'heapprofd_unknown_mapping_samples',
                         'heapprofd_unknown_mapping_frames',
                         'heapprofd_unknown_frame_samples',
                         'heapprofd_unknown_frames',
                         'heapprofd_unwind_samples',
                         'heapprofd_client_spinlock_blocked',
                         'heapprofd_unwinding_errors',
                         'heapprofd_map_reparses')
        ORDER BY s.name, s.idx, b.upper_bound;
        """,
        out=Csv("""
        "name","idx","value","lower_bound","upper_bound","count"
        "heapprofd_client_spinlock_blocked",42,15,"[NULL]","[NULL]","[NULL]"
        "heapprofd_map_reparses",42,4,"[NULL]","[NULL]","[NULL]"
        "heapprofd_stale_map_after_reparse_samples",42,1,"[NULL]","[NULL]","[NULL]"
        "heapprofd_stale_map_samples",42,5,"[NULL]","[NULL]","[NULL]"
        "heapprofd_unknown_frame_samples",42,8,"[NULL]","[NULL]","[NULL]"
        "heapprofd_unknown_frames",42,30,"[NULL]","[NULL]","[NULL]"
        "heapprofd_unknown_mapping_frames",42,9,"[NULL]","[NULL]","[NULL]"
        "heapprofd_unknown_mapping_samples",42,4,"[NULL]","[NULL]","[NULL]"
        "heapprofd_unwind_samples",42,20,"[NULL]","[NULL]","[NULL]"
        "heapprofd_unwind_time_us",42,150,"[NULL]","[NULL]","[NULL]"
        "heapprofd_unwind_time_us",43,10,"[NULL]","[NULL]","[NULL]"
        "heapprofd_unwind_time_us_histogram",42,12,0,2,4
        "heapprofd_unwind_time_us_histogram",42,12,2,4,7
        "heapprofd_unwind_time_us_histogram",42,12,4,9223372036854775807,1
        "heapprofd_unwinding_errors",42,3,"[NULL]","[NULL]","[NULL]"
        """))
