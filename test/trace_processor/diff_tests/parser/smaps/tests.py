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

from python.generators.diff_tests.testing import Csv, DataPath, TextProto
from python.generators.diff_tests.testing import DiffTestBlueprint
from python.generators.diff_tests.testing import TestSuite

_PROCESS_MEMORY_MAPPINGS_QUERY = """
SELECT
  process.pid,
  m.ts,
  m.path,
  m.size_kb,
  m.rss_kb,
  m.anonymous_kb,
  m.swap_kb,
  m.shared_clean_kb,
  m.shared_dirty_kb,
  m.private_clean_kb,
  m.private_dirty_kb,
  m.locked_kb,
  m.pss_kb,
  m.pss_dirty_kb,
  m.swap_pss_kb
FROM process_memory_mappings AS m
JOIN process USING (upid)
ORDER BY m.ts, m.path;
"""

_PACKED_PARTIAL_TRACE = TextProto(r"""
packet {
  process_tree {
    processes {
      pid: 102
      ppid: 1
      cmdline: "p_partial"
      uid: 10002
    }
  }
}
packet {
  trusted_packet_sequence_id: 999
  timestamp: 20
  smaps_packet {
    pid: 102
    recording_type: RECORDING_TYPE_STANDALONE
    packed_entries {
      string_table: "/packed/partial"
      name_id: 0
      size_kb: 32
      rss_kb: 16
      swap_kb: 0
    }
  }
}
""")


class SmapsParser(TestSuite):
  # PackedSmaps in aggregated mode: each row is the aggregate of all VMAs with the same original name.
  def test_packed_smaps_aggregated(self):
    return DiffTestBlueprint(
        trace=DataPath('smaps_aggregated.pftrace'),
        query="""
        SELECT
          process.pid,
          m.path,
          m.aggregate_count,
          m.is_deleted,
          m.size_kb,
          m.rss_kb,
          m.anonymous_kb,
          m.swap_kb
        FROM process_memory_mappings AS m
        JOIN process USING (upid)
        WHERE m.path IN (
          '',
          '/system/bin/surfaceflinger',
          '/system/lib64/libz.so',
          '/dev/ashmem/MessageQueue',
          '[anon:thread signal stack]',
          '[vdso]')
        ORDER BY m.path, m.id;
        """,
        out=Csv("""
        "pid","path","aggregate_count","is_deleted","size_kb","rss_kb","anonymous_kb","swap_kb"
        512,"",220,0,678852,12,12,0
        512,"/dev/ashmem/MessageQueue",8,1,36,28,0,0
        512,"/system/bin/surfaceflinger",4,0,9568,7568,268,52
        512,"/system/lib64/libz.so",3,0,108,100,0,4
        512,"[anon:thread signal stack]",27,0,864,0,0,0
        512,"[vdso]",1,0,4,4,0,0
        """))

  # PackedSmaps in unaggregated mode: each row is a single VMA.
  def test_packed_smaps_unaggregated(self):
    return DiffTestBlueprint(
        trace=DataPath('smaps_unaggregated.pftrace'),
        query="""
        SELECT
          process.pid,
          m.path,
          m.aggregate_count,
          m.is_deleted,
          m.size_kb,
          m.rss_kb,
          m.anonymous_kb,
          m.swap_kb
        FROM process_memory_mappings AS m
        JOIN process USING (upid)
        WHERE m.path IN (
          '/system/bin/surfaceflinger',
          '/system/lib64/libz.so',
          '/dev/ashmem/MessageQueue',
          '[anon:thread signal stack]',
          '[vdso]')
        ORDER BY m.path, m.id;
        """,
        out=Csv("""
        "pid","path","aggregate_count","is_deleted","size_kb","rss_kb","anonymous_kb","swap_kb"
        512,"/dev/ashmem/MessageQueue",1,1,4,4,0,0
        512,"/dev/ashmem/MessageQueue",1,1,4,0,0,0
        512,"/dev/ashmem/MessageQueue",1,1,4,4,0,0
        512,"/dev/ashmem/MessageQueue",1,1,4,4,0,0
        512,"/dev/ashmem/MessageQueue",1,1,8,8,0,0
        512,"/dev/ashmem/MessageQueue",1,1,4,0,0,0
        512,"/dev/ashmem/MessageQueue",1,1,4,4,0,0
        512,"/dev/ashmem/MessageQueue",1,1,4,4,0,0
        512,"/system/bin/surfaceflinger",1,0,2172,720,0,0
        512,"/system/bin/surfaceflinger",1,0,7076,6580,0,0
        512,"/system/bin/surfaceflinger",1,0,276,232,232,44
        512,"/system/bin/surfaceflinger",1,0,44,36,36,8
        512,"/system/lib64/libz.so",1,0,32,32,0,0
        512,"/system/lib64/libz.so",1,0,72,68,0,0
        512,"/system/lib64/libz.so",1,0,4,0,0,4
        512,"[anon:thread signal stack]",1,0,32,0,0,0
        512,"[anon:thread signal stack]",1,0,32,0,0,0
        512,"[anon:thread signal stack]",1,0,32,0,0,0
        512,"[anon:thread signal stack]",1,0,32,0,0,0
        512,"[anon:thread signal stack]",1,0,32,0,0,0
        512,"[anon:thread signal stack]",1,0,32,0,0,0
        512,"[anon:thread signal stack]",1,0,32,0,0,0
        512,"[anon:thread signal stack]",1,0,32,0,0,0
        512,"[anon:thread signal stack]",1,0,32,0,0,0
        512,"[anon:thread signal stack]",1,0,32,0,0,0
        512,"[anon:thread signal stack]",1,0,32,0,0,0
        512,"[anon:thread signal stack]",1,0,32,0,0,0
        512,"[anon:thread signal stack]",1,0,32,0,0,0
        512,"[anon:thread signal stack]",1,0,32,0,0,0
        512,"[anon:thread signal stack]",1,0,32,0,0,0
        512,"[anon:thread signal stack]",1,0,32,0,0,0
        512,"[anon:thread signal stack]",1,0,32,0,0,0
        512,"[anon:thread signal stack]",1,0,32,0,0,0
        512,"[anon:thread signal stack]",1,0,32,0,0,0
        512,"[anon:thread signal stack]",1,0,32,0,0,0
        512,"[anon:thread signal stack]",1,0,32,0,0,0
        512,"[anon:thread signal stack]",1,0,32,0,0,0
        512,"[anon:thread signal stack]",1,0,32,0,0,0
        512,"[anon:thread signal stack]",1,0,32,0,0,0
        512,"[anon:thread signal stack]",1,0,32,0,0,0
        512,"[anon:thread signal stack]",1,0,32,0,0,0
        512,"[anon:thread signal stack]",1,0,32,0,0,0
        512,"[vdso]",1,0,4,4,0,0
        """))

  def test_packed_smaps_all_fields(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          process_tree {
            processes {
              pid: 101
              ppid: 1
              cmdline: "p_all"
              uid: 10001
            }
          }
        }
        packet {
          trusted_packet_sequence_id: 999
          timestamp: 10
          smaps_packet {
            pid: 101
            recording_type: RECORDING_TYPE_STANDALONE
            packed_entries {
              string_table: "/packed/all"
              name_id: 0
              size_kb: 64
              rss_kb: 32
              anonymous_kb: 20
              swap_kb: 0
              shared_clean_kb: 4
              shared_dirty_kb: 0
              private_clean_kb: 8
              private_dirty_kb: 20
              locked_kb: 0
              pss_kb: 29
              pss_dirty_kb: 20
              swap_pss_kb: 0
            }
          }
        }
        """),
        query=_PROCESS_MEMORY_MAPPINGS_QUERY,
        out=Csv("""
        "pid","ts","path","size_kb","rss_kb","anonymous_kb","swap_kb","shared_clean_kb","shared_dirty_kb","private_clean_kb","private_dirty_kb","locked_kb","pss_kb","pss_dirty_kb","swap_pss_kb"
        101,10,"/packed/all",64,32,20,0,4,0,8,20,0,29,20,0
        """))

  def test_packed_smaps_partial_fields(self):
    return DiffTestBlueprint(
        trace=_PACKED_PARTIAL_TRACE,
        query=_PROCESS_MEMORY_MAPPINGS_QUERY,
        out=Csv("""
        "pid","ts","path","size_kb","rss_kb","anonymous_kb","swap_kb","shared_clean_kb","shared_dirty_kb","private_clean_kb","private_dirty_kb","locked_kb","pss_kb","pss_dirty_kb","swap_pss_kb"
        102,20,"/packed/partial",32,16,"[NULL]",0,"[NULL]","[NULL]","[NULL]","[NULL]","[NULL]","[NULL]","[NULL]","[NULL]"
        """))

  def test_packed_smaps_partial_fields_legacy_view(self):
    return DiffTestBlueprint(
        trace=_PACKED_PARTIAL_TRACE,
        query="""
        SELECT
          process.pid,
          s.ts,
          s.path,
          s.size_kb,
          s.private_dirty_kb,
          s.swap_kb,
          s.private_clean_resident_kb,
          s.shared_dirty_resident_kb,
          s.shared_clean_resident_kb,
          s.locked_kb,
          s.proportional_resident_kb,
          s.rss_kb,
          s.anonymous_kb,
          s.pss_dirty_kb,
          s.swap_pss_kb
        FROM profiler_smaps AS s
        JOIN process USING (upid)
        ORDER BY s.ts, s.path;
        """,
        out=Csv("""
        "pid","ts","path","size_kb","private_dirty_kb","swap_kb","private_clean_resident_kb","shared_dirty_resident_kb","shared_clean_resident_kb","locked_kb","proportional_resident_kb","rss_kb","anonymous_kb","pss_dirty_kb","swap_pss_kb"
        102,20,"/packed/partial",32,0,0,0,0,0,0,0,16,0,0,0
        """))
