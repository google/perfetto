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

_KEPT_MAPPING_QUERY = """
SELECT
  process.pid,
  m.ts,
  m.path,
  m.size_kb,
  m.rss_kb,
  m.private_dirty_kb,
  m.pss_kb,
  (SELECT value FROM stats WHERE name = 'smaps_dropped_postfork')
    AS smaps_dropped_postfork
FROM process_memory_mappings AS m
JOIN process USING (upid)
ORDER BY m.ts, m.path;
"""

_DROPPED_MAPPING_QUERY = """
SELECT
  (SELECT COUNT(*) FROM process_memory_mappings) AS mapping_count,
  (SELECT value FROM stats WHERE name = 'smaps_dropped_postfork')
    AS smaps_dropped_postfork,
  l.ts,
  l.name,
  l.severity,
  EXTRACT_ARG(l.arg_set_id, 'pid') AS pid,
  EXTRACT_ARG(l.arg_set_id, 'recording_type') AS recording_type
FROM _trace_import_logs AS l
WHERE l.name = 'smaps_dropped_postfork'
ORDER BY l.ts;
"""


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

  def test_packed_smaps_standalone(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          process_tree {
            processes {
              pid: 101
              ppid: 1
              cmdline: "p_standalone"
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
              string_table: "/packed/standalone"
              name_id: 0
              size_kb: 16
              rss_kb: 8
              private_dirty_kb: 4
              pss_kb: 6
            }
          }
        }
        """),
        query=_KEPT_MAPPING_QUERY,
        out=Csv("""
        "pid","ts","path","size_kb","rss_kb","private_dirty_kb","pss_kb","smaps_dropped_postfork"
        101,10,"/packed/standalone",16,8,4,6,0
        """))

  def test_packed_smaps_prefork(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          process_tree {
            processes {
              pid: 102
              ppid: 1
              cmdline: "p_prefork"
              uid: 10002
            }
          }
        }
        packet {
          trusted_packet_sequence_id: 999
          timestamp: 20
          smaps_packet {
            pid: 102
            recording_type: RECORDING_TYPE_ART_HPROF_PREFORK
            packed_entries {
              string_table: "/packed/prefork"
              name_id: 0
              size_kb: 32
              rss_kb: 16
              private_dirty_kb: 8
              pss_kb: 10
            }
          }
        }
        """),
        query=_KEPT_MAPPING_QUERY,
        out=Csv("""
        "pid","ts","path","size_kb","rss_kb","private_dirty_kb","pss_kb","smaps_dropped_postfork"
        102,20,"/packed/prefork",32,16,8,10,0
        """))

  def test_packed_smaps_postfork_dropped(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          process_tree {
            processes {
              pid: 103
              ppid: 1
              cmdline: "p_postfork"
              uid: 10003
            }
          }
        }
        packet {
          trusted_packet_sequence_id: 999
          timestamp: 30
          smaps_packet {
            pid: 103
            recording_type: RECORDING_TYPE_ART_HPROF_POSTFORK
            packed_entries {
              string_table: "/packed/postfork"
              name_id: 0
              size_kb: 64
              rss_kb: 32
              private_dirty_kb: 16
              pss_kb: 24
            }
          }
        }
        """),
        query=_DROPPED_MAPPING_QUERY,
        out=Csv("""
        "mapping_count","smaps_dropped_postfork","ts","name","severity","pid","recording_type"
        0,1,30,"smaps_dropped_postfork","notice",103,2
        """))

  def test_packed_smaps_unknown_dropped(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          process_tree {
            processes {
              pid: 104
              ppid: 1
              cmdline: "p_unknown"
              uid: 10004
            }
          }
        }
        packet {
          trusted_packet_sequence_id: 999
          timestamp: 40
          smaps_packet {
            pid: 104
            packed_entries {
              string_table: "/packed/unknown"
              name_id: 0
              size_kb: 128
              rss_kb: 64
              private_dirty_kb: 32
              pss_kb: 48
            }
          }
        }
        """),
        query=_DROPPED_MAPPING_QUERY,
        out=Csv("""
        "mapping_count","smaps_dropped_postfork","ts","name","severity","pid","recording_type"
        0,1,40,"smaps_dropped_postfork","notice",104,0
        """))
