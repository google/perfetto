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

from python.generators.diff_tests.testing import Path, DataPath, Metric, Systrace
from python.generators.diff_tests.testing import Csv, Json, TextProto, BinaryProto
from python.generators.diff_tests.testing import DiffTestBlueprint, TraceInjector
from python.generators.diff_tests.testing import TestSuite
from python.generators.diff_tests.testing import PrintProfileProto


class AndroidParser(TestSuite):

  def test_android_system_property_counter(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000
          android_system_property {
            values {
              name: "debug.tracing.screen_state"
              value: "2"
            }
            values {
              name: "debug.tracing.device_state"
              value: "some_state_from_sysprops"
            }
          }
        }
        packet {
          ftrace_events {
            cpu: 1
            event {
              timestamp: 2000
              pid: 1
              print {
                buf: "C|1000|ScreenState|1\n"
              }
            }
            event {
              timestamp: 3000
              pid: 1
              print {
                buf: "N|1000|DeviceStateChanged|some_state_from_atrace\n"
              }
            }
          }
        }
        """),
        query="""
        SELECT t.name, c.id, c.ts, c.value
        FROM counter_track t JOIN counter c ON t.id = c.track_id
        WHERE name = 'ScreenState';
        """,
        out=Csv("""
        "name","id","ts","value"
        "ScreenState",0,1000,2.000000
        "ScreenState",1,2000,1.000000
        """))

  def test_android_system_property_slice(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000
          android_system_property {
            values {
              name: "debug.tracing.screen_state"
              value: "2"
            }
            values {
              name: "debug.tracing.device_state"
              value: "some_state_from_sysprops"
            }
          }
        }
        packet {
          ftrace_events {
            cpu: 1
            event {
              timestamp: 2000
              pid: 1
              print {
                buf: "C|1000|ScreenState|1\n"
              }
            }
            event {
              timestamp: 3000
              pid: 1
              print {
                buf: "N|1000|DeviceStateChanged|some_state_from_atrace\n"
              }
            }
          }
        }
        """),
        query="""
        SELECT t.name, s.id, s.ts, s.dur, s.name
        FROM track t JOIN slice s ON s.track_id = t.id
        WHERE t.name = 'DeviceStateChanged';
        """,
        out=Csv("""
        "name","id","ts","dur","name"
        "DeviceStateChanged",0,1000,0,"some_state_from_sysprops"
        "DeviceStateChanged",1,3000,0,"some_state_from_atrace"
        """))

  def test_binder_txn_sync_good(self):
    return DiffTestBlueprint(
        trace=Systrace(
            """          client-521390  [005] ..... 137012.464739: binder_command: cmd=0x40406300 BC_TRANSACTION
          client-521390  [005] ..... 137012.464741: binder_transaction: transaction=5149 dest_node=5143 dest_proc=521383 dest_thread=0 reply=0 flags=0x0 code=0x3
          server-521383  [004] ..... 137012.464771: binder_transaction_received: transaction=5149
          server-521383  [004] ..... 137012.464772: binder_return: cmd=0x80407202 BR_TRANSACTION
          server-521383  [004] ..... 137012.464815: binder_command: cmd=0x40086303 BC_FREE_BUFFER
          server-521383  [004] ..... 137012.464823: binder_command: cmd=0x40406301 BC_REPLY
          server-521383  [004] ..... 137012.464826: binder_transaction: transaction=5150 dest_node=0 dest_proc=521390 dest_thread=521390 reply=1 flags=0x20 code=0x3
          server-521383  [004] ..... 137012.464837: binder_return: cmd=0x7206 BR_TRANSACTION_COMPLETE
          client-521390  [005] ..... 137012.464847: binder_return: cmd=0x7206 BR_TRANSACTION_COMPLETE
          client-521390  [005] ..... 137012.464848: binder_transaction_received: transaction=5150
          client-521390  [005] ..... 137012.464849: binder_return: cmd=0x80407203 BR_REPLY
          """),
        query="""
      SELECT
        dur
      FROM slice
      ORDER BY dur;
      """,
        out=Csv("""
      "dur"
      55000
      107000
      """))

  def test_binder_txn_sync_bad_request(self):
    return DiffTestBlueprint(
        trace=Systrace(
            """          client-521349  [005] ..... 137004.281009: binder_command: cmd=0x40406300 BC_TRANSACTION
          client-521349  [005] ..... 137004.281010: binder_transaction: transaction=5135 dest_node=5129 dest_proc=521347 dest_thread=0 reply=0 flags=0x0 code=0x3
          client-521349  [005] ..... 137004.281410: binder_return: cmd=0x7211 BR_FAILED_REPLY
          """),
        query="""
      SELECT
        dur
      FROM slice
      ORDER BY dur;
      """,
        out=Csv("""
      "dur"
      400000
      """))

  def test_binder_txn_sync_bad_reply(self):
    return DiffTestBlueprint(
        trace=Systrace(
            """          client-521332  [007] ..... 136996.112660: binder_command: cmd=0x40406300 BC_TRANSACTION
          client-521332  [007] ..... 136996.112662: binder_transaction: transaction=5120 dest_node=5114 dest_proc=521330 dest_thread=0 reply=0 flags=0x0 code=0x3
          server-521330  [000] ..... 136996.112714: binder_transaction_received: transaction=5120
          server-521330  [000] ..... 136996.112715: binder_return: cmd=0x80407202 BR_TRANSACTION
          server-521330  [000] ..... 136996.112752: binder_command: cmd=0x40086303 BC_FREE_BUFFER
          server-521330  [000] ..... 136996.112758: binder_command: cmd=0x40406301 BC_REPLY
          server-521330  [000] ..... 136996.112760: binder_transaction: transaction=5121 dest_node=0 dest_proc=521332 dest_thread=521332 reply=1 flags=0x20 code=0x3
          server-521330  [000] ..... 136996.113163: binder_return: cmd=0x7206 BR_TRANSACTION_COMPLETE
          client-521332  [007] ..... 136996.113201: binder_return: cmd=0x7206 BR_TRANSACTION_COMPLETE
          client-521332  [007] ..... 136996.113201: binder_return: cmd=0x7211 BR_FAILED_REPLY
          """),
        query="""
      SELECT
        dur
      FROM slice
      ORDER BY dur;
      """,
        out=Csv("""
      "dur"
      46000
      539000
      """))

  def test_binder_txn_oneway_good(self):
    return DiffTestBlueprint(
        trace=Systrace(
            """          client-521406  [003] ..... 137020.679833: binder_command: cmd=0x40406300 BC_TRANSACTION
          client-521406  [003] ..... 137020.679834: binder_transaction: transaction=5161 dest_node=5155 dest_proc=521404 dest_thread=0 reply=0 flags=0x1 code=0x3
          client-521406  [003] ..... 137020.679843: binder_return: cmd=0x7206 BR_TRANSACTION_COMPLETE
          server-521404  [006] ..... 137020.679890: binder_transaction_received: transaction=5161
          server-521404  [006] ..... 137020.679890: binder_return: cmd=0x80407202 BR_TRANSACTION
          """),
        query="""
      SELECT
        dur
      FROM slice
      ORDER BY dur;
      """,
        out=Csv("""
      "dur"
      0
      0
      """))

  def test_android_user_list_dedup(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          trusted_pid: 1
          user_list {
            users {
              type: "android.os.usertype.full.SECONDARY"
              uid: 10
            }
          }
        }
        packet {
          trusted_pid: 2
          user_list {
            users {
              type: "android.os.usertype.full.SECONDARY"
              uid: 10
            }
          }
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.user_list;
        SELECT android_user_id, type FROM android_user_list
        ORDER BY android_user_id;
        """,
        out=Csv("""
        "android_user_id","type"
        10,"android.os.usertype.full.SECONDARY"
        """))

  # Tests when counter_tack.machine_id is not null.
  def test_android_system_property_counter_machine_id(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000
          android_system_property {
            values {
              name: "debug.tracing.screen_state"
              value: "2"
            }
            values {
              name: "debug.tracing.device_state"
              value: "some_state_from_sysprops"
            }
          }
          machine_id: 1001
        }
        packet {
          ftrace_events {
            cpu: 1
            event {
              timestamp: 2000
              pid: 1
              print {
                buf: "C|1000|ScreenState|1\n"
              }
            }
            event {
              timestamp: 3000
              pid: 1
              print {
                buf: "N|1000|DeviceStateChanged|some_state_from_atrace\n"
              }
            }
          }
          machine_id: 1001
        }
        """),
        query="""
        SELECT t.name, c.id, c.ts, c.value
        FROM counter_track t JOIN counter c ON t.id = c.track_id
        WHERE name = 'ScreenState'
          AND t.machine_id IS NOT NULL;
        """,
        out=Csv("""
          "name","id","ts","value"
          "ScreenState",0,1000,2.000000
          "ScreenState",1,2000,1.000000
        """))

  def test_android_framework_track_event_process(self):
    return DiffTestBlueprint(
        trace=Path('android_framework_track_event.textproto'),
        query="""
        SELECT
          p.pid,
          p.name,
          p.uid,
          t.start_seq_id,
          t.package_uid,
          t.caller_uid,
          t.defining_uid,
          t.fw_start_ts,
          t.fw_end_ts
        FROM __intrinsic_android_track_event_process t
        JOIN process p USING (upid);
        """,
        out=Csv("""
          "pid","name","uid","start_seq_id","package_uid","caller_uid","defining_uid","fw_start_ts","fw_end_ts"
          100,"com.example.app",10001,42,10002,10003,10004,2000,5000
        """))

  def test_android_framework_track_event_process_died(self):
    return DiffTestBlueprint(
        trace=Path('android_framework_track_event_process_died.textproto'),
        query="""
        SELECT
          p.pid,
          t.start_seq_id,
          t.fw_start_ts,
          t.fw_end_ts,
          p.end_ts,
          t.exit_reason,
          t.exit_sub_reason
        FROM __intrinsic_android_track_event_process t
        JOIN process p USING (upid)
        ORDER BY p.pid, t.upid;
        """,
        out=Csv("""
          "pid","start_seq_id","fw_start_ts","fw_end_ts","end_ts","exit_reason","exit_sub_reason"
          100,1,1000000000,2000000000,2000000000,"APP_EXIT_REASON_CRASH","APP_EXIT_SUBREASON_TOO_MANY_CACHED"
          100,3,3000000000,"[NULL]","[NULL]","[NULL]","[NULL]"
          200,2,1000000000,3000000000,3000000000,"APP_EXIT_REASON_ANR","[NULL]"
          300,4,1000000000,"[NULL]","[NULL]","APP_EXIT_REASON_ANR","[NULL]"
          400,5,"[NULL]",2000000000,2000000000,"APP_EXIT_REASON_LOW_MEMORY","[NULL]"
          500,6,1000000000,"[NULL]","[NULL]","[NULL]","[NULL]"
          600,"[NULL]","[NULL]","[NULL]","[NULL]","APP_EXIT_REASON_SIGNALED","[NULL]"
          700,7,"[NULL]",2000000000,2000000000,"APP_EXIT_REASON_FREEZER","[NULL]"
          800,9,1000000000,"[NULL]","[NULL]","[NULL]","[NULL]"
          1100,10,1000000000,4000000000,2000000000,"[NULL]","[NULL]"
          1100,11,3000000000,"[NULL]","[NULL]","[NULL]","[NULL]"
        """))

  def test_android_framework_track_event_system_server_restart(self):
    # Framework process events from a new process: system_server restarted.
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 0
          trusted_packet_sequence_id: 1
          incremental_state_cleared: true
          track_descriptor { uuid: 1 process { pid: 1000 } }
        }
        packet {
          timestamp: 1000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 1
            [com.android.internal.FrameworksBaseTrackEvent.process_start_event] {
              pid: 2000
            }
          }
        }
        packet {
          timestamp: 2000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 1
            [com.android.internal.FrameworksBaseTrackEvent.binder_died_event] {
              pid: 2000
            }
          }
        }
        packet {
          timestamp: 5000
          trusted_packet_sequence_id: 2
          incremental_state_cleared: true
          track_descriptor { uuid: 2 process { pid: 3000 } }
        }
        packet {
          timestamp: 6000
          trusted_packet_sequence_id: 2
          track_event {
            type: TYPE_INSTANT
            track_uuid: 2
            [com.android.internal.FrameworksBaseTrackEvent.process_start_event] {
              pid: 4000
            }
          }
        }
        """),
        query="""
        SELECT
          ts,
          severity,
          name,
          extract_arg(arg_set_id, 'old_system_server_pid') AS old_pid,
          extract_arg(arg_set_id, 'new_system_server_pid') AS new_pid
        FROM _trace_import_logs
        WHERE name = 'android_system_server_restart';
        """,
        out=Csv("""
          "ts","severity","name","old_pid","new_pid"
          6000,"data_loss","android_system_server_restart",1000,3000
        """))

  def test_android_framework_track_event_enum(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 0
          incremental_state_cleared: true
          track_descriptor { uuid: 2 thread { pid: 100 tid: 100 } }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 100
          extension_descriptor {
            extension_set {
              file {
                package: "com.android.internal"
                name: "fbte_enums.proto"
                enum_type {
                  name: "TriggerType"
                  value { name: "TRIGGER_TYPE_UNKNOWN" number: 0 }
                  value { name: "TRIGGER_TYPE_JOB" number: 4 }
                }
                enum_type {
                  name: "HostingTypeId"
                  value { name: "HOSTING_TYPE_UNKNOWN" number: 0 }
                  value { name: "HOSTING_TYPE_SERVICE" number: 11 }
                }
              }
            }
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 2000
          track_event {
            track_uuid: 2
            type: TYPE_INSTANT
            [com.android.internal.FrameworksBaseTrackEvent.process_start_event] {
              pid: 100
              trigger_type: TRIGGER_TYPE_JOB
              hosting_type: HOSTING_TYPE_SERVICE
            }
          }
        }
        """),
        query="""
        SELECT trigger_type, hosting_type
        FROM __intrinsic_android_track_event_process;
        """,
        out=Csv("""
          "trigger_type","hosting_type"
          "TRIGGER_TYPE_JOB","HOSTING_TYPE_SERVICE"
        """))

  def test_android_process_state(self):
    return DiffTestBlueprint(
        trace=Path('android_process_state.textproto'),
        query="""
        SELECT
          t.ts,
          p.pid,
          t.proc_state,
          t.oom_score,
          t.capability_flags,
          t.process_group,
          t.reason,
          t.seq_id,
          t.cpu_time_reasons,
          t.implicit_cpu_time_reasons,
          t.freeze_policy_flags,
          t.is_initial
        FROM __intrinsic_android_process_state t
        JOIN process p USING (upid)
        ORDER BY p.pid, t.ts, t.reason;
        """,
        out=Csv("""
          "ts","pid","proc_state","oom_score","capability_flags","process_group","reason","seq_id","cpu_time_reasons","implicit_cpu_time_reasons","freeze_policy_flags","is_initial"
          "[NULL]",100,"PROCESS_STATE_TOP",0,1,"PROCESS_GROUP_TOP_APP","[NULL]","[NULL]","[NULL]","[NULL]","[NULL]",1
          "[NULL]",200,"PROCESS_STATE_TOP",0,1,"PROCESS_GROUP_TOP_APP","[NULL]","[NULL]","[NULL]","[NULL]","[NULL]",1
          2000,200,"PROCESS_STATE_IMPORTANT_FOREGROUND",200,0,"PROCESS_GROUP_FOREGROUND","OOM_ADJ_REASON_START_RECEIVER",10,0,0,0,0
          4000,200,"PROCESS_STATE_CACHED_ACTIVITY",900,0,"PROCESS_GROUP_BACKGROUND","OOM_ADJ_REASON_BIND_SERVICE",11,5,2,11,0
          "[NULL]",300,"PROCESS_STATE_PERSISTENT",-1000,1,"PROCESS_GROUP_SYSTEM","[NULL]","[NULL]","[NULL]","[NULL]","[NULL]",1
          "[NULL]",400,"PROCESS_STATE_FOREGROUND_SERVICE",0,0,"PROCESS_GROUP_UNKNOWN","[NULL]","[NULL]","[NULL]","[NULL]","[NULL]",1
          "[NULL]",500,"PROCESS_STATE_TOP",0,1,"PROCESS_GROUP_TOP_APP","[NULL]","[NULL]","[NULL]","[NULL]","[NULL]",1
          2000,500,"PROCESS_STATE_IMPORTANT_FOREGROUND",300,0,"PROCESS_GROUP_BACKGROUND","OOM_ADJ_REASON_BIND_SERVICE",21,"[NULL]","[NULL]","[NULL]",0
          2000,500,"PROCESS_STATE_BOUND_FOREGROUND_SERVICE",250,0,"PROCESS_GROUP_FOREGROUND","OOM_ADJ_REASON_START_RECEIVER",20,"[NULL]","[NULL]","[NULL]",0
        """))

  def test_android_process_state_start_ts(self):
    return DiffTestBlueprint(
        trace=Path('android_process_state_start_ts.textproto'),
        query="""
        SELECT
          t.ts,
          p.pid,
          t.proc_state,
          t.is_initial,
          t.state_start_ts
        FROM __intrinsic_android_process_state t
        JOIN process p USING (upid)
        ORDER BY p.pid, t.ts, t.reason;
        """,
        out=Csv("""
          "ts","pid","proc_state","is_initial","state_start_ts"
          "[NULL]",100,"PROCESS_STATE_TOP",1,500
          "[NULL]",200,"PROCESS_STATE_TOP",1,1200
          2000,200,"PROCESS_STATE_IMPORTANT_FOREGROUND",0,"[NULL]"
          3000,200,"PROCESS_STATE_CACHED_ACTIVITY",0,"[NULL]"
          "[NULL]",300,"PROCESS_STATE_TOP",1,"[NULL]"
          2000,300,"PROCESS_STATE_IMPORTANT_FOREGROUND",0,"[NULL]"
          "[NULL]",400,"PROCESS_STATE_FOREGROUND_SERVICE",1,"[NULL]"
          "[NULL]",500,"PROCESS_STATE_RECEIVER",1,1500
          "[NULL]",600,"PROCESS_STATE_SERVICE",1,"[NULL]"
          2000,600,"PROCESS_STATE_CACHED_EMPTY",0,"[NULL]"
          "[NULL]",700,"PROCESS_STATE_SERVICE",1,"[NULL]"
          2000,700,"PROCESS_STATE_CACHED_EMPTY",0,"[NULL]"
          "[NULL]",800,"PROCESS_STATE_RECEIVER",1,"[NULL]"
          "[NULL]",900,"PROCESS_STATE_RECEIVER",1,"[NULL]"
          "[NULL]",1000,"PROCESS_STATE_RECEIVER",1,1200
          "[NULL]",1100,"PROCESS_STATE_TOP",1,2000
          3000,1100,"PROCESS_STATE_CACHED_EMPTY",0,"[NULL]"
          "[NULL]",1200,"PROCESS_STATE_TOP",1,"[NULL]"
          2000,1200,"PROCESS_STATE_CACHED_EMPTY",0,"[NULL]"
        """))

  def test_android_process_state_invalid_start_ts_stat(self):
    return DiffTestBlueprint(
        trace=Path('android_process_state_start_ts.textproto'),
        query="""
        SELECT name, idx, severity, source, value
        FROM stats
        WHERE name = 'android_process_state_invalid_start_ts';
        """,
        out=Csv("""
          "name","idx","severity","source","value"
          "android_process_state_invalid_start_ts","[NULL]","notice","analysis",3
        """))

  def test_android_process_state_invalid_start_ts_logs(self):
    return DiffTestBlueprint(
        trace=Path('android_process_state_start_ts.textproto'),
        query="""
        SELECT
          l.ts,
          l.severity,
          l.name,
          extract_arg(l.arg_set_id, 'reason') AS reason,
          extract_arg(l.arg_set_id, 'source') AS source,
          extract_arg(l.arg_set_id, 'field') AS field,
          extract_arg(l.arg_set_id, 'pid') AS pid,
          extract_arg(l.arg_set_id, 'upid') = p.upid AS upid_matches,
          extract_arg(l.arg_set_id, 'event_ts') AS event_ts,
          extract_arg(l.arg_set_id, 'start_ns') AS start_ns,
          extract_arg(l.arg_set_id, 'start_ts') AS start_ts
        FROM _trace_import_logs AS l
        JOIN process AS p ON p.pid = extract_arg(l.arg_set_id, 'pid')
        WHERE l.name = 'android_process_state_invalid_start_ts'
        ORDER BY l.ts, pid;
        """,
        out=Csv("""
          "ts","severity","name","reason","source","field","pid","upid_matches","event_ts","start_ns","start_ts"
          2000,"notice","android_process_state_invalid_start_ts","after_event","process_state_changed","prev_proc_state_start_ns",600,1,2000,2500,2500
          10000,"notice","android_process_state_invalid_start_ts","negative","process_dump","proc_state_start_ns",800,1,10000,-5,"[NULL]"
          10000,"notice","android_process_state_invalid_start_ts","after_event","process_dump","proc_state_start_ns",900,1,10000,12000,12000
        """))

  def test_android_process_state_start_ts_after_died_event(self):
    # A process that never changes state but dies at 2000 with a
    # prev_proc_state_start_ns (2500) after the died event. The died event
    # inserts no row, but the start is just as invalid.
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000
          process_tree {
            processes { pid: 100 ppid: 1 cmdline: "proc100" }
          }
        }
        packet {
          timestamp: 2000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            name: "process_state_died"
            [com.android.internal.FrameworksBaseTrackEvent.process_state_died_event] {
              pid: 100
              uid: 10001
              prev_proc_state: PROCESS_STATE_SERVICE
              prev_proc_state_start_ns: 2500
            }
          }
        }
        """),
        query="""
        SELECT
          (
            SELECT state_start_ts
            FROM __intrinsic_android_process_state
            WHERE is_initial = 1
          ) AS state_start_ts,
          (
            SELECT value
            FROM stats
            WHERE name = 'android_process_state_invalid_start_ts'
          ) AS stat_value,
          extract_arg(arg_set_id, 'reason') AS reason,
          extract_arg(arg_set_id, 'source') AS source,
          extract_arg(arg_set_id, 'field') AS field,
          extract_arg(arg_set_id, 'pid') AS pid,
          extract_arg(arg_set_id, 'event_ts') AS event_ts,
          extract_arg(arg_set_id, 'start_ns') AS start_ns,
          extract_arg(arg_set_id, 'start_ts') AS start_ts
        FROM _trace_import_logs
        WHERE name = 'android_process_state_invalid_start_ts';
        """,
        out=Csv("""
          "state_start_ts","stat_value","reason","source","field","pid","event_ts","start_ns","start_ts"
          "[NULL]",1,"after_event","process_state_died","prev_proc_state_start_ns",100,2000,2500,2500
        """))

  def test_android_freezer_start_times_invalid_stat_and_log(self):
    # Exercises PID 1400 in freezer_start_times.textproto under a MONOTONIC
    # trace clock: event_ts and start_ts are in trace time while start_ns stays
    # CLOCK_BOOTTIME. PIDs 1100 and 1300 have 0 (unknown) and must not warn.
    return DiffTestBlueprint(
        trace=Path('freezer_start_times.textproto'),
        query="""
        SELECT
          (
            SELECT value
            FROM stats
            WHERE name = 'android_process_state_invalid_start_ts'
          ) AS stat_value,
          l.ts,
          extract_arg(l.arg_set_id, 'reason') AS reason,
          extract_arg(l.arg_set_id, 'source') AS source,
          extract_arg(l.arg_set_id, 'field') AS field,
          extract_arg(l.arg_set_id, 'pid') AS pid,
          extract_arg(l.arg_set_id, 'event_ts') AS event_ts,
          extract_arg(l.arg_set_id, 'start_ns') AS start_ns,
          extract_arg(l.arg_set_id, 'start_ts') AS start_ts
        FROM _trace_import_logs AS l
        WHERE l.name = 'android_process_state_invalid_start_ts'
        ORDER BY l.ts, pid;
        """,
        out=Csv("""
          "stat_value","ts","reason","source","field","pid","event_ts","start_ns","start_ts"
          1,5500000000,"after_event","freezer_event","unfrozen_start_ns",1400,5500000000,6000000001,5500000001
        """))

  def test_android_freezer_dump_and_event_invalid_start_ts(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000
          process_tree {
            processes { pid: 100 ppid: 1 cmdline: "proc100" }
            processes { pid: 200 ppid: 1 cmdline: "proc200" }
            processes { pid: 300 ppid: 1 cmdline: "proc300" }
          }
        }
        packet {
          timestamp: 2000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            name: "unfreeze"
            [com.android.internal.FrameworksBaseTrackEvent.freezer_event] {
              pid: 100
              uid: 10001
              frozen_dur_ms: 1
              frozen_start_ns: -10
              unfreeze_reason: UFR_NONE
            }
          }
        }
        packet {
          timestamp: 5000
          [com.android.internal.FrameworksBaseTracePacket.android_freezer_state] {
            record {
              pid: 200
              uid: 10002
              unfrozen_dur_ms: 1
              unfrozen_start_ns: -20
              unfreeze_reason: UFR_NONE
            }
            record {
              pid: 300
              uid: 10003
              frozen_dur_ms: 1
              frozen_start_ns: 6000
            }
          }
        }
        """),
        query="""
        SELECT
          (
            SELECT value
            FROM stats
            WHERE name = 'android_process_state_invalid_start_ts'
          ) AS stat_value,
          extract_arg(l.arg_set_id, 'reason') AS reason,
          extract_arg(l.arg_set_id, 'source') AS source,
          extract_arg(l.arg_set_id, 'field') AS field,
          extract_arg(l.arg_set_id, 'pid') AS pid,
          extract_arg(l.arg_set_id, 'event_ts') AS event_ts,
          extract_arg(l.arg_set_id, 'start_ns') AS start_ns,
          extract_arg(l.arg_set_id, 'start_ts') AS start_ts,
          f.unfrozen_start_ts,
          f.frozen_start_ts
        FROM _trace_import_logs AS l
        JOIN process AS p ON p.pid = extract_arg(l.arg_set_id, 'pid')
        JOIN __intrinsic_android_freezer_state AS f ON f.upid = p.upid
        WHERE l.name = 'android_process_state_invalid_start_ts'
        ORDER BY l.ts, pid;
        """,
        out=Csv("""
          "stat_value","reason","source","field","pid","event_ts","start_ns","start_ts","unfrozen_start_ts","frozen_start_ts"
          3,"negative","freezer_event","frozen_start_ns",100,2000,-10,"[NULL]","[NULL]","[NULL]"
          3,"negative","freezer_dump","unfrozen_start_ns",200,5000,-20,"[NULL]","[NULL]","[NULL]"
          3,"after_event","freezer_dump","frozen_start_ns",300,5000,6000,6000,"[NULL]","[NULL]"
        """))

  def test_android_process_state_delta_negative_and_non_earliest(self):
    # Negative prev_proc_state_start_ns on a process's earliest delta is
    # dropped and logged; a non-earliest delta skips prev_* decoding entirely.
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000
          process_tree {
            processes { pid: 100 ppid: 1 cmdline: "proc100" }
          }
        }
        packet {
          timestamp: 2000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            name: "proc_state_change"
            [com.android.internal.FrameworksBaseTrackEvent.process_state_changed_event] {
              pid: 100
              uid: 10001
              prev_proc_state: PROCESS_STATE_TOP
              cur_proc_state: PROCESS_STATE_SERVICE
              prev_proc_state_start_ns: -5
              reason: 3
              seq_id: 1
            }
          }
        }
        packet {
          timestamp: 3000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            name: "proc_state_change"
            [com.android.internal.FrameworksBaseTrackEvent.process_state_changed_event] {
              pid: 100
              uid: 10001
              prev_proc_state: PROCESS_STATE_SERVICE
              cur_proc_state: PROCESS_STATE_CACHED_EMPTY
              prev_proc_state_start_ns: 9999
              reason: 3
              seq_id: 2
            }
          }
        }
        """),
        query="""
        SELECT
          (
            SELECT state_start_ts
            FROM __intrinsic_android_process_state
            WHERE is_initial = 1
          ) AS state_start_ts,
          (
            SELECT value
            FROM stats
            WHERE name = 'android_process_state_invalid_start_ts'
          ) AS stat_value,
          extract_arg(arg_set_id, 'reason') AS reason,
          extract_arg(arg_set_id, 'source') AS source,
          extract_arg(arg_set_id, 'field') AS field,
          extract_arg(arg_set_id, 'event_ts') AS event_ts,
          extract_arg(arg_set_id, 'start_ns') AS start_ns,
          extract_arg(arg_set_id, 'start_ts') AS start_ts
        FROM _trace_import_logs
        WHERE name = 'android_process_state_invalid_start_ts';
        """,
        out=Csv("""
          "state_start_ts","stat_value","reason","source","field","event_ts","start_ns","start_ts"
          "[NULL]",1,"negative","process_state_changed","prev_proc_state_start_ns",2000,-5,"[NULL]"
        """))

  def test_android_process_state_start_ts_clock_conversion(self):
    # The trace clock is MONOTONIC, which is BOOTTIME - 9000. Packets are
    # timestamped in BOOTTIME, like the proc_state_start_ns /
    # prev_proc_state_start_ns values, and both must be converted to trace time.
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          clock_snapshot {
            primary_trace_clock: BUILTIN_CLOCK_MONOTONIC
            clocks { clock_id: 6 timestamp: 10000 }
            clocks { clock_id: 3 timestamp: 1000 }
          }
          trusted_uid: 9999
          trusted_packet_sequence_id: 1
        }
        packet {
          timestamp: 10000
          timestamp_clock_id: 6
          process_tree {
            processes { pid: 100 ppid: 1 cmdline: "proc100" }
            processes { pid: 200 ppid: 1 cmdline: "proc200" }
          }
        }
        packet {
          timestamp: 12000
          timestamp_clock_id: 6
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            name: "proc_state_change"
            [com.android.internal.FrameworksBaseTrackEvent.process_state_changed_event] {
              pid: 200
              uid: 10002
              prev_proc_state: PROCESS_STATE_TOP
              cur_proc_state: PROCESS_STATE_CACHED_EMPTY
              prev_proc_state_start_ns: 11000
              reason: 3
              seq_id: 1
            }
          }
        }
        packet {
          timestamp: 20000
          timestamp_clock_id: 6
          [com.android.internal.FrameworksBaseTracePacket.android_process_state] {
            record {
              pid: 100
              uid: 10001
              proc_state: 1002
              proc_state_start_ns: 10500
            }
          }
        }
        """),
        query="""
        SELECT
          t.ts,
          p.pid,
          t.proc_state,
          t.is_initial,
          t.state_start_ts
        FROM __intrinsic_android_process_state t
        JOIN process p USING (upid)
        ORDER BY p.pid, t.ts;
        """,
        out=Csv("""
          "ts","pid","proc_state","is_initial","state_start_ts"
          "[NULL]",100,"PROCESS_STATE_TOP",1,1500
          "[NULL]",200,"PROCESS_STATE_TOP",1,2000
          3000,200,"PROCESS_STATE_CACHED_EMPTY",0,"[NULL]"
        """))

  def test_android_process_state_died(self):
    return DiffTestBlueprint(
        trace=Path('android_process_state_died.textproto'),
        query="""
        SELECT
          t.ts,
          p.pid,
          t.proc_state,
          t.oom_score,
          t.capability_flags,
          t.process_group,
          t.is_initial,
          t.state_start_ts
        FROM __intrinsic_android_process_state t
        JOIN process p USING (upid)
        ORDER BY p.pid, t.ts;
        """,
        out=Csv("""
          "ts","pid","proc_state","oom_score","capability_flags","process_group","is_initial","state_start_ts"
          "[NULL]",100,"PROCESS_STATE_TOP",0,1,"[NULL]",1,"[NULL]"
          1500,100,"PROCESS_STATE_CACHED_EMPTY",900,0,"[NULL]",0,"[NULL]"
          "[NULL]",200,"PROCESS_STATE_FOREGROUND_SERVICE",200,4,"[NULL]",1,1000
          "[NULL]",300,"PROCESS_STATE_SERVICE",500,0,"[NULL]",1,"[NULL]"
          "[NULL]",400,"PROCESS_STATE_SERVICE",500,"[NULL]","[NULL]",1,700
          2000,400,"PROCESS_STATE_RECEIVER",200,"[NULL]","[NULL]",0,"[NULL]"
          "[NULL]",500,"PROCESS_STATE_CACHED_EMPTY",999,0,"PROCESS_GROUP_BACKGROUND",1,1300
        """))

  def test_android_process_state_died_unknown_pid(self):
    return DiffTestBlueprint(
        trace=Path('android_process_state_died.textproto'),
        query="""
        SELECT
          ts,
          severity,
          name,
          extract_arg(arg_set_id, 'source') AS source,
          extract_arg(arg_set_id, 'pid') AS pid
        FROM _trace_import_logs
        WHERE name = 'android_track_event_process_unknown'
        ORDER BY ts, pid;
        """,
        out=Csv("""
          "ts","severity","name","source","pid"
          5500,"notice","android_track_event_process_unknown","process_state_died",999
        """))

  def test_android_freezer_state_start_times(self):
    return DiffTestBlueprint(
        trace=Path('freezer_start_times.textproto'),
        query="""
        SELECT
          t.ts,
          p.pid,
          t.unfrozen_dur_ms,
          t.frozen_dur_ms,
          t.unfreeze_reason,
          t.unfrozen_start_ts,
          t.frozen_start_ts,
          t.is_initial
        FROM __intrinsic_android_freezer_state t
        JOIN process p USING (upid)
        ORDER BY p.pid, t.ts;
        """,
        out=Csv("""
          "ts","pid","unfrozen_dur_ms","frozen_dur_ms","unfreeze_reason","unfrozen_start_ts","frozen_start_ts","is_initial"
          4500000000,600,"[NULL]",500,"UFR_ACTIVITY","[NULL]",3000000000,0
          5500000000,700,1500,"[NULL]","[NULL]",4000000000,"[NULL]",0
          "[NULL]",800,"[NULL]","[NULL]","UFR_NONE",2500000000,"[NULL]",1
          "[NULL]",900,"[NULL]","[NULL]","[NULL]","[NULL]",3500000000,1
          "[NULL]",1000,"[NULL]","[NULL]","[NULL]","[NULL]","[NULL]",1
          5500000000,1100,2000,"[NULL]","[NULL]","[NULL]","[NULL]",0
          "[NULL]",1200,"[NULL]","[NULL]","UFR_NONE",6499500000,"[NULL]",1
          "[NULL]",1300,"[NULL]","[NULL]","[NULL]","[NULL]","[NULL]",1
          5500000000,1400,1000,"[NULL]","[NULL]","[NULL]","[NULL]",0
          "[NULL]",1500,"[NULL]","[NULL]","[NULL]","[NULL]",6700000000,1
        """))

  def test_android_freezer_dump_explicit_zero_unfrozen_start(self):
    # A frozen dump record with an explicit unfrozen_start_ns: 0 must stay
    # frozen (unfreeze_reason = NULL) rather than being treated as UFR_NONE.
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000
          process_tree {
            processes { pid: 100 ppid: 1 cmdline: "proc100" }
          }
        }
        packet {
          timestamp: 5000
          [com.android.internal.FrameworksBaseTracePacket.android_freezer_state] {
            record {
              pid: 100
              uid: 10001
              frozen_dur_ms: 1000
              unfrozen_start_ns: 0
            }
          }
        }
        """),
        query="""
        SELECT
          t.ts,
          p.pid,
          t.unfreeze_reason,
          t.unfrozen_start_ts,
          t.frozen_start_ts,
          t.is_initial
        FROM __intrinsic_android_freezer_state t
        JOIN process p USING (upid)
        ORDER BY p.pid;
        """,
        out=Csv("""
          "ts","pid","unfreeze_reason","unfrozen_start_ts","frozen_start_ts","is_initial"
          "[NULL]",100,"[NULL]","[NULL]","[NULL]",1
        """))

  def test_android_freezer_state(self):
    return DiffTestBlueprint(
        trace=Path('android_process_state.textproto'),
        query="""
        SELECT
          t.ts,
          p.pid,
          t.unfrozen_dur_ms,
          t.frozen_dur_ms,
          t.unfreeze_reason,
          t.is_initial
        FROM __intrinsic_android_freezer_state t
        JOIN process p USING (upid)
        ORDER BY p.pid, t.ts;
        """,
        out=Csv("""
          "ts","pid","unfrozen_dur_ms","frozen_dur_ms","unfreeze_reason","is_initial"
          "[NULL]",100,"[NULL]","[NULL]","UFR_ACTIVITY",1
          3000,200,100,300,"UFR_BIND_SERVICE",0
          "[NULL]",600,"[NULL]","[NULL]","UFR_PING",1
          "[NULL]",700,"[NULL]","[NULL]","UFR_NONE",1
          "[NULL]",800,"[NULL]","[NULL]","[NULL]",1
        """))

  def test_android_process_group(self):
    return DiffTestBlueprint(
        trace=Path('android_process_state.textproto'),
        query="""
        SELECT
          t.ts,
          p.pid,
          t.uid,
          t.process_group
        FROM __intrinsic_android_process_group t
        JOIN process p USING (upid)
        ORDER BY p.pid, t.ts;
        """,
        out=Csv("""
          "ts","pid","uid","process_group"
          3500,200,10002,"PROCESS_GROUP_DEFAULT"
        """))

  def test_android_process_group_events(self):
    # pid 100: several calls, including a repeated group (not deduplicated).
    # pid 200: a call without cur_process_group (defensive: producers always
    # write it).
    # pid 300: in the trace-stop dump but without calls, so no rows.
    # pid 400: calls but not in the trace-stop dump, through the
    # Process.setProcessGroup(pid, group) overload, which has no uid.
    # pid 0 (meaning the calling process) is ignored; unknown pid 998 is
    # dropped.
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 500
          process_tree {
            processes { pid: 100 ppid: 1 cmdline: "proc100" }
            processes { pid: 200 ppid: 1 cmdline: "proc200" }
            processes { pid: 300 ppid: 1 cmdline: "proc300" }
            processes { pid: 400 ppid: 1 cmdline: "proc400" }
          }
        }
        packet {
          timestamp: 1000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            name: "set_process_group"
            [com.android.internal.FrameworksBaseTrackEvent.process_group_changed_event] {
              pid: 100
              uid: 10001
              cur_process_group: PROCESS_GROUP_TOP_APP
            }
          }
        }
        packet {
          timestamp: 1500
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            name: "set_process_group"
            [com.android.internal.FrameworksBaseTrackEvent.process_group_changed_event] {
              pid: 200
              uid: 10002
            }
          }
        }
        packet {
          timestamp: 2000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            name: "set_process_group"
            [com.android.internal.FrameworksBaseTrackEvent.process_group_changed_event] {
              pid: 100
              uid: 10001
              cur_process_group: PROCESS_GROUP_BACKGROUND
            }
          }
        }
        packet {
          timestamp: 2200
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            name: "set_process_group"
            [com.android.internal.FrameworksBaseTrackEvent.process_group_changed_event] {
              pid: 400
              cur_process_group: PROCESS_GROUP_FOREGROUND
            }
          }
        }
        packet {
          timestamp: 2500
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            name: "set_process_group"
            [com.android.internal.FrameworksBaseTrackEvent.process_group_changed_event] {
              pid: 0
              uid: 1000
              cur_process_group: PROCESS_GROUP_SYSTEM
            }
          }
        }
        packet {
          timestamp: 2600
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            name: "set_process_group"
            [com.android.internal.FrameworksBaseTrackEvent.process_group_changed_event] {
              pid: 998
              uid: 10998
              cur_process_group: PROCESS_GROUP_DEFAULT
            }
          }
        }
        packet {
          timestamp: 3000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            name: "set_process_group"
            [com.android.internal.FrameworksBaseTrackEvent.process_group_changed_event] {
              pid: 100
              uid: 10001
              cur_process_group: PROCESS_GROUP_BACKGROUND
            }
          }
        }
        packet {
          timestamp: 10000
          [com.android.internal.FrameworksBaseTracePacket.android_process_state] {
            record { pid: 100 uid: 10001 proc_state: 1015 process_group: 2 }
            record { pid: 300 uid: 10003 proc_state: 1002 process_group: 7 }
          }
        }
        """),
        query="""
        SELECT
          t.ts,
          p.pid,
          t.uid,
          t.process_group
        FROM __intrinsic_android_process_group t
        JOIN process p USING (upid)
        ORDER BY p.pid, t.ts;
        """,
        out=Csv("""
          "ts","pid","uid","process_group"
          1000,100,10001,"PROCESS_GROUP_TOP_APP"
          2000,100,10001,"PROCESS_GROUP_BACKGROUND"
          3000,100,10001,"PROCESS_GROUP_BACKGROUND"
          1500,200,10002,"[NULL]"
          2200,400,"[NULL]","PROCESS_GROUP_FOREGROUND"
        """))

  def test_android_process_group_unknown_pid(self):
    return DiffTestBlueprint(
        trace=Path('android_process_state.textproto'),
        query="""
        SELECT
          ts,
          name,
          extract_arg(arg_set_id, 'source') AS source,
          extract_arg(arg_set_id, 'pid') AS pid
        FROM _trace_import_logs
        WHERE name = 'android_track_event_process_unknown'
        ORDER BY ts, pid;
        """,
        out=Csv("""
          "ts","name","source","pid"
          2400,"android_track_event_process_unknown","process_group_changed",999
        """))

  def test_android_process_state_metadata(self):
    return DiffTestBlueprint(
        trace=Path('android_process_state_metadata.textproto'),
        query="""
        SELECT
          p.pid,
          p.name,
          p.uid,
          p.android_user_id,
          t.start_seq_id,
          t.fw_start_ts,
          t.fw_end_ts,
          p.end_ts
        FROM process p
        LEFT JOIN __intrinsic_android_track_event_process t
          ON t.upid = p.upid
        WHERE p.pid > 0
        ORDER BY p.pid;
        """,
        out=Csv("""
          "pid","name","uid","android_user_id","start_seq_id","fw_start_ts","fw_end_ts","end_ts"
          100,"com.example.appa",10001,0,1,1000000000,"[NULL]","[NULL]"
          200,"com.example.dumps_only",20001,0,10,"[NULL]","[NULL]","[NULL]"
          300,"system_server",1000,0,"[NULL]","[NULL]","[NULL]","[NULL]"
          400,"com.example.pre_existing",40001,0,5,"[NULL]",3000000000,3000000000
          500,"com.example.started_late",50001,0,6,2000000000,"[NULL]","[NULL]"
        """))

  def test_android_process_state_metadata_freezer(self):
    return DiffTestBlueprint(
        trace=Path('android_process_state_metadata.textproto'),
        query="""
        SELECT t.ts, p.pid, t.unfreeze_reason, t.is_initial
        FROM __intrinsic_android_freezer_state t
        JOIN process p USING (upid)
        ORDER BY p.pid, t.ts;
        """,
        out=Csv("""
          "ts","pid","unfreeze_reason","is_initial"
          "[NULL]",200,"UFR_PING",1
          2500000000,400,"UFR_BINDER_TXNS",0
        """))

  def test_android_process_state_metadata_process_group(self):
    return DiffTestBlueprint(
        trace=Path('android_process_state_metadata.textproto'),
        query="""
        SELECT t.ts, p.pid, t.process_group
        FROM __intrinsic_android_process_group t
        JOIN process p USING (upid)
        ORDER BY p.pid, t.ts;
        """,
        out=Csv("""
          "ts","pid","process_group"
          2600000000,400,"PROCESS_GROUP_DEFAULT"
        """))

  def test_android_process_state_metadata_state(self):
    return DiffTestBlueprint(
        trace=Path('android_process_state_metadata.textproto'),
        query="""
        SELECT
          t.ts,
          p.pid,
          t.proc_state,
          t.oom_score,
          t.capability_flags,
          t.process_group,
          t.reason,
          t.seq_id,
          t.is_initial
        FROM __intrinsic_android_process_state t
        JOIN process p USING (upid)
        ORDER BY p.pid, t.ts;
        """,
        out=Csv("""
          "ts","pid","proc_state","oom_score","capability_flags","process_group","reason","seq_id","is_initial"
          "[NULL]",100,"PROCESS_STATE_TOP",100,0,"PROCESS_GROUP_TOP_APP","[NULL]","[NULL]",1
          "[NULL]",200,"PROCESS_STATE_PERSISTENT",-1000,0,"PROCESS_GROUP_SYSTEM","[NULL]","[NULL]",1
          "[NULL]",300,"PROCESS_STATE_PERSISTENT",-1000,0,"PROCESS_GROUP_UNKNOWN","[NULL]","[NULL]",1
          "[NULL]",400,"PROCESS_STATE_TOP",0,1,"PROCESS_GROUP_TOP_APP","[NULL]","[NULL]",1
          2000000000,400,"PROCESS_STATE_IMPORTANT_FOREGROUND",200,0,"PROCESS_GROUP_FOREGROUND","OOM_ADJ_REASON_START_RECEIVER",7,0
          "[NULL]",500,"PROCESS_STATE_TOP",100,0,"PROCESS_GROUP_TOP_APP","[NULL]","[NULL]",1
        """))

  def test_android_process_state_capability_flags(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 500
          process_tree {
            processes { pid: 100 ppid: 1 cmdline: "proc100" }
          }
        }
        packet {
          timestamp: 1000
          track_descriptor {
            uuid: 1
            thread { pid: 100 tid: 100 thread_name: "main" }
          }
        }
        packet {
          timestamp: 2000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 1
            name: "proc_state_change"
            [com.android.internal.FrameworksBaseTrackEvent.process_state_changed_event] {
              pid: 100
              uid: 10001
              prev_proc_state: PROCESS_STATE_TOP
              cur_proc_state: PROCESS_STATE_FOREGROUND_SERVICE
              prev_capability_flags: 3
              cur_capability_flags: -2147483131
            }
          }
        }
        """),
        query="""
        SELECT
          t.ts,
          t.is_initial,
          t.capability_flags,
          a.flat_key,
          a.key,
          a.string_value,
          a.value_type
        FROM __intrinsic_android_process_state t
        JOIN args a USING (arg_set_id)
        ORDER BY t.is_initial DESC, a.key;
        """,
        out=Csv("""
          "ts","is_initial","capability_flags","flat_key","key","string_value","value_type"
          "[NULL]",1,3,"capability_flags","capability_flags[0]","PROCESS_CAPABILITY_FOREGROUND_LOCATION","string"
          "[NULL]",1,3,"capability_flags","capability_flags[1]","PROCESS_CAPABILITY_FOREGROUND_CAMERA","string"
          2000,0,-2147483131,"capability_flags","capability_flags[0]","PROCESS_CAPABILITY_FOREGROUND_LOCATION","string"
          2000,0,-2147483131,"capability_flags","capability_flags[1]","PROCESS_CAPABILITY_FOREGROUND_MICROPHONE","string"
          2000,0,-2147483131,"capability_flags","capability_flags[2]","0x80000200","string"
        """))

  def test_android_process_state_freeze_and_cpu_flags(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 500
          process_tree {
            processes { pid: 100 ppid: 1 cmdline: "proc100" }
          }
        }
        packet {
          timestamp: 1000
          track_descriptor {
            uuid: 1
            thread { pid: 100 tid: 100 thread_name: "main" }
          }
        }
        packet {
          timestamp: 2000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 1
            name: "proc_state_change"
            [com.android.internal.FrameworksBaseTrackEvent.process_state_changed_event] {
              pid: 100
              uid: 10001
              prev_proc_state: PROCESS_STATE_TOP
              cur_proc_state: PROCESS_STATE_CACHED_ACTIVITY
              prev_capability_flags: 0
              cur_capability_flags: 384
              cpu_time_reasons: 5
              implicit_cpu_time_reasons: 26
              freeze_policy_flags: 59
            }
          }
        }
        packet {
          timestamp: 3000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 1
            name: "proc_state_change"
            [com.android.internal.FrameworksBaseTrackEvent.process_state_changed_event] {
              pid: 100
              uid: 10001
              prev_proc_state: PROCESS_STATE_CACHED_ACTIVITY
              cur_proc_state: PROCESS_STATE_TOP
              prev_capability_flags: 384
              cur_capability_flags: 0
              cpu_time_reasons: 0
              implicit_cpu_time_reasons: 0
              freeze_policy_flags: 0
            }
          }
        }
        """),
        query="""
        SELECT
          t.ts,
          t.is_initial,
          t.capability_flags,
          t.cpu_time_reasons,
          t.implicit_cpu_time_reasons,
          t.freeze_policy_flags,
          a.flat_key,
          a.key,
          a.string_value
        FROM __intrinsic_android_process_state t
        LEFT JOIN args a USING (arg_set_id)
        ORDER BY t.is_initial DESC, t.ts, a.key;
        """,
        out=Csv("""
          "ts","is_initial","capability_flags","cpu_time_reasons","implicit_cpu_time_reasons","freeze_policy_flags","flat_key","key","string_value"
          "[NULL]",1,0,"[NULL]","[NULL]","[NULL]","[NULL]","[NULL]","[NULL]"
          2000,0,384,5,26,59,"capability_flags","capability_flags[0]","PROCESS_CAPABILITY_CPU_TIME"
          2000,0,384,5,26,59,"capability_flags","capability_flags[1]","PROCESS_CAPABILITY_IMPLICIT_CPU_TIME"
          2000,0,384,5,26,59,"cpu_time_reasons","cpu_time_reasons[0]","CPU_TIME_REASON_OTHER"
          2000,0,384,5,26,59,"cpu_time_reasons","cpu_time_reasons[1]","CPU_TIME_REASON_TRANSMITTED_LEGACY"
          2000,0,384,5,26,59,"freeze_policy_flags","freeze_policy_flags[0]","FREEZER_FLAG_IS_FROZEN"
          2000,0,384,5,26,59,"freeze_policy_flags","freeze_policy_flags[1]","FREEZER_FLAG_IS_PENDING_FREEZE"
          2000,0,384,5,26,59,"freeze_policy_flags","freeze_policy_flags[2]","FREEZER_FLAG_FREEZE_POLICY"
          2000,0,384,5,26,59,"freeze_policy_flags","freeze_policy_flags[3]","FREEZER_FLAG_AGGRESSIVE_FREEZING"
          2000,0,384,5,26,59,"freeze_policy_flags","freeze_policy_flags[4]","0x20"
          2000,0,384,5,26,59,"implicit_cpu_time_reasons","implicit_cpu_time_reasons[0]","CPU_TIME_REASON_TRANSMITTED"
          2000,0,384,5,26,59,"implicit_cpu_time_reasons","implicit_cpu_time_reasons[1]","CPU_TIME_REASON_ALLOW_LIST"
          2000,0,384,5,26,59,"implicit_cpu_time_reasons","implicit_cpu_time_reasons[2]","0x10"
          3000,0,0,0,0,0,"[NULL]","[NULL]","[NULL]"
        """))

  def test_android_service_state_changed_flags(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000
          track_descriptor {
            uuid: 1
            thread { pid: 100 tid: 100 thread_name: "main" }
          }
        }
        packet {
          timestamp: 2000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 1
            name: "fgs_start"
            [com.android.internal.FrameworksBaseTrackEvent.fg_service_state_changed_event] {
              pid: 100
              uid: 10001
              component_name: "com.example/.MyFgService"
              foreground_service_type: -2147483639
            }
          }
        }
        packet {
          timestamp: 3000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 1
            name: "service_binding"
            [com.android.internal.FrameworksBaseTrackEvent.service_state_changed_event] {
              pid: 100
              uid: 10001
              component_name: "com.example/.MyBoundService"
              bind_flags_32: -2147482559
              bind_flags_32_to_64: 5
            }
          }
        }
        """),
        query="""
        SELECT
          s.ts,
          s.name,
          a.flat_key,
          a.key,
          a.string_value,
          a.value_type
        FROM slice s
        JOIN args a USING (arg_set_id)
        WHERE a.flat_key GLOB '*foreground_service_type'
           OR a.flat_key GLOB '*bind_flags*'
        ORDER BY s.ts, a.key;
        """,
        out=Csv("""
          "ts","name","flat_key","key","string_value","value_type"
          2000,"fgs_start","fg_service_state_changed_event.foreground_service_type","fg_service_state_changed_event.foreground_service_type[0]","FOREGROUND_SERVICE_TYPE_DATA_SYNC","string"
          2000,"fgs_start","fg_service_state_changed_event.foreground_service_type","fg_service_state_changed_event.foreground_service_type[1]","FOREGROUND_SERVICE_TYPE_LOCATION","string"
          2000,"fgs_start","fg_service_state_changed_event.foreground_service_type","fg_service_state_changed_event.foreground_service_type[2]","0x80000000","string"
          3000,"service_binding","service_state_changed_event.bind_flags_32","service_state_changed_event.bind_flags_32[0]","SERVICE_BIND_FLAG_AUTO_CREATE","string"
          3000,"service_binding","service_state_changed_event.bind_flags_32","service_state_changed_event.bind_flags_32[1]","SERVICE_BIND_FLAG_IMPORTANT","string"
          3000,"service_binding","service_state_changed_event.bind_flags_32","service_state_changed_event.bind_flags_32[2]","SERVICE_BIND_FLAG_EXTERNAL_SERVICE","string"
          3000,"service_binding","service_state_changed_event.bind_flags_32","service_state_changed_event.bind_flags_32[3]","0x400","string"
          3000,"service_binding","service_state_changed_event.bind_flags_32_to_64","service_state_changed_event.bind_flags_32_to_64[0]","SERVICE_BIND_FLAG_LONG_BYPASS_USER_NETWORK_RESTRICTIONS","string"
          3000,"service_binding","service_state_changed_event.bind_flags_32_to_64","service_state_changed_event.bind_flags_32_to_64[1]","SERVICE_BIND_FLAG_LONG_ALLOW_FREEZE","string"
        """))

  # Display-video frames are linked to the SurfaceFlinger vsync id of the
  # composite that produced them by matching VideoFrame.pts_us to
  # VirtualDisplayComposite.present_time_us.
  def test_android_video_frame_vsync_link(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          clock_snapshot {
            primary_trace_clock: BUILTIN_CLOCK_BOOTTIME
            clocks { clock_id: 6 timestamp: 1000000 }
            clocks { clock_id: 3 timestamp: 0 }
          }
          trusted_uid: 9999
          trusted_packet_sequence_id: 1
        }
        packet {
          timestamp: 1500000
          trusted_packet_sequence_id: 2
          [com.android.internal.FrameworksBaseTracePacket.video_frame] {
            display_id: 0
            codec: CODEC_H264
            codec_config: "\x00\x00\x00\x01\x67\x42"
            display_name: "Built-in Screen"
            codec_string: "avc1.42c029"
          }
        }
        packet {
          timestamp: 2500000
          trusted_packet_sequence_id: 2
          [com.android.internal.FrameworksBaseTracePacket.video_frame] {
            display_id: 0
            frame_number: 1
            codec: CODEC_H264
            is_key_frame: true
            pts_us: 1000
            au_data: "\x00\x00\x00\x01\x65\x88"
          }
        }
        packet {
          timestamp: 3500000
          trusted_packet_sequence_id: 2
          [com.android.internal.FrameworksBaseTracePacket.video_frame] {
            display_id: 0
            frame_number: 2
            codec: CODEC_H264
            pts_us: 2000
            au_data: "\x00\x00\x00\x01\x41\x9a"
          }
        }
        packet {
          timestamp: 4500000
          trusted_packet_sequence_id: 2
          [com.android.internal.FrameworksBaseTracePacket.video_frame] {
            display_id: 0
            frame_number: 3
            codec: CODEC_H264
            pts_us: 3000
            au_data: "\x00\x00\x00\x01\x41\x9b"
          }
        }
        # Two virtual displays composited in the same vsync: the present time
        # repeats with the same vsync id, so frame 1 still links.
        packet {
          timestamp: 2000500
          trusted_packet_sequence_id: 3
          [com.android.internal.FrameworksNativeTracePacket.virtual_display_composite] {
            display_id: 11529215046068469761
            vsync_id: 101
            present_time_us: 1000
          }
        }
        packet {
          timestamp: 2000500
          trusted_packet_sequence_id: 3
          [com.android.internal.FrameworksNativeTracePacket.virtual_display_composite] {
            display_id: 11529215046068469762
            vsync_id: 101
            present_time_us: 1000
          }
        }
        # Conflicting vsync ids for one present time: frame 2 stays unlinked.
        packet {
          timestamp: 3000500
          trusted_packet_sequence_id: 3
          [com.android.internal.FrameworksNativeTracePacket.virtual_display_composite] {
            display_id: 11529215046068469761
            vsync_id: 102
            present_time_us: 2000
          }
        }
        packet {
          timestamp: 3000500
          trusted_packet_sequence_id: 3
          [com.android.internal.FrameworksNativeTracePacket.virtual_display_composite] {
            display_id: 11529215046068469762
            vsync_id: 103
            present_time_us: 2000
          }
        }
        # No composite for frame 3, and no frame for this composite.
        packet {
          timestamp: 5000500
          trusted_packet_sequence_id: 3
          [com.android.internal.FrameworksNativeTracePacket.virtual_display_composite] {
            display_id: 11529215046068469761
            vsync_id: 104
            present_time_us: 4000
          }
        }
        """),
        query="""
        SELECT frame_number, pts_us, frame_timeline_vsync_id
        FROM __intrinsic_video_frames
        WHERE COALESCE(is_config, 0) = 0
        ORDER BY frame_number;
        """,
        out=Csv("""
          "frame_number","pts_us","frame_timeline_vsync_id"
          1,1000,101
          2,2000,"[NULL]"
          3,3000,"[NULL]"
        """))

  def test_android_track_event_process_unknown(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          clock_snapshot {
            primary_trace_clock: BUILTIN_CLOCK_BOOTTIME
            clocks { clock_id: 6 timestamp: 0 }
            clocks { clock_id: 3 timestamp: 0 }
          }
          trusted_uid: 9999
          trusted_packet_sequence_id: 1
        }
        packet {
          timestamp: 100
          [com.android.internal.FrameworksBaseTracePacket.android_process_state] {
            dump_reason: DUMP_REASON_START
            record { pid: 100 process_name: "com.example.known" start_seq_id: 1 }
            record { pid: 150 process_name: "com.example.ended" start_seq_id: 5 }
          }
        }
        packet {
          timestamp: 1000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            name: "binder_died"
            [com.android.internal.FrameworksBaseTrackEvent.binder_died_event] {
              pid: 200
              process_name: "com.example.died"
              start_seq_id: 2
            }
          }
        }
        # Ends the known pid 150: later events for it have no live process.
        packet {
          timestamp: 1200
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            name: "binder_died"
            [com.android.internal.FrameworksBaseTrackEvent.binder_died_event] {
              pid: 150
            }
          }
        }
        # Same pid (200) as the first binder_died: deduplicated.
        packet {
          timestamp: 2000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            name: "process_died"
            [com.android.internal.FrameworksBaseTrackEvent.process_died_event] {
              pid: 200
              process_name: "com.example.died"
              start_seq_id: 2
              reason: APP_EXIT_REASON_CRASH
            }
          }
        }
        packet {
          timestamp: 2100
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            name: "process_died"
            [com.android.internal.FrameworksBaseTrackEvent.process_died_event] {
              pid: 250
              process_name: "com.example.process_died"
              start_seq_id: 3
              reason: APP_EXIT_REASON_CRASH
            }
          }
        }
        packet {
          timestamp: 2200
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            name: "proc_state_change"
            [com.android.internal.FrameworksBaseTrackEvent.process_state_changed_event] {
              pid: 300
              cur_proc_state: PROCESS_STATE_TOP
            }
          }
        }
        # Same pid as above: deduplicated.
        packet {
          timestamp: 2300
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            name: "proc_state_change"
            [com.android.internal.FrameworksBaseTrackEvent.process_state_changed_event] {
              pid: 300
              cur_proc_state: PROCESS_STATE_CACHED_ACTIVITY
            }
          }
        }
        # Invalid pids: ignored without a notice.
        packet {
          timestamp: 2400
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            name: "proc_state_change"
            [com.android.internal.FrameworksBaseTrackEvent.process_state_changed_event] {
              pid: 0
              cur_proc_state: PROCESS_STATE_TOP
            }
          }
        }
        packet {
          timestamp: 2450
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            name: "freezer_event"
            [com.android.internal.FrameworksBaseTrackEvent.freezer_event] {
              pid: -1
              unfreeze_reason: UFR_PING
            }
          }
        }
        packet {
          timestamp: 2500
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            name: "freezer_event"
            [com.android.internal.FrameworksBaseTrackEvent.freezer_event] {
              pid: 350
              unfreeze_reason: UFR_PING
            }
          }
        }
        # pid 150 was known but has ended.
        packet {
          timestamp: 2600
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            name: "freezer_event"
            [com.android.internal.FrameworksBaseTrackEvent.freezer_event] {
              pid: 150
              unfreeze_reason: UFR_PING
            }
          }
        }
        # pid 100 is live. pid 300 was already reported by process_state_changed
        # without a name: the first event wins, so the name and start_seq_id
        # here are not added.
        packet {
          timestamp: 3000
          [com.android.internal.FrameworksBaseTracePacket.android_process_state] {
            dump_reason: DUMP_REASON_END
            record { pid: 100 proc_state: 1002 }
            record {
              pid: 300
              process_name: "com.example.late_name"
              start_seq_id: 30
              proc_state: 1002
            }
            record {
              pid: 400
              process_name: "com.example.end_dump"
              start_seq_id: 4
              proc_state: 1002
            }
          }
        }
        # pid 200 was already reported by android_framework_track_event: dedup
        # is per importer, so android_process_state reports it again.
        packet {
          timestamp: 4000
          [com.android.internal.FrameworksBaseTracePacket.android_freezer_state] {
            record { pid: 100 unfreeze_reason: UFR_PING }
            record { pid: 200 unfreeze_reason: UFR_PING }
            record { pid: 500 unfreeze_reason: UFR_PING }
            record { pid: -1 unfreeze_reason: UFR_PING }
          }
        }
        """),
        query="""
        SELECT
          ts,
          severity,
          name,
          extract_arg(arg_set_id, 'source') AS source,
          extract_arg(arg_set_id, 'pid') AS pid,
          extract_arg(arg_set_id, 'process_name') AS process_name,
          extract_arg(arg_set_id, 'start_seq_id') AS start_seq_id
        FROM _trace_import_logs
        WHERE name = 'android_track_event_process_unknown'
        ORDER BY ts, pid;
        """,
        out=Csv("""
          "ts","severity","name","source","pid","process_name","start_seq_id"
          1000,"notice","android_track_event_process_unknown","binder_died",200,"com.example.died",2
          2100,"notice","android_track_event_process_unknown","process_died",250,"com.example.process_died",3
          2200,"notice","android_track_event_process_unknown","process_state_changed",300,"[NULL]","[NULL]"
          2500,"notice","android_track_event_process_unknown","freezer_event",350,"[NULL]","[NULL]"
          2600,"notice","android_track_event_process_unknown","freezer_event",150,"[NULL]","[NULL]"
          3000,"notice","android_track_event_process_unknown","process_dump",400,"com.example.end_dump",4
          4000,"notice","android_track_event_process_unknown","freezer_dump",200,"[NULL]","[NULL]"
          4000,"notice","android_track_event_process_unknown","freezer_dump",500,"[NULL]","[NULL]"
        """))

  def test_android_process_state_multi_machine(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 500
          process_tree {
            processes { pid: 100 ppid: 1 cmdline: "proc100" }
          }
        }
        packet {
          timestamp: 10000
          [com.android.internal.FrameworksBaseTracePacket.android_process_state] {
            record {
              pid: 100
              uid: 10001
              proc_state: 1002
              oom_score: 0
              capability_flags: 1
              process_group: PROCESS_GROUP_TOP_APP
            }
          }
        }
        packet {
          timestamp: 10000
          [com.android.internal.FrameworksBaseTracePacket.android_freezer_state] {
            record {
              pid: 100
              unfrozen_dur_ms: 500
              unfreeze_reason: UFR_ACTIVITY
            }
          }
        }
        packet {
          machine_id: 1001
          remote_clock_sync {
            synced_clocks {
              client_clocks { clocks { clock_id: 6 timestamp: 0 } }
              host_clocks { clocks { clock_id: 6 timestamp: 0 } }
            }
            synced_clocks {
              client_clocks { clocks { clock_id: 6 timestamp: 1000 } }
              host_clocks { clocks { clock_id: 6 timestamp: 1000 } }
            }
          }
        }
        packet {
          machine_id: 1001
          timestamp: 500
          process_tree {
            processes { pid: 100 ppid: 1 cmdline: "remote_proc100" }
          }
          trusted_packet_sequence_id: 1
        }
        packet {
          machine_id: 1001
          timestamp: 2000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            name: "proc_state_change"
            [com.android.internal.FrameworksBaseTrackEvent.process_state_changed_event] {
              pid: 100
              uid: 10001
              prev_proc_state: PROCESS_STATE_SERVICE
              cur_proc_state: PROCESS_STATE_CACHED_EMPTY
              reason: 3
              seq_id: 1
            }
          }
        }
        packet {
          machine_id: 1001
          timestamp: 10000
          [com.android.internal.FrameworksBaseTracePacket.android_process_state] {
            record {
              pid: 100
              uid: 10001
              proc_state: 1018
              oom_score: 900
              process_group: PROCESS_GROUP_BACKGROUND
            }
          }
        }
        packet {
          machine_id: 1001
          timestamp: 10000
          [com.android.internal.FrameworksBaseTracePacket.android_freezer_state] {
            record {
              pid: 100
              unfrozen_dur_ms: 300
              unfreeze_reason: UFR_BIND_SERVICE
            }
          }
        }
        """),
        query="""
        SELECT
          'process_state' AS tbl,
          m.raw_id,
          p.pid,
          t.is_initial,
          t.proc_state AS val,
          t.oom_score
        FROM __intrinsic_android_process_state t
        JOIN process p USING (upid)
        LEFT JOIN machine m ON p.machine_id = m.id
        UNION ALL
        SELECT
          'freezer_state' AS tbl,
          m.raw_id,
          p.pid,
          t.is_initial,
          t.unfreeze_reason AS val,
          NULL AS oom_score
        FROM __intrinsic_android_freezer_state t
        JOIN process p USING (upid)
        LEFT JOIN machine m ON p.machine_id = m.id
        ORDER BY tbl, m.raw_id, p.pid, t.is_initial DESC, val;
        """,
        out=Csv("""
        "tbl","raw_id","pid","is_initial","val","oom_score"
        "freezer_state",0,100,1,"UFR_ACTIVITY","[NULL]"
        "freezer_state",1001,100,1,"UFR_BIND_SERVICE","[NULL]"
        "process_state",0,100,1,"PROCESS_STATE_TOP",0
        "process_state",1001,100,1,"PROCESS_STATE_SERVICE",900
        "process_state",1001,100,0,"PROCESS_STATE_CACHED_EMPTY","[NULL]"
        """))

  def test_android_fgs_state(self):
    return DiffTestBlueprint(
        trace=Path('android_service_state.textproto'),
        query="""
        SELECT
          t.ts,
          t.fgs_start_ts,
          p.pid,
          t.uid,
          t.component_name,
          t.event_name,
          t.fgs_type,
          cp.pid AS caller_pid,
          t.caller_uid,
          GROUP_CONCAT(a.string_value, ',') AS decoded_types,
          t.is_initial
        FROM __intrinsic_android_fgs_state t
        LEFT JOIN process p USING (upid)
        LEFT JOIN process cp ON cp.upid = t.caller_upid
        LEFT JOIN args a USING (arg_set_id)
        GROUP BY t.id
        ORDER BY t.uid, t.component_name, t.is_initial DESC, t.ts;
        """,
        out=Csv("""
          "ts","fgs_start_ts","pid","uid","component_name","event_name","fgs_type","caller_pid","caller_uid","decoded_types","is_initial"
          "[NULL]","[NULL]",100,0,"com.example/.FgsRootZero","[NULL]",0,"[NULL]","[NULL]","[NULL]",1
          2200,"[NULL]",100,0,"com.example/.FgsRootZero","fgs_type_change",1,"[NULL]","[NULL]","FOREGROUND_SERVICE_TYPE_DATA_SYNC",0
          2000,"[NULL]",100,10001,"com.example/.FgsNormal","fgs_start",1,300,10003,"FOREGROUND_SERVICE_TYPE_DATA_SYNC",0
          3000,2000,100,10001,"com.example/.FgsNormal","fgs_type_change",9,"[NULL]","[NULL]","FOREGROUND_SERVICE_TYPE_DATA_SYNC,FOREGROUND_SERVICE_TYPE_LOCATION",0
          5000,2000,100,10001,"com.example/.FgsNormal","fgs_stop",9,"[NULL]","[NULL]","FOREGROUND_SERVICE_TYPE_DATA_SYNC,FOREGROUND_SERVICE_TYPE_LOCATION",0
          "[NULL]",1200,100,10001,"com.example/.FgsPreExistingStop","[NULL]",128,"[NULL]","[NULL]","FOREGROUND_SERVICE_TYPE_MICROPHONE",1
          3500,1200,100,10001,"com.example/.FgsPreExistingStop","fgs_stop",128,"[NULL]","[NULL]","FOREGROUND_SERVICE_TYPE_MICROPHONE",0
          "[NULL]",500,200,10002,"com.example/.FgsPreExistingTypeChange","[NULL]",2,"[NULL]","[NULL]","FOREGROUND_SERVICE_TYPE_MEDIA_PLAYBACK",1
          2500,500,200,10002,"com.example/.FgsPreExistingTypeChange","fgs_type_change",64,"[NULL]","[NULL]","FOREGROUND_SERVICE_TYPE_CAMERA",0
          "[NULL]",400,600,10006,"com.example/.FgsSnapshotOnly","[NULL]",8,"[NULL]","[NULL]","FOREGROUND_SERVICE_TYPE_LOCATION",1
          2000,"[NULL]",800,10008,"com.example/.FgsDyingHost","fgs_start",1,"[NULL]","[NULL]","FOREGROUND_SERVICE_TYPE_DATA_SYNC",0
        """))

  def test_android_service_connection_state(self):
    return DiffTestBlueprint(
        trace=Path('android_service_state.textproto'),
        query="""
        SELECT
          t.ts,
          t.bind_start_ts,
          t.bind_id,
          hp.pid AS host_pid,
          t.host_uid,
          t.component_name,
          cp.pid AS client_pid,
          t.client_uid,
          t.event_name,
          t.bind_flags_32,
          t.bind_flags_32_to_64,
          t.service_dead,
          GROUP_CONCAT(a.string_value, ',') AS decoded_flags,
          t.is_initial
        FROM __intrinsic_android_service_connection_state t
        LEFT JOIN process hp ON hp.upid = t.host_upid
        LEFT JOIN process cp ON cp.upid = t.client_upid
        LEFT JOIN args a USING (arg_set_id)
        GROUP BY t.id
        ORDER BY t.bind_id, t.is_initial DESC, t.ts;
        """,
        out=Csv("""
          "ts","bind_start_ts","bind_id","host_pid","host_uid","component_name","client_pid","client_uid","event_name","bind_flags_32","bind_flags_32_to_64","service_dead","decoded_flags","is_initial"
          2000,"[NULL]",1,100,10001,"com.example/.BoundSvc",300,10003,"service_binding",1,0,0,"SERVICE_BIND_FLAG_AUTO_CREATE",0
          2500,"[NULL]",1,100,10001,"com.example/.BoundSvc",300,10003,"service_connection_added","[NULL]","[NULL]",0,"[NULL]",0
          3000,"[NULL]",1,100,10001,"com.example/.BoundSvc",300,10003,"service_connection_flags_changed",65,4,"[NULL]","SERVICE_BIND_FLAG_AUTO_CREATE,SERVICE_BIND_FLAG_IMPORTANT,SERVICE_BIND_FLAG_LONG_ALLOW_FREEZE",0
          4000,"[NULL]",1,100,10001,"com.example/.BoundSvc",300,10003,"service_connection_host_died","[NULL]","[NULL]",1,"[NULL]",0
          4500,"[NULL]",1,500,10001,"com.example/.BoundSvc",300,10003,"service_connection_added","[NULL]","[NULL]",0,"[NULL]",0
          6000,2000,1,500,10001,"com.example/.BoundSvc",300,10003,"service_connection_removed","[NULL]","[NULL]","[NULL]","[NULL]",0
          2100,"[NULL]",2,"[NULL]",10002,"com.example/.ColdDieSvc",300,10003,"service_binding",1,0,0,"SERVICE_BIND_FLAG_AUTO_CREATE",0
          3100,"[NULL]",2,"[NULL]",10002,"com.example/.ColdDieSvc",300,10003,"service_connection_host_died","[NULL]","[NULL]",1,"[NULL]",0
          4100,"[NULL]",2,500,10002,"com.example/.ColdDieSvc",300,10003,"service_connection_added","[NULL]","[NULL]",0,"[NULL]",0
          "[NULL]",700,3,200,10002,"com.example/.PreExistingBoundSvc",300,10003,"[NULL]",1,0,0,"SERVICE_BIND_FLAG_AUTO_CREATE",1
          3200,"[NULL]",3,200,10002,"com.example/.PreExistingBoundSvc",300,10003,"service_connection_flags_changed",33,0,"[NULL]","SERVICE_BIND_FLAG_AUTO_CREATE,SERVICE_BIND_FLAG_WAIVE_PRIORITY",0
          "[NULL]","[NULL]",4,200,10002,"com.example/.RemovedPreExistingSvc",300,10003,"[NULL]","[NULL]","[NULL]",0,"[NULL]",1
          2800,"[NULL]",4,200,10002,"com.example/.RemovedPreExistingSvc",300,10003,"service_connection_dead","[NULL]","[NULL]",1,"[NULL]",0
          3800,"[NULL]",4,200,10002,"com.example/.RemovedPreExistingSvc",300,10003,"service_connection_removed","[NULL]","[NULL]","[NULL]","[NULL]",0
          "[NULL]",600,5,600,10006,"com.example/.FgsSnapshotOnly",300,10003,"[NULL]",1,0,1,"SERVICE_BIND_FLAG_AUTO_CREATE",1
          "[NULL]",800,6,100,10001,"com.example/.PreExistingHostDiedSvc",300,10003,"[NULL]",1,0,0,"SERVICE_BIND_FLAG_AUTO_CREATE",1
          3400,"[NULL]",6,100,10001,"com.example/.PreExistingHostDiedSvc",300,10003,"service_connection_host_died","[NULL]","[NULL]",1,"[NULL]",0
          2300,"[NULL]",7,600,10006,"com.example/.ColdSnapBackfill",300,10003,"service_binding",1,0,0,"SERVICE_BIND_FLAG_AUTO_CREATE",0
          2400,"[NULL]",8,"[NULL]",10001,"com.example/.UnknownPidNoBackfill",300,10003,"service_binding",1,0,0,"SERVICE_BIND_FLAG_AUTO_CREATE",0
          2600,"[NULL]",8,100,10001,"com.example/.UnknownPidNoBackfill",300,10003,"service_connection_added","[NULL]","[NULL]",0,"[NULL]",0
          2000,"[NULL]",9,200,10002,"com.example/.ClientDeathSvc",801,10009,"service_binding",1,0,0,"SERVICE_BIND_FLAG_AUTO_CREATE",0
        """))

  def test_android_service_group_state(self):
    return DiffTestBlueprint(
        trace=Path('android_service_state.textproto'),
        query="""
        SELECT
          t.ts,
          p.pid,
          t.uid,
          t.component_name,
          t.event_name,
          t.connection_group,
          t.connection_importance,
          cp.pid AS caller_pid,
          t.caller_uid,
          t.is_initial
        FROM __intrinsic_android_service_group_state t
        LEFT JOIN process p USING (upid)
        LEFT JOIN process cp ON cp.upid = t.caller_upid
        ORDER BY t.uid, t.component_name, t.is_initial DESC, t.ts;
        """,
        out=Csv("""
          "ts","pid","uid","component_name","event_name","connection_group","connection_importance","caller_pid","caller_uid","is_initial"
          "[NULL]",400,10004,"com.example/.IsolatedSvc","[NULL]",1,10,"[NULL]","[NULL]",1
          2200,400,10004,"com.example/.IsolatedSvc","service_group_changed",2,20,300,10003,0
          5000,400,10004,"com.example/.IsolatedSvc","service_destroy","[NULL]","[NULL]","[NULL]","[NULL]",0
          "[NULL]",700,10007,"com.example/.IsolatedSvc2","[NULL]",3,30,"[NULL]","[NULL]",1
          "[NULL]",800,10008,"com.example/.IsolatedDyingHost","[NULL]",0,0,"[NULL]","[NULL]",1
          2000,800,10008,"com.example/.IsolatedDyingHost","service_group_changed",4,40,"[NULL]","[NULL]",0
        """))

  def test_android_service_state_stats_and_invalid_start_ts(self):
    return DiffTestBlueprint(
        trace=Path('android_service_state.textproto'),
        query="""
        SELECT name, value
        FROM stats
        WHERE name IN (
          'android_service_state_snapshot_omitted_connections',
          'android_process_state_invalid_start_ts'
        )
        UNION ALL
        SELECT
          extract_arg(arg_set_id, 'source') || ':' || extract_arg(arg_set_id, 'field') || ':' || extract_arg(arg_set_id, 'reason'),
          ts
        FROM _trace_import_logs
        WHERE name = 'android_process_state_invalid_start_ts'
        ORDER BY 1, 2;
        """,
        out=Csv("""
          "name","value"
          "android_process_state_invalid_start_ts",2
          "android_service_state_snapshot_omitted_connections",10
          "fgs_type_change:fgs_start_ns:negative",2200
          "service_connection_removed:bind_start_ns:after_event",3800
        """))
