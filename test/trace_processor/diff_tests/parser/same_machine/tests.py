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

from python.generators.diff_tests.testing import Csv
from python.generators.diff_tests.testing import DiffTestBlueprint
from python.generators.diff_tests.testing import Tar
from python.generators.diff_tests.testing import TestSuite
from python.generators.diff_tests.testing import TextProto

_TRACE_A = TextProto(r'''
  packet {
    timestamp: 10
    ftrace_events {
      cpu: 0
      event { timestamp: 10 pid: 100 print { buf: "B|100|A1" } }
      event { timestamp: 90 pid: 100 print { buf: "E|100" } }
      event { timestamp: 95 pid: 100 print { buf: "B|100|A2" } }
    }
  }
''')

_TRACE_B_ATRACE = TextProto(r'''
  packet {
    timestamp: 60
    ftrace_events {
      cpu: 0
      event { timestamp: 60  pid: 100 print { buf: "E|100" } }
      event { timestamp: 70  pid: 100 print { buf: "B|100|B1" } }
      event { timestamp: 110 pid: 100 print { buf: "E|100" } }
      event { timestamp: 120 pid: 100 print { buf: "B|100|B2" } }
      event { timestamp: 130 pid: 100 print { buf: "E|100" } }
      event { timestamp: 140 pid: 100 print { buf: "B|100|B3" } }
    }
  }
''')

_TRACE_B_ATRACE_AND_BINDER = TextProto(r'''
  packet {
    timestamp: 60
    ftrace_events {
      cpu: 0
      event { timestamp: 60  pid: 100 print { buf: "E|100" } }
      event { timestamp: 70  pid: 100 print { buf: "B|100|B1" } }
      # oneway, inside A's window
      event { timestamp: 75  pid: 100 binder_transaction { debug_id: 3 target_node: 1 to_proc: 200 to_thread: 0 reply: 0 code: 1 flags: 1 } }
      event { timestamp: 76  pid: 200 binder_transaction_received { debug_id: 3 } }
      event { timestamp: 110 pid: 100 print { buf: "E|100" } }
      event { timestamp: 120 pid: 100 print { buf: "B|100|B2" } }
      # sync, after the handover
      event { timestamp: 122 pid: 100 binder_transaction { debug_id: 1 target_node: 1 to_proc: 200 to_thread: 0 reply: 0 code: 1 flags: 0 } }
      event { timestamp: 124 pid: 200 binder_transaction_received { debug_id: 1 } }
      event { timestamp: 126 pid: 200 binder_transaction { debug_id: 2 target_node: 0 to_proc: 100 to_thread: 100 reply: 1 code: 0 flags: 0 } }
      event { timestamp: 128 pid: 100 binder_transaction_received { debug_id: 2 } }
      event { timestamp: 130 pid: 100 print { buf: "E|100" } }
      event { timestamp: 140 pid: 100 print { buf: "B|100|B3" } }
    }
  }
''')

_TRACE_C = TextProto(r'''
  packet {
    timestamp: 210
    ftrace_events {
      cpu: 0
      event { timestamp: 210 pid: 100 print { buf: "B|100|C1" } }
      event { timestamp: 220 pid: 100 print { buf: "E|100" } }
    }
  }
''')

_TRACK_EVENT_TRACE_A = TextProto(r'''
  packet {
    trusted_packet_sequence_id: 1
    timestamp: 10
    incremental_state_cleared: true
    track_descriptor {
      uuid: 10
      thread { pid: 100 tid: 100 }
    }
  }
  packet {
    trusted_packet_sequence_id: 1
    timestamp: 10
    track_event {
      track_uuid: 10
      type: TYPE_SLICE_BEGIN
      categories: "cat"
      name: "A1"
    }
  }
  packet {
    trusted_packet_sequence_id: 1
    timestamp: 90
    track_event {
      track_uuid: 10
      type: TYPE_SLICE_END
    }
  }
  packet {
    trusted_packet_sequence_id: 1
    timestamp: 95
    track_event {
      track_uuid: 10
      type: TYPE_SLICE_BEGIN
      categories: "cat"
      name: "A2"
    }
  }
''')

_TRACK_EVENT_TRACE_B = TextProto(r'''
  packet {
    trusted_packet_sequence_id: 2
    timestamp: 60
    incremental_state_cleared: true
    track_descriptor {
      uuid: 20
      thread { pid: 100 tid: 100 }
    }
  }
  packet {
    trusted_packet_sequence_id: 2
    timestamp: 60
    track_event {
      track_uuid: 20
      type: TYPE_SLICE_END
    }
  }
  packet {
    trusted_packet_sequence_id: 2
    timestamp: 70
    track_event {
      track_uuid: 20
      type: TYPE_SLICE_BEGIN
      categories: "cat"
      name: "B1"
    }
  }
  packet {
    trusted_packet_sequence_id: 2
    timestamp: 110
    track_event {
      track_uuid: 20
      type: TYPE_SLICE_END
    }
  }
  packet {
    trusted_packet_sequence_id: 2
    timestamp: 120
    track_event {
      track_uuid: 20
      type: TYPE_SLICE_BEGIN
      categories: "cat"
      name: "B2"
    }
  }
  packet {
    trusted_packet_sequence_id: 2
    timestamp: 130
    track_event {
      track_uuid: 20
      type: TYPE_SLICE_END
    }
  }
  packet {
    trusted_packet_sequence_id: 2
    timestamp: 140
    track_event {
      track_uuid: 20
      type: TYPE_SLICE_BEGIN
      categories: "cat"
      name: "B3"
    }
  }
''')

_TRACK_EVENT_TRACE_C = TextProto(r'''
  packet {
    trusted_packet_sequence_id: 3
    timestamp: 210
    incremental_state_cleared: true
    track_descriptor {
      uuid: 30
      thread { pid: 100 tid: 100 }
    }
  }
  packet {
    trusted_packet_sequence_id: 3
    timestamp: 210
    track_event {
      track_uuid: 30
      type: TYPE_SLICE_BEGIN
      categories: "cat"
      name: "C1"
    }
  }
  packet {
    trusted_packet_sequence_id: 3
    timestamp: 220
    track_event {
      track_uuid: 30
      type: TYPE_SLICE_END
    }
  }
''')

_TRACE_A_NAMED = TextProto(r'''
  packet {
    timestamp: 10
    ftrace_events {
      cpu: 0
      event { timestamp: 10 pid: 100 print { buf: "B|100|A1" } }
      event { timestamp: 90 pid: 100 print { buf: "E|100" } }
      event { timestamp: 95 pid: 100 print { buf: "B|100|A2" } }
    }
  }
  packet {
    timestamp: 20
    process_tree {
      threads { tid: 100 tgid: 100 name: "old_worker" }
    }
  }
''')

_TRACE_B_HANDOVER_BY_BEGIN = TextProto(r'''
  packet {
    timestamp: 60
    ftrace_events {
      cpu: 0
      event { timestamp: 60  pid: 100 print { buf: "E|100" } }
      event { timestamp: 70  pid: 100 print { buf: "B|100|B1" } }
      event { timestamp: 120 pid: 100 print { buf: "B|100|B2" } }
      event { timestamp: 130 pid: 100 print { buf: "E|100" } }
      event { timestamp: 140 pid: 100 print { buf: "B|100|B3" } }
    }
  }
''')

_TRACE_C_UNTIMESTAMPED_LEADING = TextProto(r'''
  packet {
    process_tree {
      processes { pid: 100 }
      threads { tid: 100 tgid: 100 }
    }
  }
  packet {
    timestamp: 210
    ftrace_events {
      cpu: 0
      event { timestamp: 210 pid: 100 print { buf: "B|100|C1" } }
      event { timestamp: 220 pid: 100 print { buf: "E|100" } }
    }
  }
''')

_TRACK_EVENT_TRACE_B_WITH_OPEN_ARG = TextProto(r'''
  packet {
    trusted_packet_sequence_id: 2
    timestamp: 60
    incremental_state_cleared: true
    track_descriptor {
      uuid: 20
      thread { pid: 100 tid: 100 }
    }
  }
  packet {
    trusted_packet_sequence_id: 2
    timestamp: 60
    track_event {
      track_uuid: 20
      type: TYPE_SLICE_END
    }
  }
  packet {
    trusted_packet_sequence_id: 2
    timestamp: 70
    track_event {
      track_uuid: 20
      type: TYPE_SLICE_BEGIN
      categories: "cat"
      name: "B1"
    }
  }
  packet {
    trusted_packet_sequence_id: 2
    timestamp: 110
    track_event {
      track_uuid: 20
      type: TYPE_SLICE_END
    }
  }
  packet {
    trusted_packet_sequence_id: 2
    timestamp: 120
    track_event {
      track_uuid: 20
      type: TYPE_SLICE_BEGIN
      categories: "cat"
      name: "B2"
    }
  }
  packet {
    trusted_packet_sequence_id: 2
    timestamp: 130
    track_event {
      track_uuid: 20
      type: TYPE_SLICE_END
    }
  }
  packet {
    trusted_packet_sequence_id: 2
    timestamp: 140
    track_event {
      track_uuid: 20
      type: TYPE_SLICE_BEGIN
      categories: "cat"
      name: "B3"
      debug_annotations {
        name: "open_arg"
        string_value: "from_b3"
      }
    }
  }
''')

_DEOBF_TRACE_EVENTS = TextProto(r'''
  packet {
    packages_list {
      packages {
        name: "package_name_1"
        version_code: 123
      }
    }
  }
  packet {
    trusted_packet_sequence_id: 1
    timestamp: 0
    incremental_state_cleared: true
    track_event {
      categories: "cat1"
      type: 3
      name: "name1"
      [perfetto.protos.ChromeTrackEvent.android_view_dump] {
        activity {
          name: "A1"
          view {
            class_name: "abc"
          }
          view {
            class_name: "def"
          }
          view {
            class_name: "ghi"
          }
        }
        activity {
          name: "B1"
          view {
            class_name: "jkl"
          }
        }
      }
    }
  }
''')

_DEOBF_MAPPING = TextProto(r'''
  packet {
    deobfuscation_mapping {
      package_name: "package_name_1"
      version_code: 123
      obfuscated_classes {
        obfuscated_name: "abc"
        deobfuscated_name: "class_A"
      }
      obfuscated_classes {
        obfuscated_name: "jkl"
        deobfuscated_name: "class_J"
      }
    }
  }
''')


class SameMachineMerge(TestSuite):

  def test_same_machine_atrace_slices(self):
    return DiffTestBlueprint(
        trace=Tar({
            'a.pb': _TRACE_A,
            'b.pb': _TRACE_B_ATRACE,
            'c.pb': _TRACE_C,
        }),
        query='''
          WITH tid100_slices AS (
            SELECT s.ts, s.dur, s.name, s.depth, t.utid
            FROM slice s
            JOIN thread_track tt ON s.track_id = tt.id
            JOIN thread t USING (utid)
            WHERE t.tid = 100
          ),
          thread_ordinals AS (
            SELECT utid, ROW_NUMBER() OVER (ORDER BY MIN(ts)) AS thread_ordinal
            FROM tid100_slices
            GROUP BY utid
          )
          SELECT o.thread_ordinal, s.ts, s.dur, s.name, s.depth
          FROM tid100_slices s JOIN thread_ordinals o USING (utid)
          ORDER BY s.ts;
        ''',
        out=Csv('''
          "thread_ordinal","ts","dur","name","depth"
          1,10,80,"A1",0
          1,95,-1,"A2",0
          1,120,10,"B2",0
          1,140,-1,"B3",0
          2,210,10,"C1",0
        '''))

  def test_same_machine_atrace_identities(self):
    return DiffTestBlueprint(
        trace=Tar({
            'a.pb': _TRACE_A,
            'b.pb': _TRACE_B_ATRACE,
            'c.pb': _TRACE_C,
        }),
        query='''
          SELECT
            (SELECT COUNT(*) FROM thread WHERE tid = 100) AS tid100_threads,
            (SELECT COUNT(*) FROM process WHERE pid = 100) AS pid100_processes,
            (SELECT COUNT(*) FROM thread_track JOIN thread USING (utid) WHERE tid = 100) AS tid100_thread_tracks;
        ''',
        out=Csv('''
          "tid100_threads","pid100_processes","tid100_thread_tracks"
          2,2,2
        '''))

  def test_same_machine_atrace_and_binder_slices(self):
    return DiffTestBlueprint(
        trace=Tar({
            'a.pb': _TRACE_A,
            'b.pb': _TRACE_B_ATRACE_AND_BINDER,
            'c.pb': _TRACE_C,
        }),
        query='''
          WITH tid_slices AS (
            SELECT t.tid, t.utid, s.ts, s.dur, s.name, s.depth
            FROM slice s
            JOIN thread_track tt ON s.track_id = tt.id
            JOIN thread t USING (utid)
            WHERE t.tid IN (100, 200)
          ),
          thread_ordinals AS (
            SELECT utid, ROW_NUMBER() OVER (PARTITION BY tid ORDER BY MIN(ts)) AS thread_ordinal
            FROM tid_slices
            GROUP BY tid, utid
          )
          SELECT s.tid, o.thread_ordinal, s.ts, s.dur, s.name, s.depth
          FROM tid_slices s JOIN thread_ordinals o USING (utid)
          ORDER BY s.tid, s.ts;
        ''',
        out=Csv('''
          "tid","thread_ordinal","ts","dur","name","depth"
          100,1,10,80,"A1",0
          100,1,95,-1,"A2",0
          100,1,120,10,"B2",0
          100,1,122,6,"binder transaction",1
          100,1,140,-1,"B3",0
          100,2,210,10,"C1",0
          200,1,76,0,"binder async rcv",0
          200,1,124,2,"binder reply",0
        '''))

  def test_same_machine_atrace_and_binder_flows(self):
    return DiffTestBlueprint(
        trace=Tar({
            'a.pb': _TRACE_A,
            'b.pb': _TRACE_B_ATRACE_AND_BINDER,
            'c.pb': _TRACE_C,
        }),
        query='''
          SELECT COUNT(*) AS flows FROM flow;
        ''',
        out=Csv('''
          "flows"
          1
        '''))

  def test_same_machine_track_event_slices(self):
    return DiffTestBlueprint(
        trace=Tar({
            'a.pb': _TRACK_EVENT_TRACE_A,
            'b.pb': _TRACK_EVENT_TRACE_B,
            'c.pb': _TRACK_EVENT_TRACE_C,
        }),
        query='''
          WITH tid100_slices AS (
            SELECT s.ts, s.dur, s.name, s.depth, t.utid
            FROM slice s
            JOIN thread_track tt ON s.track_id = tt.id
            JOIN thread t USING (utid)
            WHERE t.tid = 100
          ),
          thread_ordinals AS (
            SELECT utid, ROW_NUMBER() OVER (ORDER BY MIN(ts)) AS thread_ordinal
            FROM tid100_slices
            GROUP BY utid
          )
          SELECT o.thread_ordinal, s.ts, s.dur, s.name, s.depth
          FROM tid100_slices s JOIN thread_ordinals o USING (utid)
          ORDER BY s.ts;
        ''',
        out=Csv('''
          "thread_ordinal","ts","dur","name","depth"
          1,10,80,"A1",0
          1,95,-1,"A2",0
          1,120,10,"B2",0
          1,140,-1,"B3",0
          2,210,10,"C1",0
        '''))

  # The args translation table is per machine, so a deobfuscation_mapping
  # member translates args written by a sibling trace member on the same
  # machine.
  # Load order is a_trace.pb then b_deobfuscation.pb, though either order works
  # because all members are tokenized before parsing and args are flushed at
  # EOF.
  def test_same_machine_trace_plus_deobfuscation_member(self):
    return DiffTestBlueprint(
        trace=Tar({
            'a_trace.pb': _DEOBF_TRACE_EVENTS,
            'b_deobfuscation.pb': _DEOBF_MAPPING,
        }),
        query='''
          SELECT flat_key, key, int_value, string_value
          FROM args
          WHERE key GLOB 'android_view_dump*'
          ORDER BY key, display_value, arg_set_id ASC;
        ''',
        out=Csv('''
          "flat_key","key","int_value","string_value"
          "android_view_dump.activity.name","android_view_dump.activity[0].name","[NULL]","A1"
          "android_view_dump.activity.view.class_name","android_view_dump.activity[0].view[0].class_name","[NULL]","class_A"
          "android_view_dump.activity.view.class_name","android_view_dump.activity[0].view[1].class_name","[NULL]","def"
          "android_view_dump.activity.view.class_name","android_view_dump.activity[0].view[2].class_name","[NULL]","ghi"
          "android_view_dump.activity.name","android_view_dump.activity[1].name","[NULL]","B1"
          "android_view_dump.activity.view.class_name","android_view_dump.activity[1].view[0].class_name","[NULL]","class_J"
        '''))

  # Handover triggered by Begin (no preceding End after A's window ends): A2
  # stays open (dur=-1) and B2 starts at depth 0 on the same thread track.
  def test_same_machine_handover_by_begin(self):
    return DiffTestBlueprint(
        trace=Tar({
            'a.pb': _TRACE_A,
            'b.pb': _TRACE_B_HANDOVER_BY_BEGIN,
            'c.pb': _TRACE_C,
        }),
        query='''
          WITH tid100_slices AS (
            SELECT s.ts, s.dur, s.name, s.depth, t.utid
            FROM slice s
            JOIN thread_track tt ON s.track_id = tt.id
            JOIN thread t USING (utid)
            WHERE t.tid = 100
          ),
          thread_ordinals AS (
            SELECT utid, ROW_NUMBER() OVER (ORDER BY MIN(ts)) AS thread_ordinal
            FROM tid100_slices
            GROUP BY utid
          )
          SELECT o.thread_ordinal, s.ts, s.dur, s.name, s.depth
          FROM tid100_slices s JOIN thread_ordinals o USING (utid)
          ORDER BY s.ts;
        ''',
        out=Csv('''
          "thread_ordinal","ts","dur","name","depth"
          1,10,80,"A1",0
          1,95,-1,"A2",0
          1,120,10,"B2",0
          1,140,-1,"B3",0
          2,210,10,"C1",0
        '''))

  # On handover, a complete (phase X) slice still running at the handover
  # timestamp is cut to dur=-1 with thread_dur cleared, and any open Begin
  # nested beneath it is left at dur=-1 (tid 100). A complete slice that is
  # still on the stack at handover but already finished before the handover
  # timestamp keeps its dur and thread_dur (tid 101).
  def test_same_machine_handover_cuts_running_complete_slice(self):
    return DiffTestBlueprint(
        trace=Tar({
            'a.pb':
                TextProto(r'''
              packet {
                trusted_packet_sequence_id: 1
                timestamp: 10000
                incremental_state_cleared: true
                track_descriptor {
                  uuid: 10
                  thread { pid: 100 tid: 100 }
                }
              }
              packet {
                trusted_packet_sequence_id: 1
                timestamp: 10000
                track_descriptor {
                  uuid: 11
                  thread { pid: 101 tid: 101 }
                }
              }
              packet {
                trusted_packet_sequence_id: 1
                timestamp: 10000
                track_event {
                  track_uuid: 11
                  categories: "cat"
                  name: "A_done"
                  thread_time_absolute_us: 10
                  legacy_event {
                    phase: 88
                    duration_us: 20
                    thread_duration_us: 15
                  }
                }
              }
              packet {
                trusted_packet_sequence_id: 1
                timestamp: 30000
                track_event {
                  track_uuid: 10
                  categories: "cat"
                  name: "A_running"
                  thread_time_absolute_us: 30
                  legacy_event {
                    phase: 88
                    duration_us: 200
                    thread_duration_us: 100
                  }
                }
              }
              packet {
                trusted_packet_sequence_id: 1
                timestamp: 50000
                track_event {
                  track_uuid: 10
                  type: TYPE_SLICE_BEGIN
                  categories: "cat"
                  name: "A_nested"
                }
              }
            '''),
            'b.pb':
                TextProto(r'''
              packet {
                trusted_packet_sequence_id: 2
                timestamp: 40000
                incremental_state_cleared: true
                track_descriptor {
                  uuid: 20
                  thread { pid: 100 tid: 100 }
                }
              }
              packet {
                trusted_packet_sequence_id: 2
                timestamp: 40000
                track_descriptor {
                  uuid: 21
                  thread { pid: 101 tid: 101 }
                }
              }
              packet {
                trusted_packet_sequence_id: 2
                timestamp: 40000
                track_event {
                  track_uuid: 20
                  type: TYPE_SLICE_END
                }
              }
              packet {
                trusted_packet_sequence_id: 2
                timestamp: 100000
                track_event {
                  track_uuid: 20
                  type: TYPE_SLICE_BEGIN
                  categories: "cat"
                  name: "B1"
                }
              }
              packet {
                trusted_packet_sequence_id: 2
                timestamp: 110000
                track_event {
                  track_uuid: 20
                  categories: "cat"
                  name: "B2"
                  legacy_event {
                    phase: 88
                    duration_us: 10
                  }
                }
              }
              packet {
                trusted_packet_sequence_id: 2
                timestamp: 150000
                track_event {
                  track_uuid: 20
                  type: TYPE_SLICE_END
                }
              }
              packet {
                trusted_packet_sequence_id: 2
                timestamp: 100000
                track_event {
                  track_uuid: 21
                  type: TYPE_SLICE_BEGIN
                  categories: "cat"
                  name: "B_after"
                }
              }
              packet {
                trusted_packet_sequence_id: 2
                timestamp: 150000
                track_event {
                  track_uuid: 21
                  type: TYPE_SLICE_END
                }
              }
            '''),
        }),
        query='''
          SELECT t.tid, s.ts, s.dur, s.thread_dur, s.name, s.depth
          FROM slice s
          JOIN thread_track tt ON s.track_id = tt.id
          JOIN thread t USING (utid)
          WHERE t.tid IN (100, 101)
          ORDER BY t.tid, s.ts;
        ''',
        out=Csv('''
          "tid","ts","dur","thread_dur","name","depth"
          100,30000,-1,"[NULL]","A_running",0
          100,50000,-1,"[NULL]","A_nested",1
          100,100000,50000,"[NULL]","B1",0
          100,110000,10000,"[NULL]","B2",1
          101,10000,20000,15000,"A_done",0
          101,100000,50000,"[NULL]","B_after",0
        '''))

  # When the current owner writes to the same thread track through a second
  # source whose tokenized window ends later (track_event up to 200 vs ftrace
  # up to 50), the claim window extends to 200: B's writes inside [51, 200]
  # are dropped and B's write at 201 takes over.
  def test_same_machine_second_source_extends_window(self):
    return DiffTestBlueprint(
        trace=Tar({
            'a.pb':
                TextProto(r'''
              packet {
                timestamp: 10
                ftrace_events {
                  cpu: 0
                  event { timestamp: 10 pid: 100 print { buf: "B|100|A_ftrace" } }
                  event { timestamp: 50 pid: 100 print { buf: "E|100" } }
                }
              }
              packet {
                trusted_packet_sequence_id: 1
                timestamp: 40
                incremental_state_cleared: true
                track_descriptor {
                  uuid: 10
                  thread { pid: 100 tid: 100 }
                }
              }
              packet {
                trusted_packet_sequence_id: 1
                timestamp: 40
                track_event {
                  track_uuid: 10
                  type: TYPE_SLICE_BEGIN
                  categories: "cat"
                  name: "A_te"
                }
              }
              packet {
                trusted_packet_sequence_id: 1
                timestamp: 45
                track_event {
                  track_uuid: 10
                  type: TYPE_SLICE_END
                }
              }
              packet {
                trusted_packet_sequence_id: 1
                timestamp: 200
                track_descriptor {
                  uuid: 11
                  thread { pid: 200 tid: 200 }
                }
              }
              packet {
                trusted_packet_sequence_id: 1
                timestamp: 200
                track_event {
                  track_uuid: 11
                  type: TYPE_INSTANT
                  categories: "cat"
                  name: "A_te_end_marker"
                }
              }
            '''),
            'b.pb':
                TextProto(r'''
              packet {
                timestamp: 150
                ftrace_events {
                  cpu: 0
                  event { timestamp: 150 pid: 100 print { buf: "B|100|B_dropped" } }
                  event { timestamp: 160 pid: 100 print { buf: "E|100" } }
                  event { timestamp: 200 pid: 100 print { buf: "B|100|B_at_end" } }
                  event { timestamp: 201 pid: 100 print { buf: "B|100|B_kept" } }
                  event { timestamp: 220 pid: 100 print { buf: "E|100" } }
                }
              }
            '''),
        }),
        query='''
          WITH tid100_slices AS (
            SELECT s.ts, s.dur, s.name, s.depth, t.utid
            FROM slice s
            JOIN thread_track tt ON s.track_id = tt.id
            JOIN thread t USING (utid)
            WHERE t.tid = 100
          ),
          thread_ordinals AS (
            SELECT utid, ROW_NUMBER() OVER (ORDER BY MIN(ts)) AS thread_ordinal
            FROM tid100_slices
            GROUP BY utid
          )
          SELECT o.thread_ordinal, s.ts, s.dur, s.name, s.depth
          FROM tid100_slices s JOIN thread_ordinals o USING (utid)
          ORDER BY s.ts;
        ''',
        out=Csv('''
          "thread_ordinal","ts","dur","name","depth"
          1,10,40,"A_ftrace",0
          1,40,5,"A_te",1
          1,201,19,"B_kept",0
        '''))

  # On a multi-trace machine, the same trace writing after its own claim window
  # has ended starts a new epoch (cut and clear): A's track_event End at 100
  # does not close A's ftrace Begin at 10 (ftrace window ended at 50).
  def test_same_machine_same_trace_after_own_window_new_epoch(self):
    return DiffTestBlueprint(
        trace=Tar({
            'a.pb':
                TextProto(r'''
              packet {
                timestamp: 10
                ftrace_events {
                  cpu: 0
                  event { timestamp: 10 pid: 100 print { buf: "B|100|A1" } }
                  event { timestamp: 50 pid: 200 print { buf: "E|200" } }
                }
              }
              packet {
                trusted_packet_sequence_id: 1
                timestamp: 100
                incremental_state_cleared: true
                track_descriptor {
                  uuid: 10
                  thread { pid: 100 tid: 100 }
                }
              }
              packet {
                trusted_packet_sequence_id: 1
                timestamp: 100
                track_event {
                  track_uuid: 10
                  type: TYPE_SLICE_END
                }
              }
              packet {
                trusted_packet_sequence_id: 1
                timestamp: 110
                track_event {
                  track_uuid: 10
                  type: TYPE_SLICE_BEGIN
                  categories: "cat"
                  name: "A2"
                }
              }
              packet {
                trusted_packet_sequence_id: 1
                timestamp: 120
                track_event {
                  track_uuid: 10
                  type: TYPE_SLICE_END
                }
              }
            '''),
            'b.pb':
                TextProto(r'''
              packet {
                timestamp: 10
                ftrace_events {
                  cpu: 0
                  event { timestamp: 10  pid: 300 print { buf: "B|300|B_other" } }
                  event { timestamp: 120 pid: 300 print { buf: "E|300" } }
                }
              }
            '''),
        }),
        query='''
          WITH tid100_slices AS (
            SELECT s.ts, s.dur, s.name, s.depth, t.utid
            FROM slice s
            JOIN thread_track tt ON s.track_id = tt.id
            JOIN thread t USING (utid)
            WHERE t.tid = 100
          ),
          thread_ordinals AS (
            SELECT utid, ROW_NUMBER() OVER (ORDER BY MIN(ts)) AS thread_ordinal
            FROM tid100_slices
            GROUP BY utid
          )
          SELECT o.thread_ordinal, s.ts, s.dur, s.name, s.depth
          FROM tid100_slices s JOIN thread_ordinals o USING (utid)
          ORDER BY s.ts;
        ''',
        out=Csv('''
          "thread_ordinal","ts","dur","name","depth"
          1,10,-1,"A1",0
          1,110,10,"A2",0
        '''))

  # Touching spans ([10, 100] and [100, 200]) form a single merged stretch with
  # no gap, so pid/tid identities are not split.
  def test_same_machine_touching_spans_no_split(self):
    return DiffTestBlueprint(
        trace=Tar({
            'a.pb':
                TextProto(r'''
              packet {
                timestamp: 10
                ftrace_events {
                  cpu: 0
                  event { timestamp: 10  pid: 100 print { buf: "B|100|A1" } }
                  event { timestamp: 100 pid: 100 print { buf: "E|100" } }
                }
              }
            '''),
            'b.pb':
                TextProto(r'''
              packet {
                timestamp: 100
                ftrace_events {
                  cpu: 0
                  event { timestamp: 100 pid: 100 print { buf: "B|100|B1" } }
                  event { timestamp: 200 pid: 100 print { buf: "E|100" } }
                }
              }
            '''),
        }),
        query='''
          SELECT
            (SELECT COUNT(*) FROM thread WHERE tid = 100) AS tid100_threads,
            (SELECT COUNT(*) FROM process WHERE pid = 100) AS pid100_processes;
        ''',
        out=Csv('''
          "tid100_threads","pid100_processes"
          1,1
        '''))

  # A tracing_disabled service_event clamps A's span end to 100, creating a gap
  # before B [200, 300] even though A has ftrace events up to 250.
  def test_same_machine_gap_clamped_by_tracing_disabled(self):
    return DiffTestBlueprint(
        trace=Tar({
            'a.pb':
                TextProto(r'''
              packet {
                timestamp: 10
                ftrace_events {
                  cpu: 0
                  event { timestamp: 10  pid: 100 print { buf: "B|100|A1" } }
                  event { timestamp: 250 pid: 100 print { buf: "E|100" } }
                }
              }
              packet {
                timestamp: 100
                service_event {
                  tracing_disabled: true
                }
              }
            '''),
            'b.pb':
                TextProto(r'''
              packet {
                timestamp: 200
                ftrace_events {
                  cpu: 0
                  event { timestamp: 200 pid: 100 print { buf: "B|100|B1" } }
                  event { timestamp: 300 pid: 100 print { buf: "E|100" } }
                }
              }
            '''),
        }),
        query='''
          SELECT
            (SELECT COUNT(*) FROM thread WHERE tid = 100) AS tid100_threads,
            (SELECT COUNT(*) FROM process WHERE pid = 100) AS pid100_processes;
        ''',
        out=Csv('''
          "tid100_threads","pid100_processes"
          2,2
        '''))

  # A tracing_started service_event clamps B's span start to 150, creating a
  # gap after A [10, 90] even though B has stale ftrace events starting at 20.
  def test_same_machine_gap_clamped_by_tracing_started(self):
    return DiffTestBlueprint(
        trace=Tar({
            'a.pb':
                TextProto(r'''
              packet {
                timestamp: 10
                ftrace_events {
                  cpu: 0
                  event { timestamp: 10 pid: 100 print { buf: "B|100|A1" } }
                  event { timestamp: 90 pid: 100 print { buf: "E|100" } }
                }
              }
            '''),
            'b.pb':
                TextProto(r'''
              packet {
                timestamp: 20
                ftrace_events {
                  cpu: 0
                  event { timestamp: 20  pid: 100 print { buf: "B|100|B_stale" } }
                  event { timestamp: 30  pid: 100 print { buf: "E|100" } }
                  event { timestamp: 200 pid: 100 print { buf: "B|100|B1" } }
                  event { timestamp: 300 pid: 100 print { buf: "E|100" } }
                }
              }
              packet {
                timestamp: 150
                service_event {
                  tracing_started: true
                }
              }
            '''),
        }),
        query='''
          SELECT
            (SELECT COUNT(*) FROM thread WHERE tid = 100) AS tid100_threads,
            (SELECT COUNT(*) FROM process WHERE pid = 100) AS pid100_processes;
        ''',
        out=Csv('''
          "tid100_threads","pid100_processes"
          2,2
        '''))

  # Gap splits preserve the swapper (pid 0 / tid 0) while still splitting
  # regular threads such as tid 100.
  def test_same_machine_gap_keeps_swapper(self):
    return DiffTestBlueprint(
        trace=Tar({
            'a.pb':
                TextProto(r'''
              packet {
                timestamp: 10
                ftrace_events {
                  cpu: 0
                  event {
                    timestamp: 10
                    pid: 0
                    sched_switch {
                      prev_comm: "swapper/0"
                      prev_pid: 0
                      prev_prio: 120
                      prev_state: 0
                      next_comm: "worker"
                      next_pid: 100
                      next_prio: 120
                    }
                  }
                  event {
                    timestamp: 50
                    pid: 100
                    sched_switch {
                      prev_comm: "worker"
                      prev_pid: 100
                      prev_prio: 120
                      prev_state: 1
                      next_comm: "swapper/0"
                      next_pid: 0
                      next_prio: 120
                    }
                  }
                }
              }
            '''),
            'c.pb':
                TextProto(r'''
              packet {
                timestamp: 200
                ftrace_events {
                  cpu: 0
                  event {
                    timestamp: 200
                    pid: 0
                    sched_switch {
                      prev_comm: "swapper/0"
                      prev_pid: 0
                      prev_prio: 120
                      prev_state: 0
                      next_comm: "worker"
                      next_pid: 100
                      next_prio: 120
                    }
                  }
                  event {
                    timestamp: 250
                    pid: 100
                    sched_switch {
                      prev_comm: "worker"
                      prev_pid: 100
                      prev_prio: 120
                      prev_state: 1
                      next_comm: "swapper/0"
                      next_pid: 0
                      next_prio: 120
                    }
                  }
                }
              }
            '''),
        }),
        query='''
          SELECT
            (SELECT COUNT(*) FROM thread WHERE tid = 0) AS tid0_threads,
            (SELECT COUNT(*) FROM process WHERE pid = 0) AS pid0_processes,
            (SELECT COUNT(*) FROM thread WHERE tid = 100) AS tid100_threads;
        ''',
        out=Csv('''
          "tid0_threads","pid0_processes","tid100_threads"
          1,1,2
        '''))

  # Traces on different machines get separate thread tracks per machine and have
  # no claim interaction across machines: A's ftrace window [10, 90] on machine
  # 0 covers B's writes [50, 80] on machine 1, yet B's End does not close A1 and
  # B1 is kept on its own thread track.
  def test_same_machine_other_machine_separate(self):
    return DiffTestBlueprint(
        trace=Tar({
            'a.pb':
                TextProto(r'''
              packet {
                timestamp: 10
                ftrace_events {
                  cpu: 0
                  event { timestamp: 10 pid: 100 print { buf: "B|100|A1" } }
                  event { timestamp: 90 pid: 200 print { buf: "B|200|A_late" } }
                }
              }
            '''),
            'b.pb':
                TextProto(r'''
              # Host-machine packet so b.pb's machine_id: 1 is not adopted onto
              # the machine shared with a.pb.
              packet { system_info {} }
              packet {
                machine_id: 1
                timestamp: 50
                ftrace_events {
                  cpu: 0
                  event { timestamp: 50 pid: 100 print { buf: "E|100" } }
                  event { timestamp: 60 pid: 100 print { buf: "B|100|B1" } }
                  event { timestamp: 80 pid: 100 print { buf: "E|100" } }
                }
              }
            '''),
        }),
        query='''
          WITH tid100_slices AS (
            SELECT m.raw_id AS raw_machine_id, s.ts, s.dur, s.name, s.depth, s.track_id
            FROM slice s
            JOIN thread_track tt ON s.track_id = tt.id
            JOIN thread t USING (utid)
            JOIN machine m ON t.machine_id = m.id
            WHERE t.tid = 100
          ),
          track_ordinals AS (
            SELECT track_id, ROW_NUMBER() OVER (ORDER BY MIN(ts)) AS track_ordinal
            FROM tid100_slices
            GROUP BY track_id
          )
          SELECT s.raw_machine_id, o.track_ordinal, s.ts, s.dur, s.name, s.depth
          FROM tid100_slices s JOIN track_ordinals o USING (track_id)
          ORDER BY s.ts;
        ''',
        out=Csv('''
          "raw_machine_id","track_ordinal","ts","dur","name","depth"
          0,1,10,-1,"A1",0
          1,2,60,20,"B1",0
        '''))

  # An untimestamped process_tree packet in post-gap trace C does not record a
  # tokenized timestamp, so C's span stays [210, 220] and the gap split still
  # creates a second thread for tid 100. The untimestamped packet itself sorts
  # at ts 0 and is parsed before the split (a known limitation of
  # untimestamped packets); this test only checks the span.
  def test_same_machine_untimestamped_packet_does_not_extend_span(self):
    return DiffTestBlueprint(
        trace=Tar({
            'a.pb': _TRACE_A,
            'b.pb': _TRACE_B_ATRACE,
            'c.pb': _TRACE_C_UNTIMESTAMPED_LEADING,
        }),
        query='''
          SELECT
            (SELECT COUNT(*) FROM thread WHERE tid = 100) AS tid100_threads,
            (SELECT COUNT(*) FROM process WHERE pid = 100) AS pid100_processes;
        ''',
        out=Csv('''
          "tid100_threads","pid100_processes"
          2,2
        '''))

  # After a gap split, the pre-gap thread row retains its name and keeps a NULL
  # end_ts, while the post-gap thread row starts fresh (unnamed).
  def test_same_machine_atrace_identities_after_gap(self):
    return DiffTestBlueprint(
        trace=Tar({
            'a.pb': _TRACE_A_NAMED,
            'b.pb': _TRACE_B_ATRACE,
            'c.pb': _TRACE_C,
        }),
        query='''
          WITH tid100_threads AS (
            SELECT t.utid, t.name, t.end_ts, MIN(s.ts) AS first_slice_ts
            FROM thread t
            JOIN thread_track tt USING (utid)
            JOIN slice s ON s.track_id = tt.id
            WHERE t.tid = 100
            GROUP BY t.utid
          )
          SELECT
            ROW_NUMBER() OVER (ORDER BY first_slice_ts) AS thread_ordinal,
            name,
            end_ts
          FROM tid100_threads
          ORDER BY thread_ordinal;
        ''',
        out=Csv('''
          "thread_ordinal","name","end_ts"
          1,"old_worker","[NULL]"
          2,"[NULL]","[NULL]"
        '''))

  # Binder args from B land on B-owned tracks (sync transaction on tid 100
  # after handover, async rcv and reply on tid 200); B's dropped oneway Scoped
  # on tid 100 inside A's window produces no args on tid 100.
  def test_same_machine_atrace_and_binder_args(self):
    return DiffTestBlueprint(
        trace=Tar({
            'a.pb': _TRACE_A,
            'b.pb': _TRACE_B_ATRACE_AND_BINDER,
            'c.pb': _TRACE_C,
        }),
        query='''
          SELECT t.tid, s.ts, s.name, a.key, a.display_value
          FROM slice s
          JOIN thread_track tt ON s.track_id = tt.id
          JOIN thread t USING (utid)
          JOIN args a ON s.arg_set_id = a.arg_set_id
          WHERE t.tid IN (100, 200)
          ORDER BY t.tid, s.ts, a.key;
        ''',
        out=Csv('''
          "tid","ts","name","key","display_value"
          100,122,"binder transaction","calling tid","100"
          100,122,"binder transaction","code","0x01 Java Layer Dependent"
          100,122,"binder transaction","destination node","1"
          100,122,"binder transaction","destination process","200"
          100,122,"binder transaction","destination thread","200"
          100,122,"binder transaction","flags","0x00 No Flags Set"
          100,122,"binder transaction","reply transaction?","false"
          100,122,"binder transaction","transaction id","1"
          200,76,"binder async rcv","calling tid","100"
          200,76,"binder async rcv","code","0x01 Java Layer Dependent"
          200,76,"binder async rcv","destination node","1"
          200,76,"binder async rcv","destination process","200"
          200,76,"binder async rcv","flags","0x01 this is a one-way call: async, no return; "
          200,76,"binder async rcv","reply transaction?","false"
          200,76,"binder async rcv","transaction id","3"
          200,124,"binder reply","calling tid","200"
          200,124,"binder reply","code","0x00 Java Layer Dependent"
          200,124,"binder reply","destination node","0"
          200,124,"binder reply","destination process","100"
          200,124,"binder reply","destination thread","100"
          200,124,"binder reply","flags","0x00 No Flags Set"
          200,124,"binder reply","reply transaction?","true"
          200,124,"binder reply","transaction id","2"
        '''))

  # Regression guard for the cross-trace flush of per-machine slice stacks:
  # args attached to B's unterminated slice B3 are committed when pending
  # slices are flushed at end of trace.
  def test_same_machine_track_event_open_slice_args(self):
    return DiffTestBlueprint(
        trace=Tar({
            'a.pb': _TRACK_EVENT_TRACE_A,
            'b.pb': _TRACK_EVENT_TRACE_B_WITH_OPEN_ARG,
            'c.pb': _TRACK_EVENT_TRACE_C,
        }),
        query='''
          SELECT s.ts, s.dur, s.name, a.key, a.string_value
          FROM slice s
          JOIN thread_track tt ON s.track_id = tt.id
          JOIN thread t USING (utid)
          JOIN args a ON s.arg_set_id = a.arg_set_id
          WHERE t.tid = 100 AND a.key = 'debug.open_arg'
          ORDER BY s.ts;
        ''',
        out=Csv('''
          "ts","dur","name","key","string_value"
          140,-1,"B3","debug.open_arg","from_b3"
        '''))

  # Spans from another machine (machine 1 bridging [15, 250]) do not bridge a
  # gap on machine 0 ([10, 20] and [200, 300]), so tid 100 still splits on
  # machine 0 while machine 1 keeps a single thread.
  def test_same_machine_gap_ignores_other_machine(self):
    return DiffTestBlueprint(
        trace=Tar({
            'a.pb':
                TextProto(r'''
              packet {
                timestamp: 10
                ftrace_events {
                  cpu: 0
                  event { timestamp: 10 pid: 100 print { buf: "B|100|A1" } }
                  event { timestamp: 20 pid: 100 print { buf: "E|100" } }
                }
              }
            '''),
            'b.pb':
                TextProto(r'''
              # Host-machine packet so b.pb's machine_id: 1 is not adopted onto
              # the machine shared with a.pb and c.pb.
              packet { system_info {} }
              packet {
                machine_id: 1
                timestamp: 15
                ftrace_events {
                  cpu: 0
                  event { timestamp: 15  pid: 100 print { buf: "B|100|B1" } }
                  event { timestamp: 250 pid: 100 print { buf: "E|100" } }
                }
              }
            '''),
            'c.pb':
                TextProto(r'''
              packet {
                timestamp: 200
                ftrace_events {
                  cpu: 0
                  event { timestamp: 200 pid: 100 print { buf: "B|100|C1" } }
                  event { timestamp: 300 pid: 100 print { buf: "E|100" } }
                }
              }
            '''),
        }),
        query='''
          SELECT
            (SELECT COUNT(*) FROM thread t JOIN machine m ON t.machine_id = m.id
             WHERE t.tid = 100 AND m.raw_id = 0) AS host_tid100_threads,
            (SELECT COUNT(*) FROM thread t JOIN machine m ON t.machine_id = m.id
             WHERE t.tid = 100 AND m.raw_id = 1) AS other_tid100_threads;
        ''',
        out=Csv('''
          "host_tid100_threads","other_tid100_threads"
          2,1
        '''))

  # Gap splits clear pid-namespace maps: a pre-gap process_tree maps namespaced
  # (pid 1, tid 2) under trusted_pid 1000 to root (pid 1000, tid 1001), while a
  # post-gap track_descriptor with the same namespaced ids does not reuse that
  # mapping.
  def test_same_machine_gap_clears_namespaces(self):
    return DiffTestBlueprint(
        trace=Tar({
            'a.pb':
                TextProto(r'''
              packet {
                timestamp: 10
                process_tree {
                  processes { pid: 1000 cmdline: "ns_proc" nspid: 1 }
                  threads { tid: 1001 tgid: 1000 nstid: 2 }
                }
              }
              packet {
                trusted_packet_sequence_id: 1
                trusted_pid: 1000
                timestamp: 10
                incremental_state_cleared: true
                track_descriptor {
                  uuid: 10
                  thread { pid: 1 tid: 2 }
                }
              }
              packet {
                trusted_packet_sequence_id: 1
                trusted_pid: 1000
                timestamp: 10
                track_event {
                  track_uuid: 10
                  type: TYPE_SLICE_BEGIN
                  categories: "cat"
                  name: "A_ns"
                }
              }
              packet {
                trusted_packet_sequence_id: 1
                trusted_pid: 1000
                timestamp: 20
                track_event {
                  track_uuid: 10
                  type: TYPE_SLICE_END
                }
              }
            '''),
            'b.pb':
                TextProto(r'''
              packet {
                trusted_packet_sequence_id: 2
                trusted_pid: 1000
                timestamp: 200
                incremental_state_cleared: true
                track_descriptor {
                  uuid: 20
                  thread { pid: 1 tid: 2 }
                }
              }
              packet {
                trusted_packet_sequence_id: 2
                trusted_pid: 1000
                timestamp: 200
                track_event {
                  track_uuid: 20
                  type: TYPE_SLICE_BEGIN
                  categories: "cat"
                  name: "B_ns"
                }
              }
              packet {
                trusted_packet_sequence_id: 2
                trusted_pid: 1000
                timestamp: 210
                track_event {
                  track_uuid: 20
                  type: TYPE_SLICE_END
                }
              }
            '''),
        }),
        query='''
          SELECT s.ts, s.name, t.tid, p.pid
          FROM slice s
          JOIN thread_track tt ON s.track_id = tt.id
          JOIN thread t USING (utid)
          LEFT JOIN process p USING (upid)
          ORDER BY s.ts;
        ''',
        out=Csv('''
          "ts","name","tid","pid"
          10,"A_ns",1001,1000
          200,"B_ns",2,1
        '''))

  # Non-owner AddArgs (binder_transaction_alloc_buf from B on tid 100 inside
  # A's window) is dropped, while the owner's AddArgs (A's alloc_buf on
  # tid 101) lands on its open binder transaction slice.
  def test_same_machine_non_owner_add_args_dropped(self):
    return DiffTestBlueprint(
        trace=Tar({
            'a.pb':
                TextProto(r'''
              packet {
                timestamp: 10
                ftrace_events {
                  cpu: 0
                  event { timestamp: 10 pid: 100 binder_transaction { debug_id: 1 target_node: 1 to_proc: 200 to_thread: 0 reply: 0 code: 1 flags: 0 } }
                  event { timestamp: 10 pid: 101 binder_transaction { debug_id: 2 target_node: 1 to_proc: 200 to_thread: 0 reply: 0 code: 1 flags: 0 } }
                  event { timestamp: 30 pid: 101 binder_transaction_alloc_buf { debug_id: 2 data_size: 111 offsets_size: 11 } }
                  event { timestamp: 95 pid: 200 binder_transaction_received { debug_id: 1 } }
                }
              }
            '''),
            'b.pb':
                TextProto(r'''
              packet {
                timestamp: 20
                ftrace_events {
                  cpu: 0
                  event { timestamp: 20  pid: 100 binder_transaction_alloc_buf { debug_id: 1 data_size: 999 offsets_size: 99 } }
                  event { timestamp: 100 pid: 300 print { buf: "B|300|B_marker" } }
                }
              }
            '''),
        }),
        query='''
          SELECT t.tid, s.ts, s.name, a.key, a.int_value
          FROM slice s
          JOIN thread_track tt ON s.track_id = tt.id
          JOIN thread t USING (utid)
          JOIN args a ON s.arg_set_id = a.arg_set_id
          WHERE t.tid IN (100, 101) AND a.key IN ('data size', 'offsets size')
          ORDER BY t.tid, s.ts, a.key;
        ''',
        out=Csv('''
          "tid","ts","name","key","int_value"
          101,10,"binder transaction","data size",111
          101,10,"binder transaction","offsets size",11
        '''))

  # GetTopmostSliceOnTrack is claim-gated: legacy flow v1 events from B on
  # tid 100 inside A's window do not bind to A's open slice, while A's flow
  # before handover and B's flow after handover both bind normally.
  def test_same_machine_topmost_slice_only_for_owner(self):
    return DiffTestBlueprint(
        trace=Tar({
            'a.pb':
                TextProto(r'''
              packet {
                trusted_packet_sequence_id: 1
                timestamp: 10
                incremental_state_cleared: true
                track_descriptor {
                  uuid: 10
                  thread { pid: 100 tid: 100 }
                }
              }
              packet {
                trusted_packet_sequence_id: 1
                timestamp: 10
                track_descriptor {
                  uuid: 11
                  thread { pid: 200 tid: 200 }
                }
              }
              packet {
                trusted_packet_sequence_id: 1
                timestamp: 10
                track_event {
                  track_uuid: 10
                  type: TYPE_SLICE_BEGIN
                  categories: "cat"
                  name: "A1"
                }
              }
              packet {
                trusted_packet_sequence_id: 1
                timestamp: 20
                track_event {
                  track_uuid: 10
                  categories: "cat"
                  name: "f_a"
                  legacy_event { phase: 115 unscoped_id: 1 }
                }
              }
              packet {
                trusted_packet_sequence_id: 1
                timestamp: 30
                track_event {
                  track_uuid: 11
                  type: TYPE_SLICE_BEGIN
                  categories: "cat"
                  name: "A_dst"
                }
              }
              packet {
                trusted_packet_sequence_id: 1
                timestamp: 40
                track_event {
                  track_uuid: 11
                  categories: "cat"
                  name: "f_a"
                  legacy_event { phase: 102 unscoped_id: 1 bind_to_enclosing: true }
                }
              }
              packet {
                trusted_packet_sequence_id: 1
                timestamp: 90
                track_event {
                  track_uuid: 10
                  type: TYPE_SLICE_END
                }
              }
              packet {
                trusted_packet_sequence_id: 1
                timestamp: 95
                track_event {
                  track_uuid: 11
                  type: TYPE_SLICE_END
                }
              }
            '''),
            'b.pb':
                TextProto(r'''
              packet {
                trusted_packet_sequence_id: 2
                timestamp: 50
                incremental_state_cleared: true
                track_descriptor {
                  uuid: 20
                  thread { pid: 100 tid: 100 }
                }
              }
              packet {
                trusted_packet_sequence_id: 2
                timestamp: 50
                track_descriptor {
                  uuid: 21
                  thread { pid: 300 tid: 300 }
                }
              }
              packet {
                trusted_packet_sequence_id: 2
                timestamp: 50
                track_event {
                  track_uuid: 20
                  categories: "cat"
                  name: "f_b_dropped"
                  legacy_event { phase: 115 unscoped_id: 2 }
                }
              }
              packet {
                trusted_packet_sequence_id: 2
                timestamp: 60
                track_event {
                  track_uuid: 21
                  type: TYPE_SLICE_BEGIN
                  categories: "cat"
                  name: "B_dst1"
                }
              }
              packet {
                trusted_packet_sequence_id: 2
                timestamp: 70
                track_event {
                  track_uuid: 21
                  categories: "cat"
                  name: "f_b_dropped"
                  legacy_event { phase: 102 unscoped_id: 2 bind_to_enclosing: true }
                }
              }
              packet {
                trusted_packet_sequence_id: 2
                timestamp: 80
                track_event {
                  track_uuid: 21
                  type: TYPE_SLICE_END
                }
              }
              packet {
                trusted_packet_sequence_id: 2
                timestamp: 120
                track_event {
                  track_uuid: 20
                  type: TYPE_SLICE_BEGIN
                  categories: "cat"
                  name: "B2"
                }
              }
              packet {
                trusted_packet_sequence_id: 2
                timestamp: 130
                track_event {
                  track_uuid: 20
                  categories: "cat"
                  name: "f_b_kept"
                  legacy_event { phase: 115 unscoped_id: 3 }
                }
              }
              packet {
                trusted_packet_sequence_id: 2
                timestamp: 140
                track_event {
                  track_uuid: 21
                  type: TYPE_SLICE_BEGIN
                  categories: "cat"
                  name: "B_dst2"
                }
              }
              packet {
                trusted_packet_sequence_id: 2
                timestamp: 150
                track_event {
                  track_uuid: 21
                  categories: "cat"
                  name: "f_b_kept"
                  legacy_event { phase: 102 unscoped_id: 3 bind_to_enclosing: true }
                }
              }
              packet {
                trusted_packet_sequence_id: 2
                timestamp: 190
                track_event {
                  track_uuid: 20
                  type: TYPE_SLICE_END
                }
              }
              packet {
                trusted_packet_sequence_id: 2
                timestamp: 200
                track_event {
                  track_uuid: 21
                  type: TYPE_SLICE_END
                }
              }
            '''),
        }),
        query='''
          SELECT s_out.name AS slice_out, s_in.name AS slice_in
          FROM flow f
          JOIN slice s_out ON f.slice_out = s_out.id
          JOIN slice s_in ON f.slice_in = s_in.id
          ORDER BY s_out.ts, s_in.ts;
        ''',
        out=Csv('''
          "slice_out","slice_in"
          "A1","A_dst"
          "B2","B_dst2"
        '''))

  # A dropped negative-duration Scoped as B's first post-window write still
  # takes the claim and cuts A's running Scoped slice at its own timestamp
  # (110 < 90 + 40), before B's later write at 140 (> 130).
  def test_same_machine_negative_scoped_handover_cuts_at_ts(self):
    return DiffTestBlueprint(
        trace=Tar({
            'a.pb':
                TextProto(r'''
              packet {
                timestamp: 90
                perfetto_metatrace {
                  event_name: "X"
                  thread_id: 100
                  event_duration_ns: 40
                }
              }
              packet {
                timestamp: 100
                perfetto_metatrace {
                  event_name: "A_end"
                  thread_id: 200
                  event_duration_ns: 1
                }
              }
            '''),
            'b.pb':
                TextProto(r'''
              packet {
                timestamp: 95
                perfetto_metatrace {
                  event_name: "B_dropped"
                  thread_id: 100
                  event_duration_ns: 5
                }
              }
              packet {
                timestamp: 110
                perfetto_metatrace {
                  event_name: "Bad"
                  thread_id: 100
                  event_duration_ns: 18446744073709551615
                }
              }
              packet {
                timestamp: 140
                perfetto_metatrace {
                  event_name: "B1"
                  thread_id: 100
                  event_duration_ns: 10
                }
              }
            '''),
        }),
        query='''
          SELECT s.ts, s.dur, s.name, s.depth
          FROM slice s
          JOIN thread_track tt ON s.track_id = tt.id
          JOIN thread t USING (utid)
          WHERE t.tid = 100
          ORDER BY s.ts;
        ''',
        out=Csv('''
          "ts","dur","name","depth"
          90,-1,"X",0
          140,10,"B1",0
        '''))
