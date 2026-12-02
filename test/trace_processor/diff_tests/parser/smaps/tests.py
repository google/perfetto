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

_PACKED_POSTFORK_TRACE = TextProto(r"""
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
      string_table: "/packed/postfork_a"
      string_table: "/packed/postfork_b"
      name_id: 0
      name_id: 1
      size_kb: 64
      size_kb: 128
      rss_kb: 32
      rss_kb: 64
      anonymous_kb: 20
      anonymous_kb: 40
      swap_kb: 8
      swap_kb: 16
      shared_clean_kb: 4
      shared_clean_kb: 8
      shared_dirty_kb: 4
      shared_dirty_kb: 8
      private_clean_kb: 8
      private_clean_kb: 16
      private_dirty_kb: 16
      private_dirty_kb: 32
      locked_kb: 2
      locked_kb: 4
      pss_kb: 24
      pss_kb: 48
      pss_dirty_kb: 18
      pss_dirty_kb: 36
      swap_pss_kb: 4
      swap_pss_kb: 8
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
              anonymous_kb: 4
              swap_kb: 0
              shared_clean_kb: 4
              shared_dirty_kb: 0
              private_clean_kb: 0
              private_dirty_kb: 4
              pss_kb: 6
            }
          }
        }
        """),
        query=_PROCESS_MEMORY_MAPPINGS_QUERY,
        out=Csv("""
        "pid","ts","path","size_kb","rss_kb","anonymous_kb","swap_kb","shared_clean_kb","shared_dirty_kb","private_clean_kb","private_dirty_kb","locked_kb","pss_kb","pss_dirty_kb","swap_pss_kb"
        101,10,"/packed/standalone",16,8,4,0,4,0,0,4,"[NULL]",6,"[NULL]","[NULL]"
        """))

  def test_packed_smaps_art_hprof_prefork(self):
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
              swap_kb: 4
              shared_clean_kb: 4
              shared_dirty_kb: 2
              private_clean_kb: 2
              private_dirty_kb: 8
              locked_kb: 0
              pss_kb: 10
              pss_dirty_kb: 9
            }
          }
        }
        """),
        query=_PROCESS_MEMORY_MAPPINGS_QUERY,
        out=Csv("""
        "pid","ts","path","size_kb","rss_kb","anonymous_kb","swap_kb","shared_clean_kb","shared_dirty_kb","private_clean_kb","private_dirty_kb","locked_kb","pss_kb","pss_dirty_kb","swap_pss_kb"
        102,20,"/packed/prefork",32,16,"[NULL]",4,4,2,2,8,0,10,9,"[NULL]"
        """))

  def test_packed_smaps_art_hprof_postfork(self):
    return DiffTestBlueprint(
        trace=_PACKED_POSTFORK_TRACE,
        query=_PROCESS_MEMORY_MAPPINGS_QUERY,
        out=Csv("""
        "pid","ts","path","size_kb","rss_kb","anonymous_kb","swap_kb","shared_clean_kb","shared_dirty_kb","private_clean_kb","private_dirty_kb","locked_kb","pss_kb","pss_dirty_kb","swap_pss_kb"
        103,30,"/packed/postfork_a",64,32,20,8,"[NULL]","[NULL]","[NULL]","[NULL]","[NULL]","[NULL]","[NULL]","[NULL]"
        103,30,"/packed/postfork_b",128,64,40,16,"[NULL]","[NULL]","[NULL]","[NULL]","[NULL]","[NULL]","[NULL]","[NULL]"
        """))

  def test_packed_smaps_postfork_no_parser_errors(self):
    return DiffTestBlueprint(
        trace=_PACKED_POSTFORK_TRACE,
        query="""
        SELECT name, value
        FROM stats
        WHERE name = 'smaps_parser_errors';
        """,
        out=Csv("""
        "name","value"
        "smaps_parser_errors",0
        """))

  def test_packed_smaps_unknown_recording_type(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          process_tree {
            processes {
              pid: 104
              ppid: 1
              cmdline: "p_unset"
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
              string_table: "/packed/unset"
              name_id: 0
              size_kb: 256
              rss_kb: 48
              anonymous_kb: 32
              swap_kb: 12
              shared_clean_kb: 8
              shared_dirty_kb: 4
              private_clean_kb: 12
              private_dirty_kb: 24
              locked_kb: 0
              pss_kb: 36
              pss_dirty_kb: 28
              swap_pss_kb: 6
            }
          }
        }
        """),
        query=_PROCESS_MEMORY_MAPPINGS_QUERY,
        out=Csv("""
        "pid","ts","path","size_kb","rss_kb","anonymous_kb","swap_kb","shared_clean_kb","shared_dirty_kb","private_clean_kb","private_dirty_kb","locked_kb","pss_kb","pss_dirty_kb","swap_pss_kb"
        104,40,"/packed/unset",256,48,32,12,"[NULL]","[NULL]","[NULL]","[NULL]","[NULL]","[NULL]","[NULL]","[NULL]"
        """))

  def test_legacy_smaps_chrome_linux(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          process_tree {
            processes {
              pid: 201
              ppid: 1
              cmdline: "p_chrome_linux"
              uid: 10201
            }
          }
        }
        packet {
          trusted_packet_sequence_id: 999
          timestamp: 10
          smaps_packet {
            pid: 201
            entries {
              file_name: "/lib/chrome.so"
              size_kb: 100
              private_clean_resident_kb: 10
              private_dirty_kb: 20
              shared_clean_resident_kb: 30
              shared_dirty_resident_kb: 40
              locked_kb: 0
              proportional_resident_kb: 55
              swap_kb: 5
            }
          }
        }
        """),
        query=_PROCESS_MEMORY_MAPPINGS_QUERY,
        out=Csv("""
        "pid","ts","path","size_kb","rss_kb","anonymous_kb","swap_kb","shared_clean_kb","shared_dirty_kb","private_clean_kb","private_dirty_kb","locked_kb","pss_kb","pss_dirty_kb","swap_pss_kb"
        201,10,"/lib/chrome.so",100,100,"[NULL]",5,30,40,10,20,0,55,"[NULL]","[NULL]"
        """))

  def test_legacy_smaps_chrome_mac(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          process_tree {
            processes {
              pid: 202
              ppid: 1
              cmdline: "p_chrome_mac"
              uid: 10202
            }
          }
        }
        packet {
          trusted_packet_sequence_id: 999
          timestamp: 20
          smaps_packet {
            pid: 202
            entries {
              file_name: "/Applications/Chrome.app"
              size_kb: 200
            }
          }
        }
        """),
        query=_PROCESS_MEMORY_MAPPINGS_QUERY,
        out=Csv("""
        "pid","ts","path","size_kb","rss_kb","anonymous_kb","swap_kb","shared_clean_kb","shared_dirty_kb","private_clean_kb","private_dirty_kb","locked_kb","pss_kb","pss_dirty_kb","swap_pss_kb"
        202,20,"/Applications/Chrome.app",200,"[NULL]","[NULL]","[NULL]","[NULL]","[NULL]","[NULL]","[NULL]","[NULL]","[NULL]","[NULL]","[NULL]"
        """))

  def test_legacy_smaps_partial(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          process_tree {
            processes {
              pid: 203
              ppid: 1
              cmdline: "p_legacy_partial"
              uid: 10203
            }
          }
        }
        packet {
          trusted_packet_sequence_id: 999
          timestamp: 30
          smaps_packet {
            pid: 203
            entries {
              path: "/data/app/app.apk"
              size_kb: 64
              private_dirty_kb: 12
              swap_kb: 4
            }
          }
        }
        """),
        query=_PROCESS_MEMORY_MAPPINGS_QUERY,
        out=Csv("""
        "pid","ts","path","size_kb","rss_kb","anonymous_kb","swap_kb","shared_clean_kb","shared_dirty_kb","private_clean_kb","private_dirty_kb","locked_kb","pss_kb","pss_dirty_kb","swap_pss_kb"
        203,30,"/data/app/app.apk",64,"[NULL]","[NULL]",4,"[NULL]","[NULL]","[NULL]",12,"[NULL]","[NULL]","[NULL]","[NULL]"
        """))

  def test_legacy_smaps_art_postfork(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          process_tree {
            processes {
              pid: 204
              ppid: 1
              cmdline: "p_legacy_postfork"
              uid: 10204
            }
          }
        }
        packet {
          trusted_packet_sequence_id: 999
          timestamp: 40
          smaps_packet {
            pid: 204
            recording_type: RECORDING_TYPE_ART_HPROF_POSTFORK
            entries {
              path: "/legacy/postfork_all"
              size_kb: 120
              swap_kb: 8
              private_clean_resident_kb: 10
              private_dirty_kb: 20
              shared_clean_resident_kb: 30
              shared_dirty_resident_kb: 40
              locked_kb: 4
              proportional_resident_kb: 50
            }
            entries {
              path: "/legacy/postfork_partial"
              size_kb: 60
              private_dirty_kb: 12
              shared_dirty_resident_kb: 8
              swap_kb: 4
            }
          }
        }
        """),
        query=_PROCESS_MEMORY_MAPPINGS_QUERY,
        out=Csv("""
        "pid","ts","path","size_kb","rss_kb","anonymous_kb","swap_kb","shared_clean_kb","shared_dirty_kb","private_clean_kb","private_dirty_kb","locked_kb","pss_kb","pss_dirty_kb","swap_pss_kb"
        204,40,"/legacy/postfork_all",120,100,"[NULL]",8,"[NULL]","[NULL]","[NULL]","[NULL]","[NULL]","[NULL]","[NULL]","[NULL]"
        204,40,"/legacy/postfork_partial",60,"[NULL]","[NULL]",4,"[NULL]","[NULL]","[NULL]","[NULL]","[NULL]","[NULL]","[NULL]","[NULL]"
        """))

  def test_profiler_smaps_coalesces_nulls(self):
    return DiffTestBlueprint(
        trace=_PACKED_POSTFORK_TRACE,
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
        103,30,"/packed/postfork_a",64,0,8,0,0,0,0,0,32,20,0,0
        103,30,"/packed/postfork_b",128,0,16,0,0,0,0,0,64,40,0,0
        """))
