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
from python.generators.diff_tests.testing import Csv, Json, TextProto, BinaryProto, Zip
from python.generators.diff_tests.testing import DiffTestBlueprint
from python.generators.diff_tests.testing import TestSuite
from python.generators.diff_tests.testing import PrintProfileProto


class AndroidStdlib(TestSuite):

  def test_android_battery_stats_event_slices(self):
    # The following has three events
    # * top (123, mail) from 1000 to 9000 explicit
    # * job (456, mail_job) starting at 3000 (end is inferred as trace end)
    # * job (789, video_job) ending at 4000 (start is inferred as trace start)
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          ftrace_events {
            cpu: 1
            event {
              timestamp: 1000
              pid: 1
              print {
                buf: "N|1000|battery_stats.top|+top=123:\"mail\"\n"
              }
            }
            event {
              timestamp: 3000
              pid: 1
              print {
                buf: "N|1000|battery_stats.job|+job=456:\"mail_job\"\n"
              }
            }
            event {
              timestamp: 4000
              pid: 1
              print {
                buf: "N|1000|battery_stats.job|-job=789:\"video_job\"\n"
              }
            }
            event {
              timestamp: 9000
              pid: 1
              print {
                buf: "N|1000|battery_stats.top|-top=123:\"mail\"\n"
              }
            }
          }
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.battery_stats;
        SELECT * FROM android_battery_stats_event_slices
        ORDER BY str_value;
        """,
        out=Path('android_battery_stats_event_slices.out'))

  def test_android_battery_stats_counters(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          ftrace_events {
            cpu: 1
            event {
              timestamp: 1000
              pid: 1
              print {
                buf: "C|1000|battery_stats.data_conn|13\n"
              }
            }
            event {
              timestamp: 4000
              pid: 1
              print {
                buf: "C|1000|battery_stats.data_conn|20\n"
              }
            }
            event {
              timestamp: 1000
              pid: 1
              print {
                buf: "C|1000|battery_stats.audio|1\n"
              }
            }
          }
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.battery_stats;
        SELECT * FROM android_battery_stats_state
        ORDER BY ts, track_name;
        """,
        out=Csv("""
        "ts","dur","safe_dur","machine_id","track_name","value","value_name"
        1000,-1,3000,0,"battery_stats.audio",1,"active"
        1000,3000,3000,0,"battery_stats.data_conn",13,"4G (LTE)"
        4000,-1,0,0,"battery_stats.data_conn",20,"5G (NR)"
        """))

  def test_android_battery_stats_is_partitioned_by_machine(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          ftrace_events {
            cpu: 0
            event { timestamp: 1000 pid: 1 print { buf: "C|1|battery_stats.audio|1\n" } }
            event { timestamp: 2000 pid: 1 print { buf: "N|1|battery_stats.top|+top=42:\"same.app\"\n" } }
            event { timestamp: 3000 pid: 1 print { buf: "C|1|battery_stats.audio|0\n" } }
            event { timestamp: 6000 pid: 1 print { buf: "N|1|battery_stats.top|-top=42:\"same.app\"\n" } }
          }
        }
        packet {
          machine_id: 1001
          remote_clock_sync {
            synced_clocks {
              client_clocks { clocks { clock_id: 6 timestamp: 0 } }
              host_clocks { clocks { clock_id: 6 timestamp: 0 } }
            }
          }
        }
        packet {
          machine_id: 1001
          ftrace_events {
            cpu: 0
            event { timestamp: 1000 pid: 1 print { buf: "C|1|battery_stats.audio|1\n" } }
            event { timestamp: 2000 pid: 1 print { buf: "N|1|battery_stats.top|+top=42:\"same.app\"\n" } }
            event { timestamp: 5000 pid: 1 print { buf: "C|1|battery_stats.audio|0\n" } }
            event { timestamp: 8000 pid: 1 print { buf: "N|1|battery_stats.top|-top=42:\"same.app\"\n" } }
          }
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.battery_stats;

        SELECT
          'state' AS kind,
          m.raw_id AS raw_machine_id,
          s.ts,
          s.dur
        FROM android_battery_stats_state s
        JOIN machine m ON m.id = s.machine_id
        WHERE s.track_name = 'battery_stats.audio' AND s.value = 1
        UNION ALL
        SELECT
          'event',
          m.raw_id,
          e.ts,
          e.dur
        FROM android_battery_stats_event_slices e
        JOIN machine m ON m.id = e.machine_id
        WHERE e.track_name = 'battery_stats.top'
        ORDER BY kind, raw_machine_id;
        """,
        out=Csv("""
        "kind","raw_machine_id","ts","dur"
        "event",0,2000,4000
        "event",1001,2000,6000
        "state",0,1000,2000
        "state",1001,1000,4000
        """))

  def test_android_device_states_are_partitioned_by_machine(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          ftrace_events {
            cpu: 0
            event { timestamp: 1000 pid: 1 print { buf: "C|1|ScreenState|2\n" } }
            event { timestamp: 1000 pid: 1 print { buf: "C|1|BatteryStatus|2\n" } }
            event { timestamp: 1000 pid: 1 print { buf: "C|1|DozeLightState|0\n" } }
            event { timestamp: 1000 pid: 1 print { buf: "C|1|DozeDeepState|0\n" } }
            event { timestamp: 3000 pid: 1 print { buf: "C|1|ScreenState|1\n" } }
            event { timestamp: 3000 pid: 1 print { buf: "C|1|BatteryStatus|3\n" } }
            event { timestamp: 3000 pid: 1 print { buf: "C|1|DozeLightState|4\n" } }
            event { timestamp: 3000 pid: 1 print { buf: "C|1|DozeDeepState|5\n" } }
          }
        }
        packet {
          machine_id: 1001
          remote_clock_sync {
            synced_clocks {
              client_clocks { clocks { clock_id: 6 timestamp: 0 } }
              host_clocks { clocks { clock_id: 6 timestamp: 0 } }
            }
          }
        }
        packet {
          machine_id: 1001
          ftrace_events {
            cpu: 0
            event { timestamp: 1000 pid: 1 print { buf: "C|1|ScreenState|2\n" } }
            event { timestamp: 1000 pid: 1 print { buf: "C|1|BatteryStatus|2\n" } }
            event { timestamp: 1000 pid: 1 print { buf: "C|1|DozeLightState|0\n" } }
            event { timestamp: 1000 pid: 1 print { buf: "C|1|DozeDeepState|0\n" } }
            event { timestamp: 5000 pid: 1 print { buf: "C|1|ScreenState|1\n" } }
            event { timestamp: 5000 pid: 1 print { buf: "C|1|BatteryStatus|3\n" } }
            event { timestamp: 5000 pid: 1 print { buf: "C|1|DozeLightState|4\n" } }
            event { timestamp: 5000 pid: 1 print { buf: "C|1|DozeDeepState|5\n" } }
          }
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.screen_state;
        INCLUDE PERFETTO MODULE android.battery.charging_states;
        INCLUDE PERFETTO MODULE android.battery.doze;

        SELECT 'screen' AS kind, m.raw_id AS raw_machine_id, s.ts, s.dur
        FROM android_screen_state s
        JOIN machine m ON m.id = s.machine_id
        WHERE s.screen_state = 'Screen on'
        UNION ALL
        SELECT 'charging', m.raw_id, s.ts, s.dur
        FROM android_charging_states s
        JOIN machine m ON m.id = s.machine_id
        WHERE s.charging_state = 'Charging'
        UNION ALL
        SELECT 'light_idle', m.raw_id, s.ts, s.dur
        FROM android_light_idle_state s
        JOIN machine m ON m.id = s.machine_id
        WHERE s.light_idle_state = 'active'
        UNION ALL
        SELECT 'deep_idle', m.raw_id, s.ts, s.dur
        FROM android_deep_idle_state s
        JOIN machine m ON m.id = s.machine_id
        WHERE s.deep_idle_state = 'active'
        ORDER BY kind, raw_machine_id;
        """,
        out=Csv("""
        "kind","raw_machine_id","ts","dur"
        "charging",0,1000,2000
        "charging",1001,1000,4000
        "deep_idle",0,1000,2000
        "deep_idle",1001,1000,4000
        "light_idle",0,1000,2000
        "light_idle",1001,1000,4000
        "screen",0,1000,2000
        "screen",1001,1000,4000
        """))

  def test_anrs(self):
    return DiffTestBlueprint(
        trace=Path('../../metrics/android/android_anr_metric.py'),
        query="""
        INCLUDE PERFETTO MODULE android.anrs;
        SELECT process_name, pid, upid, error_id, ts, subject, anr_type, intent, component, anr_dur_ms, default_anr_dur_ms
        FROM android_anrs;
      """,
        out=Csv("""
        "process_name","pid","upid","error_id","ts","subject","anr_type","intent","component","anr_dur_ms","default_anr_dur_ms"
        "com.google.android.app1",11167,"[NULL]","da24554c-452a-4ae1-b74a-fb898f6e0982",1000,"Test ANR subject 1","UNKNOWN_ANR_TYPE","[NULL]","[NULL]","[NULL]","[NULL]"
        "com.google.android.app2","[NULL]","[NULL]","8612fece-c2f1-4aeb-9d45-8e6d9d0201cf",2000,"Test ANR subject 2","UNKNOWN_ANR_TYPE","[NULL]","[NULL]","[NULL]","[NULL]"
        "com.google.android.app3","[NULL]","[NULL]","c25916a0-a8f0-41f3-87df-319e06471a0f",3000,"[NULL]","[NULL]","[NULL]","[NULL]","[NULL]","[NULL]"
        "com.disney.disneyplus",23215,"[NULL]","1eb3813d-45d3-4a9a-ab80-0ebeb88ea25a",4000,"Broadcast of Intent { act=android.os.action.DEVICE_IDLE_MODE_CHANGED flg=0x50000010 cmp=com.disney.disneyplus/Di.a }","BROADCAST_OF_INTENT","android.os.action.DEVICE_IDLE_MODE_CHANGED","com.disney.disneyplus/Di.a","[NULL]",10000
        "com.disney.disneyplus",27195,"[NULL]","50756b89-eadc-40c9-aef2-8886adb7d936",5000,"Broadcast of Intent { act=android.intent.action.DATE_CHANGED flg=0x20200010 cmp=com.disney.disneyplus/Di.a }","BROADCAST_OF_INTENT","android.intent.action.DATE_CHANGED","com.disney.disneyplus/Di.a","[NULL]",60000
        "com.android.chrome",17874,"[NULL]","60b9d4b6-6487-4800-bd12-3f9d547482e3",6000,"Input dispatching timed out (88f6a9 com.android.chrome/org.chromium.chrome.browser.customtabs.CustomTabActivity is not responding. Waited 5000ms for FocusEvent(hasFocus=false)).","INPUT_DISPATCHING_TIMEOUT","[NULL]","com.android.chrome/org.chromium.chrome.browser.customtabs.CustomTabActivity","[NULL]",5000
        "com.microsoft.teams",10645,"[NULL]","2d1dff06-54a3-450b-8123-0d21e67715c4",7000,"Input dispatching timed out (Application does not have a focused window).","INPUT_DISPATCHING_TIMEOUT_NO_FOCUSED_WINDOW","[NULL]","[NULL]","[NULL]",5000
        "com.google.android.apps.internal.betterbug",26587,"[NULL]","1c733cef-dee3-42a1-bff5-6ac2bb3167ae",8000,"Context.startForegroundService() did not then call Service.startForeground(): ServiceRecord{76a32df u10 com.google.android.apps.internal.betterbug/.ramdumpuploader.RamdumpUploadService c:com.google.android.apps.internal.betterbug}","START_FOREGROUND_SERVICE","[NULL]","com.google.android.apps.internal.betterbug/.ramdumpuploader.RamdumpUploadService","[NULL]",30000
        "com.android.systemui",2342,"[NULL]","f2eb9ced-2327-402c-bf7c-dc498fafa5cd",9000,"executing service com.android.systemui/.doze.DozeService, waited 156441ms","EXECUTING_SERVICE","[NULL]","com.android.systemui/.doze.DozeService","[NULL]",20000
        "com.android.settings",15028,"[NULL]","9361cad8-c888-4f03-bff9-9ed8c69d583b",11000,"ContentProvider not responding","CONTENT_PROVIDER_NOT_RESPONDING","[NULL]","[NULL]","[NULL]","[NULL]"
        "com.google.android.youtube.tv",16563,"[NULL]","600c4866-02c0-4d46-a69c-21d9ac377ad0",12000,"App requested: Buffer processing hung up due to stuck fence. Indicates GPU hang","GPU_HANG","[NULL]","[NULL]","[NULL]","[NULL]"
        "com.android.chrome",18090,"[NULL]","fd96eb0a-ccba-474b-8044-b7cd27e812c2",13000,"No response to onStartJob","JOB_SERVICE_START","[NULL]","[NULL]","[NULL]",8000
        "com.android.chrome",13534,"[NULL]","4e1f9f12-d9bf-4d6b-9e2b-1dfeaf774859",14000,"No response to onStopJob","JOB_SERVICE_STOP","[NULL]","[NULL]","[NULL]",8000
        "com.android.vending",18264,"[NULL]","8a83c04e-fd35-4945-9fcc-7736f4242cae",15000,"Timed out while trying to bind","JOB_SERVICE_BIND","[NULL]","[NULL]","[NULL]",8000
        "com.android.phone",3538,"[NULL]","df199866-4a6a-4388-b79f-2c76b6d5bb00",16000,"Process ProcessRecord{1a270e8 3538:com.android.phone/1001} failed to complete startup","BIND_APPLICATION","[NULL]","[NULL]","[NULL]",15000
        "com.google.netops.pager",28509,"[NULL]","62abad99-bd09-44ef-bbbb-40db5c4d5539",17000,"A foreground service of FOREGROUND_SERVICE_TYPE_SHORT_SERVICE did not stop within a timeout: ComponentInfo{com.google.netops.pager/com.google.netops.pager.NotifierService}","FOREGROUND_SHORT_SERVICE_TIMEOUT","[NULL]","com.google.netops.pager/com.google.netops.pager.NotifierService","[NULL]",180000
        "com.whatsapp",11456,"[NULL]","975b36a1-8b4a-4d69-875e-2c33e140bd1c",18000,"A foreground service of type dataSync did not stop within a timeout: ComponentInfo{com.whatsapp/com.whatsapp.service.GcmFGService}","FOREGROUND_SERVICE_TIMEOUT","[NULL]","com.whatsapp/com.whatsapp.service.GcmFGService","[NULL]",30000
        "com.android.chrome",22768,"[NULL]","05122f25-2f5b-4650-aeeb-cf59a9d6295a",19000,"required notification not provided","JOB_SERVICE_NOTIFICATION_NOT_PROVIDED","[NULL]","[NULL]","[NULL]",8000
        "system_server",1234,2,"e701066e-985b-476b-8467-21a2548f134b",20000,"Blocked in handler on foreground thread (android.fg) for 2s","SYSTEM_SERVER_WATCHDOG_TIMEOUT","[NULL]","[NULL]",2000,"[NULL]"
      """))

  def test_anr_with_timer(self):
    return DiffTestBlueprint(
        trace=DataPath('android_anr.pftrace.gz'),
        query="""
        INCLUDE PERFETTO MODULE android.anrs;
        SELECT process_name, pid, upid, error_id, ts, subject, timer_delay, anr_type, anr_dur_ms, default_anr_dur_ms
        FROM android_anrs;
      """,
        out=Csv("""
        "process_name","pid","upid","error_id","ts","subject","timer_delay","anr_type","anr_dur_ms","default_anr_dur_ms"
        "com.google.android.videos",4464,1767,"d55b1536-9c53-422a-af00-33daaf992b0d",184660962756627,"Process ProcessRecord{c098c64 4464:com.google.android.videos/u0a224} failed to complete startup","[NULL]","BIND_APPLICATION","[NULL]",15000
        "com.google.android.gms.persistent",30647,116,"45210ec5-1525-49c3-816c-75afb1973d0b",184707199069963,"Broadcast of Intent { act=com.google.android.gms.tron.ALARM flg=0x10 xflg=0x4 pkg=com.google.android.gms cmp=com.google.android.gms/.tron.AlarmReceiver (has extras) }",22247029,"BROADCAST_OF_INTENT",60006,60000
      """))

  def test_binder_sync_binder_metrics(self):
    return DiffTestBlueprint(
        trace=DataPath('android_binder_metric_trace.atr'),
        query="""
        INCLUDE PERFETTO MODULE android.binder;
        SELECT
          aidl_name,
          binder_txn_id,
          client_process,
          client_thread,
          client_upid,
          client_utid,
          client_tid,
          is_main_thread,
          client_ts,
          client_dur,
          client_oom_score,
          binder_reply_id,
          server_process,
          server_thread,
          server_upid,
          server_utid,
          server_tid,
          server_ts,
          server_dur,
          server_oom_score
        FROM android_binder_txns
        WHERE binder_txn_id = 34382
        ORDER BY client_ts
        LIMIT 1;
      """,
        out=Csv("""
        "aidl_name","binder_txn_id","client_process","client_thread","client_upid","client_utid","client_tid","is_main_thread","client_ts","client_dur","client_oom_score","binder_reply_id","server_process","server_thread","server_upid","server_utid","server_tid","server_ts","server_dur","server_oom_score"
        "AIDL::java::ISensorPrivacyManager::isSensorPrivacyEnabled::server",34382,"/system/bin/audioserver","audioserver",281,281,492,1,25505818197,3125407,-1000,34383,"system_server","binder:641_4",311,539,1596,25505891588,3000749,-900
      """))

  def test_binder_sync_binder_thread_state(self):
    return DiffTestBlueprint(
        trace=DataPath('android_binder_metric_trace.atr'),
        query="""
      INCLUDE PERFETTO MODULE android.binder;
      SELECT
        binder_txn_id,
        client_ts,
        client_tid,
        binder_reply_id,
        server_ts,
        server_tid,
        thread_state_type,
        thread_state,
        thread_state_dur,
        thread_state_count
      FROM android_sync_binder_thread_state_by_txn
      WHERE binder_txn_id = 34382
      ORDER BY thread_state_dur;
      """,
        out=Csv("""
      "binder_txn_id","client_ts","client_tid","binder_reply_id","server_ts","server_tid","thread_state_type","thread_state","thread_state_dur","thread_state_count"
      34382,25505818197,492,34383,25505891588,1596,"binder_reply","R+",10030,1
      34382,25505818197,492,34383,25505891588,1596,"binder_txn","Running",26597,2
      34382,25505818197,492,34383,25505891588,1596,"binder_txn","R",38947,1
      34382,25505818197,492,34383,25505891588,1596,"binder_reply","Running",533663,3
      34382,25505818197,492,34383,25505891588,1596,"binder_reply","D",864664,1
      34382,25505818197,492,34383,25505891588,1596,"binder_reply","R",1592392,1
      34382,25505818197,492,34383,25505891588,1596,"binder_txn","S",3059863,1
      """))

  def test_binder_sync_binder_blocked_function(self):
    return DiffTestBlueprint(
        trace=DataPath('android_binder_metric_trace.atr'),
        query="""
      INCLUDE PERFETTO MODULE android.binder;
      SELECT
        binder_txn_id,
        client_ts,
        client_tid,
        binder_reply_id,
        server_ts,
        server_tid,
        thread_state_type,
        blocked_function,
        blocked_function_dur,
        blocked_function_count
      FROM android_sync_binder_blocked_functions_by_txn
      WHERE binder_txn_id = 34382
      ORDER BY blocked_function_dur;
      """,
        out=Csv("""
      "binder_txn_id","client_ts","client_tid","binder_reply_id","server_ts","server_tid","thread_state_type","blocked_function","blocked_function_dur","blocked_function_count"
      34382,25505818197,492,34383,25505891588,1596,"binder_reply","filemap_fault",864664,1
      """))

  def test_android_slices_standardization_for_aggregation(self):
    return DiffTestBlueprint(
        trace=Path('android_slice_standardization.py'),
        query="""
        INCLUDE PERFETTO MODULE android.slices;
        SELECT ANDROID_STANDARDIZE_SLICE_NAME(slice.name) name
        FROM slice
        """,
        out=Csv("""
        "name"
        "Lock contention on thread list lock <...>"
        "Lock contention on thread suspend count lock <...>"
        "Lock contention on a monitor lock <...>"
        "monitor contention with <...>"
        "SuspendThreadByThreadId <...>"
        "LoadApkAssetsFd <...>"
        "relayoutWindow <...>"
        "CoroutineContinuation"
        "Choreographer#doFrame"
        "DrawFrames"
        "APK load"
        "OpenDexFilesFromOat"
        "Open oat file"
        "CoroutineContinuation"
        "Garbage Collector"
        "Handler: android.view.View"
        "Handler: android.os.AsyncTask"
        "Handler: com.android.systemui.broadcast.ActionReceiver"
        "Handler: com.android.keyguard.KeyguardUpdateMonitor"
        "Handler: com.android.systemui.qs.TileServiceManager"
        "FrameBuffer-<num>#invokeListeners-non-direct"
        "Transaction (ptz-fgd-1-LOCAL_MEDIA_REMOVE_DELETED_ITEMS_SYNC, <...>)"
        "InputConsumer processing on ClientState<...>"
        "InputConsumer processing on [Gesture Monitor] swipe-up (0x<num>)"
        "+job=<num>:"com.google.android.apps.internal.betterbug""
        "Looper.dispatch: android.app.ActivityThread$H(runnable@<num>(android.app.ActivityThread@<num>,<num>))"
        "Not changed at ALL 0"
        "Three digits to replace <num> <num>"
        "kworker/<num>"
        "<num>"
        "<num> SurfaceView[com.google.android.apps.maps/com.google.android.maps.MapsActivity]#1(BLAST Consumer)1"
        "1 2 3 4"
        "0x<num>"
        "ImageDecoder#decodeDrawable"
        "+state=<num>:"sensor:0x<num>""
        "[<num>]< SET_SIGNAL_STRENGTH_REPORTING_CRITERIA"
        "sendMessage(inputChannel=<num> PopupWindow:<num>, seq=0x<num>, type=FOCUS)"
        "Over the RR duration: timestamp:<num>,signalTime:<num>,VSyncPeriod:<num>,desiredVsyncPeriod:<num>,transientDuration:1"
        """))

  def test_monitor_contention_extraction(self):
    return DiffTestBlueprint(
        trace=DataPath('android_monitor_contention_trace.atr'),
        query="""
          INCLUDE PERFETTO MODULE android.monitor_contention;
          SELECT
            blocking_method,
            blocked_method,
            short_blocking_method,
            short_blocked_method
          FROM android_monitor_contention
          WHERE binder_reply_id IS NOT NULL
          ORDER BY dur DESC
          LIMIT 1;
        """,
        out=Csv("""
          "blocking_method","blocked_method","short_blocking_method","short_blocked_method"
          "boolean com.android.server.am.ActivityManagerService.forceStopPackageLocked(java.lang.String, int, boolean, boolean, boolean, boolean, boolean, int, java.lang.String)","boolean com.android.server.am.ActivityManagerService.isUidActive(int, java.lang.String)","com.android.server.am.ActivityManagerService.forceStopPackageLocked","com.android.server.am.ActivityManagerService.isUidActive"
        """))

  def test_monitor_contention_lock_name(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
          packet {
            process_tree {
              processes { pid: 1000 ppid: 1 cmdline: "system_server" }
              threads { tid: 1000 tgid: 1000 name: "holder" }
              threads { tid: 1001 tgid: 1000 name: "t_adjacent" }
              threads { tid: 1002 tgid: 1000 name: "t_child" }
              threads { tid: 1003 tgid: 1000 name: "t_uninstrumented" }
              threads { tid: 1004 tgid: 1000 name: "t_acquire_only" }
              threads { tid: 1005 tgid: 1000 name: "t_mismatch" }
            }
          }
          packet {
            ftrace_events {
              cpu: 0
              # Scenario A: immediate adjacency (ams_lock_acquire -> contention -> ams_lock_held).
              event { timestamp: 1000 pid: 1001 print { buf: "B|1000|ams_lock_acquire\n" } }
              event { timestamp: 1100 pid: 1001 print { buf: "B|1000|monitor contention with owner holder (1000) at void Foo.hold()(Foo.java:10) waiters=0 blocking from void Foo.wait()(Foo.java:20)\n" } }
              event { timestamp: 1400 pid: 1001 print { buf: "E|1000\n" } }
              event { timestamp: 1500 pid: 1001 print { buf: "E|1000\n" } }
              event { timestamp: 1500 pid: 1001 print { buf: "B|1000|ams_lock_held\n" } }
              event { timestamp: 2000 pid: 1001 print { buf: "E|1000\n" } }
              # Scenario B: child 'Lock contention' slice before wms_lock_held.
              event { timestamp: 1000 pid: 1002 print { buf: "B|1000|wms_lock_acquire\n" } }
              event { timestamp: 1100 pid: 1002 print { buf: "B|1000|monitor contention with owner holder (1000) at void Foo.hold()(Foo.java:10) waiters=0 blocking from void Foo.wait()(Foo.java:20)\n" } }
              event { timestamp: 1150 pid: 1002 print { buf: "B|1000|Lock contention on a monitor lock\n" } }
              event { timestamp: 1350 pid: 1002 print { buf: "E|1000\n" } }
              event { timestamp: 1400 pid: 1002 print { buf: "E|1000\n" } }
              event { timestamp: 1500 pid: 1002 print { buf: "E|1000\n" } }
              event { timestamp: 1500 pid: 1002 print { buf: "B|1000|wms_lock_held\n" } }
              event { timestamp: 2000 pid: 1002 print { buf: "E|1000\n" } }
              # Uninstrumented track (no lock slices).
              event { timestamp: 1000 pid: 1003 print { buf: "B|1000|other_work\n" } }
              event { timestamp: 1050 pid: 1003 print { buf: "E|1000\n" } }
              event { timestamp: 1100 pid: 1003 print { buf: "B|1000|monitor contention with owner holder (1000) at void Foo.hold()(Foo.java:10) waiters=0 blocking from void Foo.wait()(Foo.java:20)\n" } }
              event { timestamp: 1400 pid: 1003 print { buf: "E|1000\n" } }
              # Partially instrumented track (_lock_acquire without _lock_held).
              event { timestamp: 1000 pid: 1004 print { buf: "B|1000|pms_lock_acquire\n" } }
              event { timestamp: 1100 pid: 1004 print { buf: "B|1000|monitor contention with owner holder (1000) at void Foo.hold()(Foo.java:10) waiters=0 blocking from void Foo.wait()(Foo.java:20)\n" } }
              event { timestamp: 1400 pid: 1004 print { buf: "E|1000\n" } }
              event { timestamp: 1500 pid: 1004 print { buf: "E|1000\n" } }
              # Mismatched acquire/held lock names.
              event { timestamp: 1000 pid: 1005 print { buf: "B|1000|ams_lock_acquire\n" } }
              event { timestamp: 1100 pid: 1005 print { buf: "B|1000|monitor contention with owner holder (1000) at void Foo.hold()(Foo.java:10) waiters=0 blocking from void Foo.wait()(Foo.java:20)\n" } }
              event { timestamp: 1400 pid: 1005 print { buf: "E|1000\n" } }
              event { timestamp: 1500 pid: 1005 print { buf: "E|1000\n" } }
              event { timestamp: 1500 pid: 1005 print { buf: "B|1000|wms_lock_held\n" } }
              event { timestamp: 2000 pid: 1005 print { buf: "E|1000\n" } }
            }
          }
        """),
        query="""
          INCLUDE PERFETTO MODULE android.monitor_contention;
          SELECT blocked_thread_name, lock_name
          FROM android_monitor_contention
          ORDER BY blocked_thread_name;
        """,
        out=Csv("""
          "blocked_thread_name","lock_name"
          "t_acquire_only","[NULL]"
          "t_adjacent","ams"
          "t_child","wms"
          "t_mismatch","[NULL]"
          "t_uninstrumented","[NULL]"
        """))

  def test_monitor_contention_chain_blocked_functions(self):
    return DiffTestBlueprint(
        trace=DataPath('android_monitor_contention_trace.atr'),
        query="""
          INCLUDE PERFETTO MODULE android.monitor_contention;
          SELECT
            *
          FROM android_monitor_contention_chain_blocked_functions_by_txn
          WHERE id = 13934
          ORDER BY blocked_function_dur;
        """,
        out=Csv("""
          "id","blocked_function","blocked_function_dur","blocked_function_count"
          13934,"blkdev_issue_flush",11950576,1
        """))

  def test_monitor_contention_chain_thread_states(self):
    return DiffTestBlueprint(
        trace=DataPath('android_monitor_contention_trace.atr'),
        query="""
          INCLUDE PERFETTO MODULE android.monitor_contention;
          SELECT
            *
          FROM android_monitor_contention_chain_thread_state_by_txn
          WHERE id = 13934
          ORDER BY thread_state_dur;
        """,
        out=Csv("""
          "id","thread_state","thread_state_dur","thread_state_count"
          13934,"R+",7649,1
          13934,"R",300606,3
          13934,"Running",649961,3
          13934,"D",11950576,1
        """))

  def test_android_monitor_contention_chain_thread_state(self):
    return DiffTestBlueprint(
        trace=DataPath('android_monitor_contention_trace.atr'),
        query="""
          INCLUDE PERFETTO MODULE android.monitor_contention;
          SELECT
            *
          FROM android_monitor_contention_chain_thread_state
          WHERE id = 13934;
        """,
        out=Csv("""
          "id","ts","dur","blocking_utid","blocked_function","state"
          13934,1739927671503,141874,557,"[NULL]","R"
          13934,1739927813377,69101,557,"[NULL]","Running"
          13934,1739927882478,7649,557,"[NULL]","R+"
          13934,1739927890127,3306,557,"[NULL]","Running"
          13934,1739927893433,11950576,557,"blkdev_issue_flush","D"
          13934,1739939844009,76306,557,"[NULL]","R"
          13934,1739939920315,577554,557,"[NULL]","Running"
          13934,1739940497869,82426,557,"[NULL]","R"
        """))

  def test_monitor_contention_chain_extraction(self):
    return DiffTestBlueprint(
        trace=DataPath('android_monitor_contention_trace.atr'),
        query="""
          INCLUDE PERFETTO MODULE android.monitor_contention;
          SELECT
            parent_id,
            blocking_method,
            blocked_method,
            short_blocking_method,
            short_blocked_method,
            blocking_src,
            blocked_src,
            waiter_count,
            blocked_thread_name,
            blocking_thread_name,
            blocking_tid,
            process_name,
            id,
            ts,
            dur,
            monotonic_dur,
            is_blocked_thread_main,
            blocked_thread_tid,
            is_blocking_thread_main,
            blocking_thread_tid,
            binder_reply_ts,
            binder_reply_tid,
            pid,
            child_id
          FROM android_monitor_contention_chain
          WHERE parent_id IS NOT NULL
          ORDER BY dur DESC
          LIMIT 1;
        """,
        out=Csv("""
          "parent_id","blocking_method","blocked_method","short_blocking_method","short_blocked_method","blocking_src","blocked_src","waiter_count","blocked_thread_name","blocking_thread_name","blocking_tid","process_name","id","ts","dur","monotonic_dur","is_blocked_thread_main","blocked_thread_tid","is_blocking_thread_main","blocking_thread_tid","binder_reply_ts","binder_reply_tid","pid","child_id"
          949,"void com.android.server.am.ActivityManagerService$AppDeathRecipient.binderDied()","int com.android.server.am.ActivityManagerService.getMemoryTrimLevel()","com.android.server.am.ActivityManagerService$AppDeathRecipient.binderDied","com.android.server.am.ActivityManagerService.getMemoryTrimLevel","ActivityManagerService.java:1478","ActivityManagerService.java:9183",1,"system_server","binder:642_12",2720,"system_server",956,1737123891932,17577143,17577143,1,642,0,2720,"[NULL]","[NULL]",642,"[NULL]"
        """))

  def test_monitor_contention_graph(self):
    return DiffTestBlueprint(
        trace=DataPath('android_monitor_contention_trace.atr'),
        query="""
        INCLUDE PERFETTO MODULE android.monitor_contention;

        SELECT HEX(pprof) FROM android_monitor_contention_graph(303)
      """,
        out=BinaryProto(
            message_type="perfetto.third_party.perftools.profiles.Profile",
            post_processing=PrintProfileProto,
            contents="""
        Sample:
        Values: 29604
        Stack:
        android.bg:android.os.MessageQueue.nativeWake (0x0)
        fg:android.os.MessageQueue.next (0x0)

        Sample:
        Values: 66924
        Stack:
        android.bg:android.os.MessageQueue.enqueueMessage (0x0)
        fg:android.os.MessageQueue.next (0x0)

        Sample:
        Values: 73265
        Stack:
        main:android.os.MessageQueue.enqueueMessage (0x0)
        fg:android.os.MessageQueue.next (0x0)
        """))

  def test_thread_creation_spam_per_thread(self):
    return DiffTestBlueprint(
        trace=DataPath('android_monitor_contention_trace.atr'),
        query="""
      INCLUDE PERFETTO MODULE android.thread;
      SELECT * FROM _android_thread_creation_spam_per_thread(1e9, 1e9);
      """,
        out=Csv("""
      "process_name","upid","thread_name_prefix","max_count_per_sec"
      "/apex/com.android.adbd/bin/adbd",230,"shell",3
      "com.android.providers.media.module",303,"SharedPreferenc",3
      "cmd",302,"binder",2
      "com.android.providers.media.module",303,"MediaCodec_loop",2
      "media.swcodec",244,"id.hevc.decoder",1
      "system_server",250,"Thread",1
      "sh",298,"sh",1
      "sh",299,"sh",1
      "sh",300,"sh",1
      "am",301,"am",1
      "cmd",302,"cmd",1
      "com.android.providers.media.module",303,"CodecLooper",1
      "sh",304,"sh",1
      "sgdisk",305,"sgdisk",1
      "blkid",306,"blkid",1
      "binder:243_4",307,"binder",1
      "fsck_msdos",308,"fsck_msdos",1
      "binder:243_4",309,"binder",1
      "sh",310,"sh",1
      "cut",311,"cut",1
      "sh",312,"sh",1
      "sh",313,"sh",1
      "sh",314,"sh",1
      "sh",316,"sh",1
      """))

  def test_thread_creation_spam_per_process(self):
    return DiffTestBlueprint(
        trace=DataPath('android_monitor_contention_trace.atr'),
        query="""
      INCLUDE PERFETTO MODULE android.thread;
      SELECT * FROM _android_thread_creation_spam_per_process(1e9, 1e9);
      """,
        out=Csv("""
      "process_name","upid","max_count_per_sec"
      "com.android.providers.media.module",303,6
      "cmd",302,3
      "/apex/com.android.adbd/bin/adbd",230,3
      "sh",316,1
      "sh",314,1
      "sh",313,1
      "sh",312,1
      "cut",311,1
      "sh",310,1
      "binder:243_4",309,1
      "fsck_msdos",308,1
      "binder:243_4",307,1
      "blkid",306,1
      "sgdisk",305,1
      "sh",304,1
      "am",301,1
      "sh",300,1
      "sh",299,1
      "sh",298,1
      "system_server",250,1
      "media.swcodec",244,1
      """))

  def test_f2fs_counter_stats(self):
    return DiffTestBlueprint(
        trace=DataPath('android_monitor_contention_trace.atr'),
        query="""
      INCLUDE PERFETTO MODULE android.io;
      SELECT * FROM _android_io_f2fs_counter_stats;
      """,
        out=Csv("""
        "name","sum","max","min","dur","count","avg"
        "read_app_total",580966.000000,567184.000000,13782.000000,2515275969,2,290483.000000
        "read_app_buffered",580966.000000,567184.000000,13782.000000,2515275969,2,290483.000000
        "write_cp_node",94208.000000,94208.000000,0.000000,2515275969,2,47104.000000
        "write_app_mapped",65536.000000,65536.000000,0.000000,2515275969,2,32768.000000
        "write_fs_data",28672.000000,28672.000000,0.000000,2515275969,2,14336.000000
        "write_cp_meta",28672.000000,28672.000000,0.000000,2515275969,2,14336.000000
        "write_app_total",20616.000000,20616.000000,0.000000,2515275969,2,10308.000000
        "write_app_buffered",20616.000000,20616.000000,0.000000,2515275969,2,10308.000000
        "write_fs_node",8192.000000,8192.000000,0.000000,2515275969,2,4096.000000
        "write_sync_meta_peak",8.000000,8.000000,0.000000,2515276848,2,4.000000
        "write_sync_meta_cnt",5.000000,5.000000,0.000000,2515276848,2,2.500000
        "write_sync_node_peak",4.000000,4.000000,0.000000,2515276848,2,2.000000
        "write_sync_node_cnt",3.000000,3.000000,0.000000,2515276848,2,1.500000
        "write_sync_data_cnt",3.000000,3.000000,0.000000,2515276848,2,1.500000
        "write_sync_node_avg",1.000000,1.000000,0.000000,2515276848,2,0.500000
        "write_sync_meta_avg",1.000000,1.000000,0.000000,2515276848,2,0.500000
        "write_sync_data_peak",0.000000,0.000000,0.000000,2515276848,2,0.000000
        "write_sync_data_avg",0.000000,0.000000,0.000000,2515276848,2,0.000000
        "write_async_node_peak",0.000000,0.000000,0.000000,2515276848,2,0.000000
        "write_async_node_cnt",0.000000,0.000000,0.000000,2515276848,2,0.000000
        "write_async_node_avg",0.000000,0.000000,0.000000,2515276848,2,0.000000
        "write_async_meta_peak",0.000000,0.000000,0.000000,2515276848,2,0.000000
        "write_async_meta_cnt",0.000000,0.000000,0.000000,2515276848,2,0.000000
        "write_async_meta_avg",0.000000,0.000000,0.000000,2515276848,2,0.000000
        "write_async_data_peak",0.000000,0.000000,0.000000,2515276848,2,0.000000
        "write_async_data_cnt",0.000000,0.000000,0.000000,2515276848,2,0.000000
        "write_async_data_avg",0.000000,0.000000,0.000000,2515276848,2,0.000000
        "read_node_peak",0.000000,0.000000,0.000000,2515276848,2,0.000000
        "read_node_cnt",0.000000,0.000000,0.000000,2515276848,2,0.000000
        "read_node_avg",0.000000,0.000000,0.000000,2515276848,2,0.000000
        "read_meta_peak",0.000000,0.000000,0.000000,2515276848,2,0.000000
        "read_meta_cnt",0.000000,0.000000,0.000000,2515276848,2,0.000000
        "read_meta_avg",0.000000,0.000000,0.000000,2515276848,2,0.000000
        "read_data_peak",0.000000,0.000000,0.000000,2515276848,2,0.000000
        "read_data_cnt",0.000000,0.000000,0.000000,2515276848,2,0.000000
        "read_data_avg",0.000000,0.000000,0.000000,2515276848,2,0.000000
        "write_gc_node",0.000000,0.000000,0.000000,2515275969,2,0.000000
        "write_gc_data",0.000000,0.000000,0.000000,2515275969,2,0.000000
        "write_fs_meta",0.000000,0.000000,0.000000,2515275969,2,0.000000
        "write_cp_data",0.000000,0.000000,0.000000,2515275969,2,0.000000
        "write_app_direct",0.000000,0.000000,0.000000,2515275969,2,0.000000
        "read_fs_node",0.000000,0.000000,0.000000,2515275969,2,0.000000
        "read_fs_meta",0.000000,0.000000,0.000000,2515275969,2,0.000000
        "read_fs_gdata",0.000000,0.000000,0.000000,2515275969,2,0.000000
        "read_fs_data",0.000000,0.000000,0.000000,2515275969,2,0.000000
        "read_fs_cdata",0.000000,0.000000,0.000000,2515275969,2,0.000000
        "read_app_mapped",0.000000,0.000000,0.000000,2515275969,2,0.000000
        "read_app_direct",0.000000,0.000000,0.000000,2515275969,2,0.000000
        "other_fs_discard",0.000000,0.000000,0.000000,2515275969,2,0.000000
      """))

  def test_f2fs_write_stats(self):
    return DiffTestBlueprint(
        trace=DataPath('android_monitor_contention_trace.atr'),
        query="""
      INCLUDE PERFETTO MODULE android.io;
      SELECT tid, thread_name, pid, process_name, ino, dev, bytes, write_count FROM _android_io_f2fs_write_stats;
      """,
        out=Csv("""
        "tid","thread_name","pid","process_name","ino","dev","bytes","write_count"
        3548,"AsyncTask #1",3487,"com.android.providers.media.module",2636,65077,135168,33
        3516,"fg",3487,"com.android.providers.media.module",2409,65077,98304,24
        3548,"AsyncTask #1",3487,"com.android.providers.media.module",2642,65077,78280,57
        3516,"fg",3487,"com.android.providers.media.module",2424,65077,37112,28
        3487,"rs.media.module",3487,"com.android.providers.media.module",2366,65077,16480,12
        3515,"ackgroundThread",3487,"com.android.providers.media.module",2642,65077,8272,7
        282,"f2fs_ckpt-254:5",282,"f2fs_ckpt-254:5",4,65077,432,6
        282,"f2fs_ckpt-254:5",282,"f2fs_ckpt-254:5",5,65077,432,6
        3548,"AsyncTask #1",3487,"com.android.providers.media.module",3145,65077,233,2
        743,"StorageManagerS",642,"system_server",3144,65077,227,1
        282,"f2fs_ckpt-254:5",282,"f2fs_ckpt-254:5",6,65077,216,3
        3487,"rs.media.module",3487,"com.android.providers.media.module",2367,65077,8,8
        3516,"fg",3487,"com.android.providers.media.module",2425,65077,8,8
        3548,"AsyncTask #1",3487,"com.android.providers.media.module",2643,65077,8,8
      """))

  def test_f2fs_aggregate_write_stats(self):
    return DiffTestBlueprint(
        trace=DataPath('android_monitor_contention_trace.atr'),
        query="""
        INCLUDE PERFETTO MODULE android.io;
        SELECT total_write_count, distinct_processes, total_bytes_written,
               distinct_device_count, distinct_inode_count, distinct_thread_count
        FROM _android_io_f2fs_aggregate_write_stats
        """,
        out=Csv("""
        "total_write_count","distinct_processes","total_bytes_written","distinct_device_count","distinct_inode_count","distinct_thread_count"
        203,3,375180,1,13,6
        """))

  def test_binder_async_txns(self):
    return DiffTestBlueprint(
        trace=DataPath('android_binder_metric_trace.atr'),
        query="""
        INCLUDE PERFETTO MODULE android.binder;
        SELECT
          aidl_name,
          client_process,
          server_process,
          client_thread,
          client_tid,
          server_tid,
          is_main_thread,
          client_oom_score,
          server_oom_score,
          client_ts,
          server_ts,
          aidl_ts,
          aidl_dur
        FROM android_binder_txns
        WHERE aidl_name IS NOT NULL AND is_sync = 0
        ORDER BY client_ts
        LIMIT 10;
      """,
        out=Csv("""
        "aidl_name","client_process","server_process","client_thread","client_tid","server_tid","is_main_thread","client_oom_score","server_oom_score","client_ts","server_ts","aidl_ts","aidl_dur"
        "AIDL::cpp::IClientCallback::onClients::cppServer","/system/bin/servicemanager","/system/bin/apexd","servicemanager",243,386,1,-1000,-1000,22213481492,22213517474,22213598784,322601
        "AIDL::cpp::IMediaMetricsService::submitBuffer::cppServer","/system/bin/audioserver","media.metrics","audioserver",492,1262,1,-1000,-1000,25512325446,25512488255,25512708792,9677878
        "AIDL::cpp::IMediaMetricsService::submitBuffer::cppServer","/system/bin/audioserver","media.metrics","audioserver",492,1262,1,-1000,-1000,25512842465,25522410505,25522418582,58044
        "AIDL::cpp::IDisplayEventConnection::stealReceiveChannel::cppServer","/vendor/bin/hw/android.hardware.graphics.composer3-service.ranchu","/system/bin/surfaceflinger","binder:446_1",553,522,0,-1000,-1000,25847718645,25847734867,25849056936,10493
        "AIDL::cpp::ITunnelModeEnabledListener::onTunnelModeEnabledChanged::cppServer","/system/bin/surfaceflinger","system_server","binder:496_2",522,1600,0,-1000,-900,25854181504,25854195485,25854205007,214767
        "AIDL::cpp::IDisplayEventConnection::requestNextVsync::cppServer","system_server","/system/bin/surfaceflinger","android.anim",662,522,0,-900,-1000,25855697394,25855710732,25855721528,81461
        "AIDL::cpp::IDisplayEventConnection::requestNextVsync::cppServer","system_server","/system/bin/surfaceflinger","android.anim",662,522,0,-900,-1000,25873210999,25873224961,25873232951,3493
        "AIDL::cpp::IDisplayEventConnection::requestNextVsync::cppServer","system_server","/system/bin/surfaceflinger","android.anim",662,522,0,-900,-1000,25951278287,25952242397,25952255710,30672
        "AIDL::cpp::IDisplayEventConnection::requestNextVsync::cppServer","system_server","/system/bin/surfaceflinger","android.anim",662,1575,0,-900,-1000,25965452828,25965590137,25965596757,2631
        "AIDL::cpp::IDisplayEventConnection::requestNextVsync::cppServer","system_server","/system/bin/surfaceflinger","android.anim",662,1575,0,-900,-1000,26046376252,26046544680,26046553099,53452
      """))

  def test_binder_txns(self):
    return DiffTestBlueprint(
        trace=DataPath('sched_wakeup_trace.atr'),
        query="""
        INCLUDE PERFETTO MODULE android.binder;
        SELECT
          aidl_name,
          interface,
          method_name,
          client_process,
          server_process,
          client_thread,
          client_tid,
          server_tid,
          is_main_thread,
          client_oom_score,
          server_oom_score,
          client_ts,
          server_ts,
          client_dur,
          server_dur,
          client_monotonic_dur,
          server_monotonic_dur,
          aidl_ts,
          aidl_dur,
          is_sync,
          client_package_version_code,
          server_package_version_code,
          is_client_package_debuggable,
          is_server_package_debuggable
        FROM android_binder_txns
        WHERE aidl_name IS NOT NULL AND client_package_version_code IS NOT NULL
        ORDER BY client_ts
        LIMIT 10;
      """,
        out=Csv("""
                "aidl_name","interface","method_name","client_process","server_process","client_thread","client_tid","server_tid","is_main_thread","client_oom_score","server_oom_score","client_ts","server_ts","client_dur","server_dur","client_monotonic_dur","server_monotonic_dur","aidl_ts","aidl_dur","is_sync","client_package_version_code","server_package_version_code","is_client_package_debuggable","is_server_package_debuggable"
                "AIDL::java::INetworkStatsService::getMobileIfaces::server","INetworkStatsService","getMobileIfaces","com.android.phone","system_server","m.android.phone",1469,657,1,-800,-900,1736110278076,1736110435876,765487,462664,765487,462664,1736110692464,135281,1,33,"[NULL]",0,"[NULL]"
                "AIDL::java::INetworkStatsService::getIfaceStats::server","INetworkStatsService","getIfaceStats","com.android.phone","system_server","m.android.phone",1469,657,1,-800,-900,1736111274404,1736111340019,481038,361607,481038,361607,1736111417370,249758,1,33,"[NULL]",0,"[NULL]"
                "AIDL::java::INetworkStatsService::getMobileIfaces::server","INetworkStatsService","getMobileIfaces","com.android.phone","system_server","m.android.phone",1469,657,1,-800,-900,1736111874030,1736111923740,254494,159330,254494,159330,1736111994038,64535,1,33,"[NULL]",0,"[NULL]"
                "AIDL::java::INetworkStatsService::getIfaceStats::server","INetworkStatsService","getIfaceStats","com.android.phone","system_server","m.android.phone",1469,657,1,-800,-900,1736112257185,1736112301639,309870,220751,309870,220751,1736112361927,133727,1,33,"[NULL]",0,"[NULL]"
                "AIDL::java::IPackageManager::isProtectedBroadcast::server","IPackageManager","isProtectedBroadcast","com.android.systemui","system_server","ndroid.systemui",1253,657,1,-800,-900,1737108493015,1737125387579,17949987,163732,17949987,163732,1737125511194,24959,1,33,"[NULL]",0,"[NULL]"
                "AIDL::java::IActivityManager::checkPermission::server","IActivityManager","checkPermission","com.android.phone","system_server","m.android.phone",1469,2721,1,-800,-900,1737110161286,1737110746980,12677155,147315,12677155,147315,1737110799860,75563,1,33,"[NULL]",0,"[NULL]"
                "AIDL::java::INetworkStatsService::getMobileIfaces::server","INetworkStatsService","getMobileIfaces","com.android.phone","system_server","m.android.phone",1469,2721,1,-800,-900,1737123460104,1737123475761,447621,137704,447621,137704,1737123532124,48775,1,33,"[NULL]",0,"[NULL]"
                "AIDL::java::INetworkStatsService::getIfaceStats::server","INetworkStatsService","getIfaceStats","com.android.phone","system_server","m.android.phone",1469,2721,1,-800,-900,1737123982140,1737123994640,191006,164185,191006,164185,1737124033555,109797,1,33,"[NULL]",0,"[NULL]"
                "AIDL::java::INetworkStatsService::getMobileIfaces::server","INetworkStatsService","getMobileIfaces","com.android.phone","system_server","m.android.phone",1469,2721,1,-800,-900,1737124228451,1737124238356,88522,66721,88522,66721,1737124269922,24911,1,33,"[NULL]",0,"[NULL]"
                "AIDL::java::INetworkStatsService::getIfaceStats::server","INetworkStatsService","getIfaceStats","com.android.phone","system_server","m.android.phone",1469,2721,1,-800,-900,1737124369273,1737124378273,957260,95254,957260,95254,1737124406331,54810,1,33,"[NULL]",0,"[NULL]"
        """))

  def test_binder_outgoing_graph(self):
    return DiffTestBlueprint(
        trace=DataPath('android_binder_metric_trace.atr'),
        query="""
        INCLUDE PERFETTO MODULE android.binder;
        SELECT HEX(pprof) FROM ANDROID_BINDER_OUTGOING_GRAPH(259)
      """,
        out=BinaryProto(
            message_type="perfetto.third_party.perftools.profiles.Profile",
            post_processing=PrintProfileProto,
            contents="""
        Sample:
        Values: 0
        Stack:
        /system/bin/surfaceflinger (0x0)
        binder:446_1 (0x0)

        Sample:
        Values: 0
        Stack:
        stealReceiveChannel (0x0)
        IDisplayEventConnection (0x0)
        /system/bin/surfaceflinger (0x0)
        binder:446_1 (0x0)
        """))

  def test_binder_incoming_graph(self):
    return DiffTestBlueprint(
        trace=DataPath('android_binder_metric_trace.atr'),
        query="""
        INCLUDE PERFETTO MODULE android.binder;
        SELECT HEX(pprof) FROM ANDROID_BINDER_INCOMING_GRAPH(296)
      """,
        out=BinaryProto(
            message_type="perfetto.third_party.perftools.profiles.Profile",
            post_processing=PrintProfileProto,
            contents="""
        Sample:
        Values: 1764197
        Stack:
        fixupAppData (0x0)
        IInstalld (0x0)
        system_server (0x0)

        Sample:
        Values: 202423
        Stack:
        rmdex (0x0)
        IInstalld (0x0)
        system_server (0x0)

        Sample:
        Values: 438512
        Stack:
        cleanupInvalidPackageDirs (0x0)
        IInstalld (0x0)
        system_server (0x0)

        Sample:
        Values: 4734897
        Stack:
        invalidateMounts (0x0)
        IInstalld (0x0)
        system_server (0x0)

        Sample:
        Values: 7448312
        Stack:
        prepareAppProfile (0x0)
        IInstalld (0x0)
        system_server (0x0)

        Sample:
        Values: 91238713
        Stack:
        createAppDataBatched (0x0)
        IInstalld (0x0)
        system_server (0x0)
        """))

  def test_binder_graph_invalid_oom(self):
    return DiffTestBlueprint(
        trace=DataPath('android_binder_metric_trace.atr'),
        query="""
        INCLUDE PERFETTO MODULE android.binder;
        SELECT HEX(pprof) FROM ANDROID_BINDER_GRAPH(2000, 2000, 2000, 2000)
      """,
        out=BinaryProto(
            message_type="perfetto.third_party.perftools.profiles.Profile",
            post_processing=PrintProfileProto,
            contents="""
        """))

  def test_binder_graph_valid_oom(self):
    return DiffTestBlueprint(
        trace=DataPath('android_binder_metric_trace.atr'),
        query="""
        INCLUDE PERFETTO MODULE android.binder;
        SELECT HEX(pprof) FROM ANDROID_BINDER_GRAPH(-1000, 1000, -1000, 1000)
      """,
        out=BinaryProto(
            message_type="perfetto.third_party.perftools.profiles.Profile",
            post_processing=PrintProfileProto,
            contents="""
            Sample:
            Values: 0
            Stack:
            /system/bin/apexd (0x0)
            /system/bin/servicemanager (0x0)

            Sample:
            Values: 0
            Stack:
            /system/bin/bootanimation (0x0)
            /system/bin/surfaceflinger (0x0)

            Sample:
            Values: 0
            Stack:
            /system/bin/cameraserver (0x0)
            system_server (0x0)

            Sample:
            Values: 0
            Stack:
            /system/bin/storaged (0x0)
            /vendor/bin/hw/android.hardware.health-service.cuttlefish (0x0)

            Sample:
            Values: 0
            Stack:
            /system/bin/surfaceflinger (0x0)
            /system/bin/bootanimation (0x0)

            Sample:
            Values: 0
            Stack:
            /system/bin/surfaceflinger (0x0)
            /vendor/bin/hw/android.hardware.graphics.composer3-service.ranchu (0x0)

            Sample:
            Values: 0
            Stack:
            media.metrics (0x0)
            /system/bin/audioserver (0x0)

            Sample:
            Values: 0
            Stack:
            system_server (0x0)
            /system/bin/servicemanager (0x0)

            Sample:
            Values: 0
            Stack:
            system_server (0x0)
            /system/bin/surfaceflinger (0x0)

            Sample:
            Values: 1004933
            Stack:
            /vendor/bin/hw/android.hardware.sensors-service.example (0x0)
            system_server (0x0)

            Sample:
            Values: 105827054
            Stack:
            /system/bin/installd (0x0)
            system_server (0x0)

            Sample:
            Values: 11316
            Stack:
            system_server (0x0)
            /apex/com.android.os.statsd/bin/statsd (0x0)

            Sample:
            Values: 12567639
            Stack:
            /system/bin/servicemanager (0x0)
            system_server (0x0)

            Sample:
            Values: 137623
            Stack:
            /vendor/bin/hw/android.hardware.lights-service.example (0x0)
            system_server (0x0)

            Sample:
            Values: 140719
            Stack:
            system_server (0x0)
            /system/bin/storaged (0x0)

            Sample:
            Values: 150044
            Stack:
            /vendor/bin/hw/android.hardware.input.processor-service.example (0x0)
            system_server (0x0)

            Sample:
            Values: 1877718
            Stack:
            /system/bin/surfaceflinger (0x0)
            system_server (0x0)

            Sample:
            Values: 19303
            Stack:
            system_server (0x0)
            /vendor/bin/hw/android.hardware.sensors-service.example (0x0)

            Sample:
            Values: 210889
            Stack:
            /system/bin/servicemanager (0x0)
            /apex/com.android.os.statsd/bin/statsd (0x0)

            Sample:
            Values: 21505514
            Stack:
            /system/bin/idmap2d (0x0)
            system_server (0x0)

            Sample:
            Values: 2221699
            Stack:
            /vendor/bin/hw/android.hardware.health-service.cuttlefish (0x0)
            system_server (0x0)

            Sample:
            Values: 25394
            Stack:
            /system/bin/servicemanager (0x0)
            /system/bin/surfaceflinger (0x0)

            Sample:
            Values: 2552696
            Stack:
            /system/bin/hwservicemanager (0x0)
            /system/bin/cameraserver (0x0)

            Sample:
            Values: 28045
            Stack:
            /apex/com.android.os.statsd/bin/statsd (0x0)
            system_server (0x0)

            Sample:
            Values: 297647
            Stack:
            /system/bin/hwservicemanager (0x0)
            system_server (0x0)

            Sample:
            Values: 3483649
            Stack:
            system_server (0x0)
            /system/bin/audioserver (0x0)

            Sample:
            Values: 3677545
            Stack:
            /system/bin/servicemanager (0x0)
            /system/bin/audioserver (0x0)

            Sample:
            Values: 3991341
            Stack:
            /system/bin/servicemanager (0x0)
            /system/bin/cameraserver (0x0)

            Sample:
            Values: 41164
            Stack:
            system_server (0x0)
            /vendor/bin/hw/android.hardware.health-service.cuttlefish (0x0)

            Sample:
            Values: 4948091
            Stack:
            system_server (0x0)
            /system/bin/cameraserver (0x0)

            Sample:
            Values: 629626
            Stack:
            /apex/com.android.hardware.vibrator/bin/hw/android.hardware.vibrator-service.example (0x0)
            system_server (0x0)

            Sample:
            Values: 78428525
            Stack:
            /vendor/bin/hw/android.hardware.graphics.composer3-service.ranchu (0x0)
            /system/bin/surfaceflinger (0x0)

            Sample:
            Values: 81216
            Stack:
            /system/bin/vold (0x0)
            system_server (0x0)

            Sample:
            Values: 837989
            Stack:
            /system/bin/servicemanager (0x0)
            /system/bin/storaged (0x0)
        """))

  def test_android_dvfs_counters(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
          packet {
            ftrace_events {
              cpu: 0
              event {
                timestamp: 200001000000
                pid: 2
                clock_set_rate {
                  name : "domain@1"
                  state: 400000
                }
              }
              event {
                timestamp: 200003000000
                pid: 2
                clock_set_rate {
                  name: "domain@1"
                  state: 1024000
                }
              }
              event {
                timestamp: 200005000000
                pid: 2
                clock_set_rate {
                  name: "domain@1"
                  state: 1024000
                }
              }
            }
            trusted_uid: 9999
            trusted_packet_sequence_id: 2
          }
         """),
        query="""
         INCLUDE PERFETTO MODULE android.dvfs;
         SELECT * FROM android_dvfs_counters;
         """,
        out=Csv("""
         "name","ts","value","dur"
         "domain@1 Frequency",200001000000,400000.000000,2000000
         "domain@1 Frequency",200003000000,1024000.000000,2000000
         "domain@1 Frequency",200005000000,1024000.000000,0
         """))

  def test_android_dvfs_counter_stats(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
          packet {
            ftrace_events {
              cpu: 0
              event {
                timestamp: 200001000000
                pid: 2
                clock_set_rate {
                  name : "domain@1"
                  state: 400000
                }
              }
              event {
                timestamp: 200001000000
                pid: 2
                clock_set_rate {
                name : "bus_throughput"
                state: 1014000
                }
              }
              event {
                timestamp: 200003000000
                pid: 2
                clock_set_rate {
                  name: "domain@1"
                  state: 1024000
                }
              }
              event {
                timestamp: 200003000000
                pid: 2
                clock_set_rate {
                  name: "bus_throughput"
                  state: 553000
                }
              }
              event {
                timestamp: 200005000000
                pid: 2
                clock_set_rate {
                  name: "domain@1"
                  state: 1024000
                }
              }
              event {
                timestamp: 200005000000
                pid: 527
                clock_set_rate {
                  name: "bus_throughput"
                  state: 553000
                }
              }
            }
            trusted_uid: 9999
            trusted_packet_sequence_id: 2
          }
         """),
        query="""
         INCLUDE PERFETTO MODULE android.dvfs;
         SELECT * FROM android_dvfs_counter_stats;
         """,
        out=Csv("""
         "name","max","min","dur","wgt_avg"
         "bus_throughput Frequency",1014000.000000,553000.000000,2000000,783500.000000
         "domain@1 Frequency",1024000.000000,400000.000000,2000000,712000.000000
         """))

  def test_android_dvfs_counter_residency(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
          packet {
            ftrace_events {
              cpu: 0
              event {
                timestamp: 200001000000
                pid: 2
                clock_set_rate {
                name : "bus_throughput"
                state: 1014000
                }
              }
              event {
                timestamp: 200003000000
                pid: 2
                clock_set_rate {
                  name: "bus_throughput"
                  state: 553000
                }
              }
              event {
                timestamp: 200005000000
                pid: 527
                clock_set_rate {
                  name: "bus_throughput"
                  state: 553000
                }
              }
            }
            trusted_uid: 9999
            trusted_packet_sequence_id: 2
          }
         """),
        query="""
         INCLUDE PERFETTO MODULE android.dvfs;
         SELECT * FROM android_dvfs_counter_residency;
         """,
        out=Csv("""
         "name","value","dur","pct"
         "bus_throughput Frequency",553000.000000,2000000,50.000000
         "bus_throughput Frequency",1014000.000000,2000000,50.000000
         """))

  def test_app_process_starts(self):
    return DiffTestBlueprint(
        trace=DataPath('sched_wakeup_trace.atr'),
        query="""
        INCLUDE PERFETTO MODULE android.app_process_starts;
        SELECT
        process_name,
        pid,
        intent,
        reason,
        proc_start_ts,
        proc_start_dur,
        bind_app_ts,
        bind_app_dur,
        intent_ts,
        intent_dur,
        total_dur
        FROM android_app_process_starts
        ORDER BY proc_start_ts
      """,
        out=Csv("""
        "process_name","pid","intent","reason","proc_start_ts","proc_start_dur","bind_app_ts","bind_app_dur","intent_ts","intent_dur","total_dur"
        "com.android.providers.media.module",3487,"com.android.providers.media.fuse.ExternalStorageServiceImpl","service",1737343157905,6527831,1737386174098,156129409,1737542356088,2114114,201312297
        "com.android.externalstorage",3549," android.os.storage.action.VOLUME_STATE_CHANGED","broadcast",1739987238947,9277039,1740045665263,20602351,1740066288912,1480586,80530551
      """))

  def test_garbage_collection(self):
    return DiffTestBlueprint(
        trace=DataPath('sched_wakeup_trace.atr'),
        query="""
        INCLUDE PERFETTO MODULE android.garbage_collection;
        SELECT
        tid,
        pid,
        thread_name,
        process_name,
        gc_type,
        is_mark_compact,
        reclaimed_mb,
        min_heap_mb,
        max_heap_mb
        gc_ts,
        gc_dur,
        gc_running_dur,
        gc_runnable_dur,
        gc_unint_io_dur,
        gc_unint_non_io_dur,
        gc_int_dur
        FROM android_garbage_collection_events
        ORDER BY tid, gc_ts
      """,
        out=Csv("""
        "tid","pid","thread_name","process_name","gc_type","is_mark_compact","reclaimed_mb","min_heap_mb","gc_ts","gc_dur","gc_running_dur","gc_runnable_dur","gc_unint_io_dur","gc_unint_non_io_dur","gc_int_dur"
        2013,2003,"HeapTaskDaemon","android.process.media","collector_transition",0,0.670000,2.153000,2.823000,326468170,138781185,177630899,0,0,10056086
        3494,3487,"HeapTaskDaemon","com.android.providers.media.module","young",0,"[NULL]","[NULL]","[NULL]",213263593,164870500,35511498,0,0,12881595
        3494,3487,"HeapTaskDaemon","com.android.providers.media.module","collector_transition",0,1.248000,2.201000,3.449000,169735717,135385084,24036227,0,1301,10313105
        3556,3549,"HeapTaskDaemon","com.android.externalstorage","collector_transition",0,0.450000,2.038000,2.488000,166379142,123781761,32547509,0,0,10049872
        """))

  def test_garbage_collection_stats(self):
    return DiffTestBlueprint(
        trace=DataPath('android_postboot_unlock.pftrace'),
        query="""
        INCLUDE PERFETTO MODULE android.garbage_collection;
        SELECT
        ts, dur,
        heap_size_mbs, heap_size_mb,
        heap_allocated_mb, heap_allocation_rate,
        heap_live_mbs, heap_total_mbs, heap_utilization,
        gc_running_dur, gc_running_rate, gc_running_efficiency,
        gc_during_android_startup_dur,
        total_android_startup_dur,
        gc_during_android_startup_rate,
        gc_during_android_startup_efficiency
        FROM _android_garbage_collection_stats
      """,
        out=Csv("""
        "ts","dur","heap_size_mbs","heap_size_mb","heap_allocated_mb","heap_allocation_rate","heap_live_mbs","heap_total_mbs","heap_utilization","gc_running_dur","gc_running_rate","gc_running_efficiency","gc_during_android_startup_dur","total_android_startup_dur","gc_during_android_startup_rate","gc_during_android_startup_efficiency"
        37574228004,2590476076,545.245650,210.480867,157.435000,60.774543,21.891720,53.434636,0.409692,80862916,0.031215,1351.232099,177436890,675663737,0.262611,160.615132
        """))

  def test_garbage_collection_stats_b384732321(self):
    """Regression test for a case where we see startup dur of -1"""
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet: {
          system_info: {
            android_sdk_version: 35
          }
        }
        packet {
          ftrace_events {
            cpu: 1
            event: {
              timestamp: 10
              pid: 1
              print: {
                buf:
                  "F|1|launchingActivity#1|0\n"
              }
            }
            event: {
              timestamp: 12
              pid: 1
              print: {
                buf:
                  "I|1|launchingActivity#1:completed-warm:com.android.phone\n"
              }
            }
            event: {
              timestamp: 1000
              pid: 2
              print: {
                buf:
                  "S|2|launchingActivity#1|0\n"
              }
            }
          }
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.garbage_collection;
        SELECT COUNT() as count from _android_garbage_collection_stats
      """,
        out=Csv("""
        "count"
        1
        """))

  def test_input_events(self):
    return DiffTestBlueprint(
        trace=DataPath('post_boot_trace.atr'),
        query="""
        INCLUDE PERFETTO MODULE android.input;
        SELECT
        total_latency_dur,
        handling_latency_dur,
        dispatch_latency_dur,
        tid,
        thread_name,
        upid,
        pid,
        process_name,
        event_type,
        event_seq,
        event_channel,
        dispatch_ts,
        dispatch_dur,
        receive_ts,
        receive_dur
        FROM android_input_events
        ORDER BY dispatch_ts
        LIMIT 10
      """,
        out=Csv("""
        "total_latency_dur","handling_latency_dur","dispatch_latency_dur","tid","thread_name","upid","pid","process_name","event_type","event_seq","event_channel","dispatch_ts","dispatch_dur","receive_ts","receive_dur"
        377149054,77503,377032734,7493,"ndroid.systemui",399,7493,"com.android.systemui","0x3","0x1","4325794 NotificationShade (server)",578307771330,1292,578684804064,1412
        1684318,772908,48433,7493,"ndroid.systemui",399,7493,"com.android.systemui","0x1","0x2","a0526ca NavigationBar0 (server)",581956322279,1299,581956370712,1806
        22069988,12614508,804831,7493,"ndroid.systemui",399,7493,"com.android.systemui","0x1","0x3","4325794 NotificationShade (server)",581956391308,1212,581957196139,1362
        1603522,645723,75328,7964,"droid.launcher3",418,7964,"com.android.launcher3","0x1","0x4","[Gesture Monitor] swipe-up (server)",581956445376,1232,581956520704,1708
        1583707,644313,208973,7310,"android.ui",395,7288,"system_server","0x1","0x5","PointerEventDispatcher0 (server)",581956495788,1208,581956704761,1281
        22622740,22582066,25729,7493,"ndroid.systemui",399,7493,"com.android.systemui","0x1","0x6","4325794 NotificationShade (server)",582019627670,1230,582019653399,1607
        20228399,20116160,95263,7964,"droid.launcher3",418,7964,"com.android.launcher3","0x1","0x7","[Gesture Monitor] swipe-up (server)",582019685639,1309,582019780902,1942
        459763,287436,27342,7310,"android.ui",395,7288,"system_server","0x1","0x8","PointerEventDispatcher0 (server)",582019737156,1192,582019764498,1664
        9848456,9806401,22714,7493,"ndroid.systemui",399,7493,"com.android.systemui","0x1","0x9","4325794 NotificationShade (server)",582051061377,1227,582051084091,1596
        5533919,5487703,25013,7964,"droid.launcher3",418,7964,"com.android.launcher3","0x1","0xa","[Gesture Monitor] swipe-up (server)",582051112236,1258,582051137249,1771
      """))

  def test_input_events_end_to_end_latency(self):
    return DiffTestBlueprint(
        trace=DataPath('android_input_tracing_e2e_latency.pb.gz'),
        query="""
        INCLUDE PERFETTO MODULE android.input;
        SELECT
        total_latency_dur,
        handling_latency_dur,
        dispatch_latency_dur,
        end_to_end_latency_dur,
        tid,
        thread_name,
        upid,
        pid,
        process_name,
        event_type,
        event_action,
        event_time,
        frame_event_time
        FROM android_input_events
        WHERE end_to_end_latency_dur IS NOT NULL
        ORDER BY dispatch_ts
      """,
        out=Csv("""
        "total_latency_dur","handling_latency_dur","dispatch_latency_dur","end_to_end_latency_dur","tid","thread_name","upid","pid","process_name","event_type","event_action","event_time","frame_event_time"
        3422992,2937418,363000,51007097,4816,"ndroid.settings",344,4816,"com.android.settings","MOTION","HOVER_MOVE","[NULL]",12394215174000
        2139405,1956366,81387,50642855,4816,"ndroid.settings",344,4816,"com.android.settings","MOTION","SCROLL","[NULL]",12394215174000
      """))

  def test_job_scheduler_events(self):
    return DiffTestBlueprint(
        trace=DataPath('post_boot_trace.atr'),
        query="""
        INCLUDE PERFETTO MODULE android.job_scheduler;
        SELECT job_id, uid, package_name, job_service_name, ts, dur FROM android_job_scheduler_events ORDER BY ts
      """,
        out=Csv("""
        "job_id","uid","package_name","job_service_name","ts","dur"
        237039804,1000,"android","com.android.server.notification.NotificationHistoryJobService$system",575488743679,10909825
        201,10060,"com.android.dialer","com.android.voicemail.impl.StatusCheckJobService",579210443477,15650722
        -300,10089,"com.android.providers.media.module","com.android.providers.media.MediaService",579448376938,1716731633
        7,10085,"com.android.devicelockcontroller","androidx.work.impl.background.systemjob.SystemJobService",579645356805,148784109
        2,10058,"com.android.imsserviceentitlement",".fcm.FcmRegistrationService",580025518616,47458225
        1000,10071,"com.android.messaging",".datamodel.action.ActionServiceImpl",581680366145,327541238
        1001,10071,"com.android.messaging",".datamodel.action.BackgroundWorkerService",581948976360,90502706
        1000,10071,"com.android.messaging",".datamodel.action.ActionServiceImpl",582038224048,65747884
        7,10088,"com.android.rkpdapp","androidx.work.impl.background.systemjob.SystemJobService",582582119592,103911382
        7,10037,"com.android.statementservice","androidx.work.impl.background.systemjob.SystemJobService",583151483122,115767494
        27950934,10022,"com.android.providers.calendar",".CalendarProviderJobService",587237955847,37434516
        """))

  def test_freezer_events(self):
    return DiffTestBlueprint(
        trace=DataPath('freezer_trace.atr'),
        query="""
        INCLUDE PERFETTO MODULE android.freezer;
        SELECT pid, ts, dur, unfreeze_reason_int, unfreeze_reason_str FROM android_freezer_events ORDER BY ts
      """,
        out=Csv("""
        "pid","ts","dur","unfreeze_reason_int","unfreeze_reason_str"
        6506,91266310231819,94699935803,"[NULL]","[NULL]"
        3804,91266322277324,94687890298,"[NULL]","[NULL]"
        3299,91281767065245,78699885147,6,"start_service"
        5782,91296291190245,64718977377,"[NULL]","[NULL]"
        6533,91296292403211,64717764411,"[NULL]","[NULL]"
        4044,91296293188372,64716979250,"[NULL]","[NULL]"
        4002,91296294215356,64715952266,"[NULL]","[NULL]"
        3981,91296294804650,64715362972,"[NULL]","[NULL]"
        """))

  def test_service_bindings(self):
    return DiffTestBlueprint(
        trace=DataPath('post_boot_trace.atr'),
        query="""
        INCLUDE PERFETTO MODULE android.services;
        SELECT
        client_oom_score,
        client_process,
        client_thread,
        client_pid,
        client_tid,
        client_ts,
        client_dur,
        server_oom_score,
        server_process,
        server_thread,
        server_tid,
        server_pid,
        server_ts,
        server_dur,
        token,
        act,
        cmp,
        flg,
        bind_seq
        FROM android_service_bindings
        ORDER BY client_tid, client_ts
        LIMIT 10
      """,
        out=Csv("""
        "client_oom_score","client_process","client_thread","client_pid","client_tid","client_ts","client_dur","server_oom_score","server_process","server_thread","server_tid","server_pid","server_ts","server_dur","token","act","cmp","flg","bind_seq"
        -900,"system_server","system_server",7288,7288,577830735575,0,0,"android.ext.services","binder:7732_3",7764,7732,577866081720,9755069,"android.os.BinderProxy@a0dc800","android.service.notification.NotificationAssistantService","android.ext.services/.notification.Assistant","[NULL]",21
        -900,"system_server","eduling.default",7288,7366,579204777498,0,0,"com.android.dialer","binder:8075_2",8097,8075,579207718770,13090141,"android.os.BinderProxy@9a28fdf","[NULL]","com.android.dialer/com.android.voicemail.impl.StatusCheckJobService","0x4",29
        -900,"system_server","eduling.default",7288,7366,580022869386,0,0,"com.android.imsserviceentitlement","binder:8647_1",8667,8647,580027477378,1982139,"android.os.BinderProxy@27f8e83","[NULL]","com.android.imsserviceentitlement/.fcm.FcmRegistrationService","0x4",35
        -900,"system_server","StorageManagerS",7288,7397,587754918358,0,-700,"com.android.providers.media.module","binder:8294_1",8327,8294,587757305854,2691423,"android.os.BinderProxy@73b68b5","[NULL]","com.android.providers.media.module/com.android.providers.media.fuse.ExternalStorageServiceImpl","[NULL]",44
        -800,"com.android.systemui","ndroid.systemui",7493,7493,572995972978,8071106,-800,"com.android.systemui","binder:7493_4",7682,7493,573131280194,17181314,"android.os.BinderProxy@1c2ac60","android.service.wallpaper.WallpaperService","com.android.systemui/.wallpapers.ImageWallpaper","[NULL]",14
        -800,"com.android.systemui","ndroid.systemui",7493,7493,572995972978,8071106,-800,"com.android.systemui","binder:7493_4",7682,7493,577000518511,6977972,"android.os.BinderProxy@b18137","[NULL]","com.android.systemui/.keyguard.KeyguardService","0x100",15
        -800,"com.android.networkstack.process","rkstack.process",7610,7610,571078334504,7552850,-800,"com.android.networkstack.process","binder:7610_1",7633,7610,571090652307,74610898,"android.os.BinderProxy@ee1090b","android.net.INetworkStackConnector","com.android.networkstack/com.android.server.NetworkStackService","[NULL]",2
        -800,"com.android.networkstack.process","rkstack.process",7610,7610,571078334504,7552850,-800,"com.android.networkstack.process","binder:7610_1",7633,7610,571489537275,1570460,"android.os.BinderProxy@a0dc800","android.net.ITetheringConnector","com.android.networkstack.tethering/.TetheringService","[NULL]",3
        0,"com.android.bluetooth","droid.bluetooth",7639,7639,571248973750,9874358,-700,"com.android.bluetooth","binder:7639_2",7672,7639,571871169647,6460322,"android.os.BinderProxy@7482132","android.bluetooth.IBluetooth","com.android.bluetooth/.btservice.AdapterService","[NULL]",4
        -700,"com.android.bluetooth","droid.bluetooth",7639,7639,572342110044,4874276,-700,"com.android.bluetooth","binder:7639_2",7672,7639,572466393291,1404185,"android.os.BinderProxy@ce5a6fc","android.media.browse.MediaBrowserService","com.android.bluetooth/.avrcpcontroller.BluetoothMediaBrowserService","[NULL]",10
      """))

  def test_oom_adjuster_transitions(self):
    return DiffTestBlueprint(
        trace=DataPath('sched_wakeup_trace.atr'),
        query="""
        INCLUDE PERFETTO MODULE android.oom_adjuster;
        SELECT
        ts,
        dur,
        score,
        bucket,
        process_name,
        oom_adj_ts,
        oom_adj_dur,
        oom_adj_thread_name,
        oom_adj_reason,
        oom_adj_trigger
        FROM android_oom_adj_intervals
        WHERE oom_adj_reason IS NOT NULL
        ORDER BY ts
        LIMIT 10
      """,
        out=Csv("""
        "ts","dur","score","bucket","process_name","oom_adj_ts","oom_adj_dur","oom_adj_thread_name","oom_adj_reason","oom_adj_trigger"
 1737065264829,701108081,925,"cached","com.android.providers.calendar",1737064421516,29484835,"binder:642_1","processEnd","IActivityManager#1598246212"
 1737066678827,2934486383,935,"cached","com.android.imsserviceentitlement",1737064421516,29484835,"binder:642_1","processEnd","IActivityManager#1598246212"
 1737066873002,2934292208,945,"cached","com.android.carrierconfig",1737064421516,29484835,"binder:642_1","processEnd","IActivityManager#1598246212"
 1737067058812,2934106398,955,"cached","com.android.messaging",1737064421516,29484835,"binder:642_1","processEnd","IActivityManager#1598246212"
 1737067246975,699224817,955,"cached","android.process.acore",1737064421516,29484835,"binder:642_1","processEnd","IActivityManager#1598246212"
 1737068421919,2932743291,965,"cached","com.android.shell",1737064421516,29484835,"binder:642_1","processEnd","IActivityManager#1598246212"
 1737068599673,697908135,965,"cached","android.process.media",1737064421516,29484835,"binder:642_1","processEnd","IActivityManager#1598246212"
 1737068933602,2932231608,975,"cached","com.android.gallery3d",1737064421516,29484835,"binder:642_1","processEnd","IActivityManager#1598246212"
 1737069091010,3467799559,975,"cached","com.android.packageinstaller",1737064421516,29484835,"binder:642_1","processEnd","IActivityManager#1598246212"
 1737069240534,3467650035,985,"cached","com.android.managedprovisioning",1737064421516,29484835,"binder:642_1","processEnd","IActivityManager#1598246212"
      """))

  def test_broadcast_minsdk_u(self):
    return DiffTestBlueprint(
        trace=DataPath('freezer_trace.atr'),
        query="""
        INCLUDE PERFETTO MODULE android.broadcasts;
        SELECT record_id, intent_action, process_name, pid, process_queue_id, queue_id, ts, dur FROM _android_broadcasts_minsdk_u
        ORDER BY ts LIMIT 10
      """,
        out=Csv("""
        "record_id","intent_action","process_name","pid","process_queue_id","queue_id","ts","dur"
        "3cdfe8f","android.os.action.POWER_SAVE_TEMP_WHITELIST_CHANGED","system",2519,"d43f45d",0,91286297271477,221619
        "3df251c","android.intent.action.TIME_TICK","com.android.systemui",2762,"f0a77fa",0,91295942589896,469216
        "3df251c","android.intent.action.TIME_TICK","com.android.systemui",2762,"f0a77fa",0,91295943366025,313104
        "3df251c","android.intent.action.TIME_TICK","com.android.systemui",2762,"f0a77fa",0,91295943943713,356194
        "6e24ea1","android.intent.action.TIME_TICK","com.android.systemui",2762,"f0a77fa",0,91355941417856,444189
        "6e24ea1","android.intent.action.TIME_TICK","com.android.systemui",2762,"f0a77fa",0,91355942543001,405369
        "6e24ea1","android.intent.action.TIME_TICK","com.android.systemui",2762,"f0a77fa",0,91355943262781,339640
        "c24df76","android.intent.action.PACKAGE_NEEDS_INTEGRITY_VERIFICATION","system",2519,"d43f45d",0,91359865607938,862534
        "7fccf57","android.content.pm.action.SESSION_COMMITTED","com.android.launcher3",3219,"8e7639",0,91360380556725,15221753
        "1ef76b0","android.intent.action.PACKAGE_ADDED","system",2519,"d43f45d",0,91360396877398,107502
        """))

  def test_binder_breakdown(self):
    return DiffTestBlueprint(
        trace=DataPath('sched_wakeup_trace.atr'),
        query="""
        INCLUDE PERFETTO MODULE android.binder_breakdown;
        WITH x AS (
          SELECT reason, dur FROM android_binder_server_breakdown
          UNION ALL
          SELECT reason, dur FROM android_binder_client_breakdown
        ) SELECT reason, SUM(dur) AS dur FROM x GROUP BY reason ORDER BY dur
      """,
        out=Csv("""
        "reason","dur"
        "D",548774
        "io",705773
        "art_lock_contention",9500403
        "monitor_contention",76505897
        "R+",198506855
        "R",201261723
        "Running",608081756
        "binder",4174605447
        "S",5144384456
        """))

  def test_binder_combined_breakdown(self):
    return DiffTestBlueprint(
        trace=DataPath('sched_wakeup_trace.atr'),
        query="""
        INCLUDE PERFETTO MODULE android.binder_breakdown;
        SELECT reason, reason_type, SUM(dur) as dur
        FROM android_binder_client_server_breakdown
        GROUP BY reason, reason_type
        ORDER BY dur
        """,
        out=Csv("""
        "reason","reason_type","dur"
        "D","client",10027
        "D","server",538747
        "io","server",705773
        "art_lock_contention","server",9500403
        "Running","client",16251671
        "R+","client",35969495
        "R","server",73026825
        "monitor_contention","server",76505897
        "R+","server",96093319
        "S","client",97692288
        "R","client",125510991
        "Running","server",584323718
        "binder","server",2106016239
        "S","server",2122622385
        """))

  def test_android_charging_states_output(self):
    return DiffTestBlueprint(
        trace=DataPath('android_job_scheduler.perfetto-trace'),
        query="""
        INCLUDE PERFETTO MODULE android.battery.charging_states;
        SELECT ts, dur, charging_state FROM android_charging_states;
      """,
        out=Csv("""
        "ts","dur","charging_state"
        368604000000,749651,"Unknown"
        368604749651,59806073237,"Charging"
      """))

  def test_android_job_scheduler_states_output(self):
    return DiffTestBlueprint(
        trace=DataPath('android_job_scheduler.perfetto-trace'),
        query="""
        INCLUDE PERFETTO MODULE android.job_scheduler_states;
        SELECT
          ts,
          dur,
          job_name || '_' || job_id AS job_name,
          uid,
          job_id,
          package_name,
          job_namespace,
          effective_priority,
          has_battery_not_low_constraint,
          has_charging_constraint,
          has_connectivity_constraint,
          has_content_trigger_constraint,
          has_deadline_constraint,
          has_idle_constraint,
          has_storage_not_low_constraint,
          has_timing_delay_constraint,
          is_prefetch,
          is_requested_expedited_job,
          is_running_as_expedited_job,
          num_previous_attempts,
          requested_priority,
          standby_bucket,
          is_periodic,
          has_flex_constraint,
          is_requested_as_user_initiated_job,
          is_running_as_user_initiated_job,
          deadline_ms,
          job_start_latency_ms,
          num_uncompleted_work_items,
          proc_state,
          internal_stop_reason,
          public_stop_reason
        FROM android_job_scheduler_states;
      """,
        out=Csv("""
"ts","dur","job_name","uid","job_id","package_name","job_namespace","effective_priority","has_battery_not_low_constraint","has_charging_constraint","has_connectivity_constraint","has_content_trigger_constraint","has_deadline_constraint","has_idle_constraint","has_storage_not_low_constraint","has_timing_delay_constraint","is_prefetch","is_requested_expedited_job","is_running_as_expedited_job","num_previous_attempts","requested_priority","standby_bucket","is_periodic","has_flex_constraint","is_requested_as_user_initiated_job","is_running_as_user_initiated_job","deadline_ms","job_start_latency_ms","num_uncompleted_work_items","proc_state","internal_stop_reason","public_stop_reason"
377089754138,83200835,"@androidx.work.systemjobscheduler@com.android.providers.media.module/androidx.work.impl.background.systemjob.SystemJobService_-2746960329031286783",10090,-2746960329031286783,"com.android.providers.media.module","androidx.work.systemjobscheduler",400,1,0,0,0,0,0,0,0,0,0,0,0,400,"EXEMPTED",0,0,0,0,0,3,0,"PROCESS_STATE_PERSISTENT","INTERNAL_STOP_REASON_CANCELLED","STOP_REASON_CANCELLED_BY_APP"
385507499374,111746552,"@androidx.work.systemjobscheduler@com.android.providers.media.module/androidx.work.impl.background.systemjob.SystemJobService_-2746960329031286782",10090,-2746960329031286782,"com.android.providers.media.module","androidx.work.systemjobscheduler",400,1,0,0,0,0,0,0,0,0,0,0,0,400,"EXEMPTED",0,0,0,0,0,6,0,"PROCESS_STATE_PERSISTENT","INTERNAL_STOP_REASON_SUCCESSFUL_FINISH","STOP_REASON_UNDEFINED"
416753734715,129444346,"@androidx.work.systemjobscheduler@com.android.providers.media.module/androidx.work.impl.background.systemjob.SystemJobService_-2746960329031286781",10090,-2746960329031286781,"com.android.providers.media.module","androidx.work.systemjobscheduler",400,1,0,0,0,0,0,0,0,0,0,0,0,400,"EXEMPTED",0,0,0,0,0,5,0,"PROCESS_STATE_PERSISTENT","INTERNAL_STOP_REASON_SUCCESSFUL_FINISH","STOP_REASON_UNDEFINED"
422530232411,86735906,"@androidx.work.systemjobscheduler@com.android.providers.media.module/androidx.work.impl.background.systemjob.SystemJobService_-2746960329031286780",10090,-2746960329031286780,"com.android.providers.media.module","androidx.work.systemjobscheduler",400,1,0,0,0,0,0,0,0,0,0,0,0,400,"EXEMPTED",0,0,0,0,0,3,0,"PROCESS_STATE_PERSISTENT","INTERNAL_STOP_REASON_SUCCESSFUL_FINISH","STOP_REASON_UNDEFINED"
      """))

  def test_android_job_scheduler_with_screen_charging_output(self):
    return DiffTestBlueprint(
        trace=DataPath('android_job_scheduler.perfetto-trace'),
        query="""
        INCLUDE PERFETTO MODULE android.job_scheduler_states;
        SELECT
          ts,
          dur,
          job_name,
          uid,
          job_id,
          job_dur,
          package_name,
          job_namespace,
          charging_state,
          screen_state,
          effective_priority,
          has_battery_not_low_constraint,
          has_charging_constraint,
          has_connectivity_constraint,
          has_content_trigger_constraint,
          has_deadline_constraint,
          has_idle_constraint,
          has_storage_not_low_constraint,
          has_timing_delay_constraint,
          is_prefetch,
          is_requested_expedited_job,
          is_running_as_expedited_job,
          num_previous_attempts,
          requested_priority,
          standby_bucket,
          is_periodic,
          has_flex_constraint,
          is_requested_as_user_initiated_job,
          is_running_as_user_initiated_job,
          deadline_ms,
          job_start_latency_ms,
          num_uncompleted_work_items,
          proc_state,
          internal_stop_reason,
          public_stop_reason
        from android_job_scheduler_with_screen_charging_states;
      """,
        out=Csv("""
        "ts","dur","job_name","uid","job_id","job_dur","package_name","job_namespace","charging_state","screen_state","effective_priority","has_battery_not_low_constraint","has_charging_constraint","has_connectivity_constraint","has_content_trigger_constraint","has_deadline_constraint","has_idle_constraint","has_storage_not_low_constraint","has_timing_delay_constraint","is_prefetch","is_requested_expedited_job","is_running_as_expedited_job","num_previous_attempts","requested_priority","standby_bucket","is_periodic","has_flex_constraint","is_requested_as_user_initiated_job","is_running_as_user_initiated_job","deadline_ms","job_start_latency_ms","num_uncompleted_work_items","proc_state","internal_stop_reason","public_stop_reason"
377089754138,83200835,"@androidx.work.systemjobscheduler@com.android.providers.media.module/androidx.work.impl.background.systemjob.SystemJobService_-2746960329031286783",10090,-2746960329031286783,83200835,"com.android.providers.media.module","androidx.work.systemjobscheduler","Charging","Unknown",400,1,0,0,0,0,0,0,0,0,0,0,0,400,"EXEMPTED",0,0,0,0,0,3,0,"PROCESS_STATE_PERSISTENT","INTERNAL_STOP_REASON_CANCELLED","STOP_REASON_CANCELLED_BY_APP"
385507499374,111746552,"@androidx.work.systemjobscheduler@com.android.providers.media.module/androidx.work.impl.background.systemjob.SystemJobService_-2746960329031286782",10090,-2746960329031286782,111746552,"com.android.providers.media.module","androidx.work.systemjobscheduler","Charging","Unknown",400,1,0,0,0,0,0,0,0,0,0,0,0,400,"EXEMPTED",0,0,0,0,0,6,0,"PROCESS_STATE_PERSISTENT","INTERNAL_STOP_REASON_SUCCESSFUL_FINISH","STOP_REASON_UNDEFINED"
416753734715,129444346,"@androidx.work.systemjobscheduler@com.android.providers.media.module/androidx.work.impl.background.systemjob.SystemJobService_-2746960329031286781",10090,-2746960329031286781,129444346,"com.android.providers.media.module","androidx.work.systemjobscheduler","Charging","Unknown",400,1,0,0,0,0,0,0,0,0,0,0,0,400,"EXEMPTED",0,0,0,0,0,5,0,"PROCESS_STATE_PERSISTENT","INTERNAL_STOP_REASON_SUCCESSFUL_FINISH","STOP_REASON_UNDEFINED"
422530232411,86735906,"@androidx.work.systemjobscheduler@com.android.providers.media.module/androidx.work.impl.background.systemjob.SystemJobService_-2746960329031286780",10090,-2746960329031286780,86735906,"com.android.providers.media.module","androidx.work.systemjobscheduler","Charging","Unknown",400,1,0,0,0,0,0,0,0,0,0,0,0,400,"EXEMPTED",0,0,0,0,0,3,0,"PROCESS_STATE_PERSISTENT","INTERNAL_STOP_REASON_SUCCESSFUL_FINISH","STOP_REASON_UNDEFINED"
      """))

  def test_android_job_scheduler_states_track_events(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000000000
          trusted_packet_sequence_id: 1
          sequence_flags: 1
          process_descriptor {
            pid: 1000
            process_name: "system_server"
          }
        }
        packet {
          timestamp: 1000000000
          trusted_packet_sequence_id: 1
          thread_descriptor {
            pid: 1000
            tid: 1001
            thread_name: "JobScheduler"
          }
        }
        packet {
          timestamp: 1000000000
          trusted_packet_sequence_id: 1
          track_descriptor {
            uuid: 1
            name: "JobScheduler"
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          interned_data {
            [com.android.internal.FrameworksBaseInternedData.android_job_name] {
              iid: 1
              name: "com.google.android.apps.photos/com.google.android.libraries.social.async.BackgroundTaskJobService#123"
            }
          }
        }
        packet {
          timestamp: 2000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_BEGIN
            track_uuid: 1
            categories: "jobscheduler"
            name: "JobSchedulerStateEvent"
            [com.android.internal.FrameworksBaseTrackEvent.job_scheduler_job] {
              job_id: 123
              source_uid: 10001
              state: JOB_STATE_SCHEDULED
              standby_bucket: STANDBY_BUCKET_ACTIVE
              requested_priority: JOB_PRIORITY_DEFAULT
              job_state_flags: 6291457
              job_name_iid: 1
            }
          }
        }
        packet {
          timestamp: 4000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_END
            track_uuid: 1
          }
        }
        packet {
          timestamp: 5000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_BEGIN
            track_uuid: 1
            categories: "jobscheduler"
            name: "JobSchedulerStateEvent"
            [com.android.internal.FrameworksBaseTrackEvent.job_scheduler_job] {
              job_id: 123
              source_uid: 10001
              state: JOB_STATE_STARTED
              standby_bucket: STANDBY_BUCKET_ACTIVE
              effective_priority: JOB_PRIORITY_DEFAULT
              num_previous_attempts: 0
              job_start_latency_ms: 3000
              job_state_flags: 6291457
              job_name_iid: 1
              pending_reasons: PENDING_JOB_REASON_CONSTRAINT_CHARGING
              pending_reasons: PENDING_JOB_REASON_CONSTRAINT_DEVICE_IDLE
              pending_durations_ms: 1500
              pending_durations_ms: 4200
            }
          }
        }
        packet {
          timestamp: 7000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_END
            track_uuid: 1
          }
        }
        packet {
          timestamp: 8000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_BEGIN
            track_uuid: 1
            categories: "jobscheduler"
            name: "JobSchedulerStateEvent"
            [com.android.internal.FrameworksBaseTrackEvent.job_scheduler_job] {
              job_id: 123
              source_uid: 10001
              state: JOB_STATE_FINISHED
              internal_stop_reason: INTERNAL_STOP_REASON_SUCCESSFUL_FINISH
              public_stop_reason: STOP_REASON_UNDEFINED
              job_name_iid: 1
            }
          }
        }
        packet {
          timestamp: 9000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_END
            track_uuid: 1
          }
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.job_scheduler_states_track_events;
        SELECT
          id,
          slice_id,
          ts,
          dur,
          is_rescheduled,
          job_name,
          package_name,
          job_namespace,
          job_id,
          uid,
          proxy_uid,
          filtered_trace_tag,
          standby_bucket,
          requested_priority,
          effective_priority,
          num_previous_attempts,
          deadline_ms,
          delay_ms,
          job_start_latency_ms,
          num_uncompleted_work_items,
          proc_state,
          periodic_job_interval_ms,
          periodic_job_flex_interval_ms,
          num_reschedules_due_to_abandonment,
          back_off_policy_type,
          internal_stop_reason,
          public_stop_reason,
          has_charging_constraint,
          has_battery_not_low_constraint,
          has_storage_not_low_constraint,
          has_timing_delay_constraint,
          has_deadline_constraint,
          has_idle_constraint,
          has_connectivity_constraint,
          has_content_trigger_constraint,
          is_requested_expedited_job,
          is_running_as_expedited_job,
          is_prefetch,
          is_requested_as_user_initiated_job,
          is_running_as_user_initiated_job,
          is_periodic,
          has_flexibility_constraint,
          can_apply_transport_affinities
        FROM android_job_scheduler_states_track_events;
      """,
        out=Csv("""
        "id","slice_id","ts","dur","is_rescheduled","job_name","package_name","job_namespace","job_id","uid","proxy_uid","filtered_trace_tag","standby_bucket","requested_priority","effective_priority","num_previous_attempts","deadline_ms","delay_ms","job_start_latency_ms","num_uncompleted_work_items","proc_state","periodic_job_interval_ms","periodic_job_flex_interval_ms","num_reschedules_due_to_abandonment","back_off_policy_type","internal_stop_reason","public_stop_reason","has_charging_constraint","has_battery_not_low_constraint","has_storage_not_low_constraint","has_timing_delay_constraint","has_deadline_constraint","has_idle_constraint","has_connectivity_constraint","has_content_trigger_constraint","is_requested_expedited_job","is_running_as_expedited_job","is_prefetch","is_requested_as_user_initiated_job","is_running_as_user_initiated_job","is_periodic","has_flexibility_constraint","can_apply_transport_affinities"
        1,1,5000000000,3000000000,0,"com.google.android.apps.photos/com.google.android.libraries.social.async.BackgroundTaskJobService#123","com.google.android.apps.photos","",123,10001,"[NULL]","","STANDBY_BUCKET_ACTIVE","JOB_PRIORITY_DEFAULT","JOB_PRIORITY_DEFAULT",0,"[NULL]","[NULL]",3000,"[NULL]","PROCESS_STATE_UNKNOWN","[NULL]","[NULL]","[NULL]","BACKOFF_POLICY_UNKNOWN","INTERNAL_STOP_REASON_SUCCESSFUL_FINISH","STOP_REASON_UNDEFINED",1,0,0,0,0,0,0,0,0,0,0,0,0,1,1,0
      """))

  def test_android_job_scheduler_states_pending_queue_times(self):
    # Job 1 spent time in the pending queue, job 2 never entered it (-1) and
    # job 3 was traced by a device that doesn't log pending queue times (NULL).
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000000000
          trusted_packet_sequence_id: 1
          sequence_flags: 1
          track_descriptor {
            uuid: 1
            name: "JobScheduler"
          }
        }
        packet {
          timestamp: 2000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 1
            categories: "jobscheduler"
            name: "com.example.app/.QueuedJobService"
            [com.android.internal.FrameworksBaseTrackEvent.job_scheduler_job] {
              job_id: 1
              source_uid: 10001
              state: JOB_STATE_STARTED
              job_start_latency_ms: 4000
              pending_queue_wait_ms: 1700
              outside_pending_queue_ms: 300
            }
          }
        }
        packet {
          timestamp: 3000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 1
            categories: "jobscheduler"
            name: "com.example.app/.NeverQueuedJobService"
            [com.android.internal.FrameworksBaseTrackEvent.job_scheduler_job] {
              job_id: 2
              source_uid: 10001
              state: JOB_STATE_STARTED
              job_start_latency_ms: 500
              pending_queue_wait_ms: -1
              outside_pending_queue_ms: -1
            }
          }
        }
        packet {
          timestamp: 4000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 1
            categories: "jobscheduler"
            name: "com.example.app/.LegacyJobService"
            [com.android.internal.FrameworksBaseTrackEvent.job_scheduler_job] {
              job_id: 3
              source_uid: 10001
              state: JOB_STATE_STARTED
              job_start_latency_ms: 2000
            }
          }
        }
        packet {
          timestamp: 6000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 1
            categories: "jobscheduler"
            name: "com.example.app/.QueuedJobService"
            [com.android.internal.FrameworksBaseTrackEvent.job_scheduler_job] {
              job_id: 1
              source_uid: 10001
              state: JOB_STATE_FINISHED
            }
          }
        }
        packet {
          timestamp: 7000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 1
            categories: "jobscheduler"
            name: "com.example.app/.NeverQueuedJobService"
            [com.android.internal.FrameworksBaseTrackEvent.job_scheduler_job] {
              job_id: 2
              source_uid: 10001
              state: JOB_STATE_FINISHED
            }
          }
        }
        packet {
          timestamp: 8000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 1
            categories: "jobscheduler"
            name: "com.example.app/.LegacyJobService"
            [com.android.internal.FrameworksBaseTrackEvent.job_scheduler_job] {
              job_id: 3
              source_uid: 10001
              state: JOB_STATE_FINISHED
            }
          }
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.job_scheduler_states_track_events;
        SELECT
          job_id,
          ts,
          dur,
          job_start_latency_ms,
          pending_queue_wait_ms,
          outside_pending_queue_ms
        FROM android_job_scheduler_states_track_events
        ORDER BY job_id;
      """,
        out=Csv("""
        "job_id","ts","dur","job_start_latency_ms","pending_queue_wait_ms","outside_pending_queue_ms"
        1,2000000000,4000000000,4000,1700,300
        2,3000000000,4000000000,500,-1,-1
        3,4000000000,4000000000,2000,"[NULL]","[NULL]"
      """))

  def test_android_job_scheduler_pending_reasons_ordering(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000000000
          trusted_packet_sequence_id: 1
          sequence_flags: 1
          process_descriptor {
            pid: 1000
            process_name: "system_server"
          }
        }
        packet {
          timestamp: 1000000000
          trusted_packet_sequence_id: 1
          thread_descriptor {
            pid: 1000
            tid: 1001
            thread_name: "JobScheduler"
          }
        }
        packet {
          timestamp: 1000000000
          trusted_packet_sequence_id: 1
          track_descriptor {
            uuid: 1
            name: "JobScheduler"
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          interned_data {
            [com.android.internal.FrameworksBaseInternedData.android_job_name] {
              iid: 1
              name: "com.example.app/com.example.app.OrderingJobService#1"
            }
          }
        }
        packet {
          timestamp: 5000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_BEGIN
            track_uuid: 1
            categories: "jobscheduler"
            name: "JobSchedulerStateEvent"
            [com.android.internal.FrameworksBaseTrackEvent.job_scheduler_job] {
              job_id: 1
              source_uid: 10001
              state: JOB_STATE_STARTED
              job_name_iid: 1
              pending_reasons: PENDING_JOB_REASON_QUOTA
              pending_reasons: PENDING_JOB_REASON_CONSTRAINT_CHARGING
              pending_reasons: PENDING_JOB_REASON_APP_STANDBY
              pending_durations_ms: 1000
              pending_durations_ms: 2000
              pending_durations_ms: 3000
            }
          }
        }
        packet {
          timestamp: 7000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_END
            track_uuid: 1
          }
        }
        packet {
          timestamp: 8000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_BEGIN
            track_uuid: 1
            categories: "jobscheduler"
            name: "JobSchedulerStateEvent"
            [com.android.internal.FrameworksBaseTrackEvent.job_scheduler_job] {
              job_id: 1
              source_uid: 10001
              state: JOB_STATE_FINISHED
              internal_stop_reason: INTERNAL_STOP_REASON_SUCCESSFUL_FINISH
              public_stop_reason: STOP_REASON_UNDEFINED
              job_name_iid: 1
            }
          }
        }
        packet {
          timestamp: 9000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_END
            track_uuid: 1
          }
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.job_scheduler_states_track_events;
        SELECT
          s.ts,
          s.job_name,
          r.reason_index,
          r.pending_reason,
          r.pending_duration_ms
        FROM android_job_scheduler_states_track_events s
        JOIN android_job_scheduler_pending_reasons_track_events r
          USING (slice_id)
        ORDER BY r.reason_index;
      """,
        out=Csv("""
        "ts","job_name","reason_index","pending_reason","pending_duration_ms"
        5000000000,"com.example.app/com.example.app.OrderingJobService#1",0,"PENDING_JOB_REASON_QUOTA",1000
        5000000000,"com.example.app/com.example.app.OrderingJobService#1",1,"PENDING_JOB_REASON_CONSTRAINT_CHARGING",2000
        5000000000,"com.example.app/com.example.app.OrderingJobService#1",2,"PENDING_JOB_REASON_APP_STANDBY",3000
      """))

  def test_android_job_scheduler_pending_reasons_missing_duration(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000000000
          trusted_packet_sequence_id: 1
          sequence_flags: 1
          process_descriptor {
            pid: 1000
            process_name: "system_server"
          }
        }
        packet {
          timestamp: 1000000000
          trusted_packet_sequence_id: 1
          thread_descriptor {
            pid: 1000
            tid: 1001
            thread_name: "JobScheduler"
          }
        }
        packet {
          timestamp: 1000000000
          trusted_packet_sequence_id: 1
          track_descriptor {
            uuid: 1
            name: "JobScheduler"
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          interned_data {
            [com.android.internal.FrameworksBaseInternedData.android_job_name] {
              iid: 1
              name: "com.example.app/com.example.app.MissingDurJobService#2"
            }
          }
        }
        packet {
          timestamp: 5000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_BEGIN
            track_uuid: 1
            categories: "jobscheduler"
            name: "JobSchedulerStateEvent"
            [com.android.internal.FrameworksBaseTrackEvent.job_scheduler_job] {
              job_id: 2
              source_uid: 10001
              state: JOB_STATE_STARTED
              job_name_iid: 1
              pending_reasons: PENDING_JOB_REASON_CONSTRAINT_CHARGING
              pending_reasons: PENDING_JOB_REASON_CONSTRAINT_BATTERY_NOT_LOW
              pending_durations_ms: 1200
            }
          }
        }
        packet {
          timestamp: 7000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_END
            track_uuid: 1
          }
        }
        packet {
          timestamp: 8000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_BEGIN
            track_uuid: 1
            categories: "jobscheduler"
            name: "JobSchedulerStateEvent"
            [com.android.internal.FrameworksBaseTrackEvent.job_scheduler_job] {
              job_id: 2
              source_uid: 10001
              state: JOB_STATE_FINISHED
              internal_stop_reason: INTERNAL_STOP_REASON_SUCCESSFUL_FINISH
              public_stop_reason: STOP_REASON_UNDEFINED
              job_name_iid: 1
            }
          }
        }
        packet {
          timestamp: 9000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_END
            track_uuid: 1
          }
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.job_scheduler_states_track_events;
        SELECT
          s.ts,
          s.job_name,
          r.reason_index,
          r.pending_reason,
          r.pending_duration_ms
        FROM android_job_scheduler_states_track_events s
        JOIN android_job_scheduler_pending_reasons_track_events r
          USING (slice_id)
        ORDER BY r.reason_index;
      """,
        out=Csv("""
        "ts","job_name","reason_index","pending_reason","pending_duration_ms"
        5000000000,"com.example.app/com.example.app.MissingDurJobService#2",0,"PENDING_JOB_REASON_CONSTRAINT_CHARGING",1200
        5000000000,"com.example.app/com.example.app.MissingDurJobService#2",1,"PENDING_JOB_REASON_CONSTRAINT_BATTERY_NOT_LOW","[NULL]"
      """))

  def test_android_job_scheduler_pending_reasons_unknown_enum(self):
    # Binary trace contains an unknown pending_reasons enum value (999) with duration 500ms.
    # We use a Zip archive with raw protobuf bytes because python's protobuf text format
    # parser rejects unknown enum values.
    trace_bytes = bytes([
        10, 31, 64, 128, 148, 235, 220, 3, 80, 1, 104, 1, 218, 2, 18, 8, 232, 7,
        50, 13, 115, 121, 115, 116, 101, 109, 95, 115, 101, 114, 118, 101, 114,
        10, 33, 64, 128, 148, 235, 220, 3, 80, 1, 104, 2, 226, 2, 20, 8, 232, 7,
        16, 233, 7, 42, 12, 74, 111, 98, 83, 99, 104, 101, 100, 117, 108, 101,
        114, 10, 29, 64, 128, 148, 235, 220, 3, 80, 1, 104, 2, 226, 3, 16, 8, 1,
        18, 12, 74, 111, 98, 83, 99, 104, 101, 100, 117, 108, 101, 114, 10, 74,
        64, 128, 148, 235, 220, 3, 80, 1, 98, 62, 226, 2, 59, 8, 1, 18, 55, 99,
        111, 109, 46, 101, 120, 97, 109, 112, 108, 101, 46, 97, 112, 112, 47,
        99, 111, 109, 46, 101, 120, 97, 109, 112, 108, 101, 46, 97, 112, 112,
        46, 85, 110, 107, 110, 111, 119, 110, 69, 110, 117, 109, 74, 111, 98,
        83, 101, 114, 118, 105, 99, 101, 35, 51, 104, 2, 10, 59, 64, 128, 228,
        151, 208, 18, 80, 1, 90, 47, 72, 1, 80, 1, 88, 1, 178, 1, 12, 106, 111,
        98, 115, 99, 104, 101, 100, 117, 108, 101, 114, 178, 125, 23, 8, 3, 16,
        145, 78, 32, 1, 40, 7, 56, 172, 2, 168, 1, 1, 176, 1, 231, 7, 184, 1,
        244, 3, 104, 2, 10, 52, 64, 128, 248, 130, 173, 22, 80, 1, 90, 40, 72,
        1, 80, 1, 88, 1, 178, 1, 12, 106, 111, 98, 115, 99, 104, 101, 100, 117,
        108, 101, 114, 178, 125, 16, 8, 3, 16, 145, 78, 32, 4, 144, 1, 10, 152,
        1, 0, 168, 1, 1, 104, 2, 10, 16, 64, 128, 140, 238, 137, 26, 80, 1, 90,
        4, 72, 2, 88, 1, 104, 2
    ])
    return DiffTestBlueprint(
        trace=Zip({'trace.pftrace': trace_bytes}),
        query="""
        INCLUDE PERFETTO MODULE android.job_scheduler_states_track_events;
        SELECT
          s.ts,
          s.job_name,
          r.reason_index,
          r.pending_reason,
          r.pending_duration_ms
        FROM android_job_scheduler_states_track_events s
        JOIN android_job_scheduler_pending_reasons_track_events r
          USING (slice_id)
        ORDER BY r.reason_index;
      """,
        out=Csv("""
        "ts","job_name","reason_index","pending_reason","pending_duration_ms"
        5000000000,"com.example.app/com.example.app.UnknownEnumJobService#3",0,"999",500
      """))

  def test_android_job_scheduler_no_pending_reasons(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000000000
          trusted_packet_sequence_id: 1
          sequence_flags: 1
          process_descriptor {
            pid: 1000
            process_name: "system_server"
          }
        }
        packet {
          timestamp: 1000000000
          trusted_packet_sequence_id: 1
          thread_descriptor {
            pid: 1000
            tid: 1001
            thread_name: "JobScheduler"
          }
        }
        packet {
          timestamp: 1000000000
          trusted_packet_sequence_id: 1
          track_descriptor {
            uuid: 1
            name: "JobScheduler"
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          interned_data {
            [com.android.internal.FrameworksBaseInternedData.android_job_name] {
              iid: 1
              name: "com.example.app/com.example.app.NoPendingReasonsJobService#4"
            }
          }
        }
        packet {
          timestamp: 5000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_BEGIN
            track_uuid: 1
            categories: "jobscheduler"
            name: "JobSchedulerStateEvent"
            [com.android.internal.FrameworksBaseTrackEvent.job_scheduler_job] {
              job_id: 4
              source_uid: 10001
              state: JOB_STATE_STARTED
              job_name_iid: 1
            }
          }
        }
        packet {
          timestamp: 7000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_END
            track_uuid: 1
          }
        }
        packet {
          timestamp: 8000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_BEGIN
            track_uuid: 1
            categories: "jobscheduler"
            name: "JobSchedulerStateEvent"
            [com.android.internal.FrameworksBaseTrackEvent.job_scheduler_job] {
              job_id: 4
              source_uid: 10001
              state: JOB_STATE_FINISHED
              internal_stop_reason: INTERNAL_STOP_REASON_SUCCESSFUL_FINISH
              public_stop_reason: STOP_REASON_UNDEFINED
              job_name_iid: 1
            }
          }
        }
        packet {
          timestamp: 9000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_END
            track_uuid: 1
          }
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.job_scheduler_states_track_events;
        SELECT
          s.ts,
          s.job_name,
          r.reason_index,
          r.pending_reason,
          r.pending_duration_ms
        FROM android_job_scheduler_states_track_events s
        LEFT JOIN android_job_scheduler_pending_reasons_track_events r
          USING (slice_id);
      """,
        out=Csv("""
        "ts","job_name","reason_index","pending_reason","pending_duration_ms"
        5000000000,"com.example.app/com.example.app.NoPendingReasonsJobService#4","[NULL]","[NULL]","[NULL]"
      """))

  def test_android_job_scheduler_extract_functions(self):
    return DiffTestBlueprint(
        trace=TextProto(""),
        query="""
        INCLUDE PERFETTO MODULE android.job_scheduler_states_track_events;
        WITH test_cases(raw_job_name) AS (
          VALUES
            -- 1. Trace tag + Namespace + Class format
            ('#sync_worker#@BACKUP_NAMESPACE@com.example.app/com.example.app.BackupService'),
            -- 2. Trace tag + Tagged package format
            ('#download_task#DownloadManager:com.example.downloader'),
            -- 3. Trace tag only + Class format
            ('#cleanup#com.example.app/com.example.app.CleanupJobService'),
            -- 4. Namespace first + Trace tag + Tagged package with slash in tag
            ('@SYNC_NAMESPACE@#updater#com.example.contacts/com.example.podio:com.example.android'),
            -- 5. Standard package/class with trailing #job_id (no tags)
            ('com.example.app/com.example.app.SyncJobService#123'),
            -- 6. System component format without tags
            ('android/com.android.server.PruneInstantAppsJobService')
        )
        SELECT
          raw_job_name,
          _android_js_extract_trace_tag(raw_job_name) AS trace_tag,
          _android_js_extract_job_namespace(raw_job_name) AS job_namespace,
          _android_js_extract_package_name(raw_job_name) AS package_name
        FROM test_cases;
      """,
        out=Csv("""
        "raw_job_name","trace_tag","job_namespace","package_name"
        "#sync_worker#@BACKUP_NAMESPACE@com.example.app/com.example.app.BackupService","sync_worker","BACKUP_NAMESPACE","com.example.app"
        "#download_task#DownloadManager:com.example.downloader","download_task","","com.example.downloader"
        "#cleanup#com.example.app/com.example.app.CleanupJobService","cleanup","","com.example.app"
        "@SYNC_NAMESPACE@#updater#com.example.contacts/com.example.podio:com.example.android","updater","SYNC_NAMESPACE","com.example.android"
        "com.example.app/com.example.app.SyncJobService#123","","","com.example.app"
        "android/com.android.server.PruneInstantAppsJobService","","","android"
      """))

  def test_android_job_scheduler_states_resilience_and_reschedule(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000000000
          trusted_packet_sequence_id: 1
          sequence_flags: 1
          process_descriptor {
            pid: 1000
            process_name: "system_server"
          }
        }
        packet {
          timestamp: 1000000000
          trusted_packet_sequence_id: 1
          track_descriptor {
            uuid: 1
            name: "JobScheduler"
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          interned_data {
            [com.android.internal.FrameworksBaseInternedData.android_job_name] {
              iid: 1
              name: "com.example.app/com.example.app.Job101#101"
            }
            [com.android.internal.FrameworksBaseInternedData.android_job_name] {
              iid: 2
              name: "com.example.app/com.example.app.Job102#102"
            }
            [com.android.internal.FrameworksBaseInternedData.android_job_name] {
              iid: 3
              name: "com.example.app/com.example.app.Job103#103"
            }
          }
        }
        # Job 101: SCHEDULED -> STARTED -> [LOST FINISHED] -> (recycled) SCHEDULED
        packet {
          timestamp: 2000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_BEGIN
            track_uuid: 1
            categories: "jobscheduler"
            name: "JobSchedulerStateEvent"
            [com.android.internal.FrameworksBaseTrackEvent.job_scheduler_job] {
              job_id: 101
              source_uid: 10001
              state: JOB_STATE_SCHEDULED
              job_name_iid: 1
            }
          }
        }
        packet {
          timestamp: 5000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_BEGIN
            track_uuid: 1
            categories: "jobscheduler"
            name: "JobSchedulerStateEvent"
            [com.android.internal.FrameworksBaseTrackEvent.job_scheduler_job] {
              job_id: 101
              source_uid: 10001
              state: JOB_STATE_STARTED
              job_name_iid: 1
            }
          }
        }
        # Recycled Job 101 SCHEDULED hours later (simulated at 20s)
        packet {
          timestamp: 20000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_BEGIN
            track_uuid: 1
            categories: "jobscheduler"
            name: "JobSchedulerStateEvent"
            [com.android.internal.FrameworksBaseTrackEvent.job_scheduler_job] {
              job_id: 101
              source_uid: 10001
              state: JOB_STATE_SCHEDULED
              job_name_iid: 1
            }
          }
        }
        # Job 102: Rescheduled job (num_previous_attempts > 0) -> FINISHED
        packet {
          timestamp: 6000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_BEGIN
            track_uuid: 1
            categories: "jobscheduler"
            name: "JobSchedulerStateEvent"
            [com.android.internal.FrameworksBaseTrackEvent.job_scheduler_job] {
              job_id: 102
              source_uid: 10001
              state: JOB_STATE_STARTED
              num_previous_attempts: 2
              job_name_iid: 2
            }
          }
        }
        packet {
          timestamp: 9000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_BEGIN
            track_uuid: 1
            categories: "jobscheduler"
            name: "JobSchedulerStateEvent"
            [com.android.internal.FrameworksBaseTrackEvent.job_scheduler_job] {
              job_id: 102
              source_uid: 10001
              state: JOB_STATE_FINISHED
              internal_stop_reason: INTERNAL_STOP_REASON_SUCCESSFUL_FINISH
              job_name_iid: 2
            }
          }
        }
        # Job 103: STARTED -> CANCELLED -> SCHEDULED -> STARTED -> FINISHED
        packet {
          timestamp: 7000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_BEGIN
            track_uuid: 1
            categories: "jobscheduler"
            name: "JobSchedulerStateEvent"
            [com.android.internal.FrameworksBaseTrackEvent.job_scheduler_job] {
              job_id: 103
              source_uid: 10001
              state: JOB_STATE_STARTED
              job_name_iid: 3
            }
          }
        }
        packet {
          timestamp: 10000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_BEGIN
            track_uuid: 1
            categories: "jobscheduler"
            name: "JobSchedulerStateEvent"
            [com.android.internal.FrameworksBaseTrackEvent.job_scheduler_job] {
              job_id: 103
              source_uid: 10001
              state: JOB_STATE_CANCELLED
              internal_stop_reason: INTERNAL_STOP_REASON_CANCELLED
              job_name_iid: 3
            }
          }
        }
        packet {
          timestamp: 13000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_BEGIN
            track_uuid: 1
            categories: "jobscheduler"
            name: "JobSchedulerStateEvent"
            [com.android.internal.FrameworksBaseTrackEvent.job_scheduler_job] {
              job_id: 103
              source_uid: 10001
              state: JOB_STATE_STARTED
              num_previous_attempts: 0
              job_name_iid: 3
            }
          }
        }
        packet {
          timestamp: 16000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_BEGIN
            track_uuid: 1
            categories: "jobscheduler"
            name: "JobSchedulerStateEvent"
            [com.android.internal.FrameworksBaseTrackEvent.job_scheduler_job] {
              job_id: 103
              source_uid: 10001
              state: JOB_STATE_FINISHED
              internal_stop_reason: INTERNAL_STOP_REASON_SUCCESSFUL_FINISH
              job_name_iid: 3
            }
          }
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.job_scheduler_states_track_events;
        SELECT
          job_id,
          ts,
          dur,
          is_rescheduled,
          num_previous_attempts,
          internal_stop_reason
        FROM android_job_scheduler_states_track_events
        ORDER BY ts;
      """,
        out=Csv("""
        "job_id","ts","dur","is_rescheduled","num_previous_attempts","internal_stop_reason"
        102,6000000000,3000000000,1,2,"INTERNAL_STOP_REASON_SUCCESSFUL_FINISH"
        103,13000000000,3000000000,0,0,"INTERNAL_STOP_REASON_SUCCESSFUL_FINISH"
      """))

  def test_android_job_scheduler_pending_reasons_track_events(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000000000
          trusted_packet_sequence_id: 1
          sequence_flags: 1
          process_descriptor {
            pid: 1000
            process_name: "system_server"
          }
        }
        packet {
          timestamp: 1000000000
          trusted_packet_sequence_id: 1
          thread_descriptor {
            pid: 1000
            tid: 1001
            thread_name: "JobScheduler"
          }
        }
        packet {
          timestamp: 1000000000
          trusted_packet_sequence_id: 1
          track_descriptor {
            uuid: 1
            name: "JobScheduler"
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          interned_data {
            [com.android.internal.FrameworksBaseInternedData.android_job_name] {
              iid: 1
              name: "#sync_tag#@SYNC_NAMESPACE@com.example.app/com.example.app.SyncJobService#101"
            }
          }
        }
        packet {
          timestamp: 5000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_BEGIN
            track_uuid: 1
            categories: "jobscheduler"
            name: "JobSchedulerStateEvent"
            [com.android.internal.FrameworksBaseTrackEvent.job_scheduler_job] {
              job_id: 101
              source_uid: 10001
              state: JOB_STATE_STARTED
              standby_bucket: STANDBY_BUCKET_ACTIVE
              job_name_iid: 1
              pending_reasons: PENDING_JOB_REASON_CONSTRAINT_CHARGING
              pending_reasons: PENDING_JOB_REASON_CONSTRAINT_DEVICE_IDLE
              pending_durations_ms: 1500
              pending_durations_ms: 4200
            }
          }
        }
        packet {
          timestamp: 6000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_END
            track_uuid: 1
          }
        }
        packet {
          timestamp: 6500000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_BEGIN
            track_uuid: 1
            categories: "jobscheduler"
            name: "JobSchedulerStateEvent"
            [com.android.internal.FrameworksBaseTrackEvent.job_scheduler_job] {
              job_id: 101
              source_uid: 10001
              state: JOB_STATE_FINISHED
              internal_stop_reason: INTERNAL_STOP_REASON_SUCCESSFUL_FINISH
              job_name_iid: 1
            }
          }
        }
        packet {
          timestamp: 6600000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_END
            track_uuid: 1
          }
        }
        packet {
          timestamp: 7000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_BEGIN
            track_uuid: 1
            categories: "jobscheduler"
            name: "JobSchedulerStateEvent"
            [com.android.internal.FrameworksBaseTrackEvent.job_scheduler_job] {
              job_id: 102
              source_uid: 10001
              state: JOB_STATE_CANCELLED
              internal_stop_reason: INTERNAL_STOP_REASON_CANCELLED
              public_stop_reason: STOP_REASON_CANCELLED_BY_APP
              job_name_iid: 1
              pending_reasons: PENDING_JOB_REASON_BACKGROUND_RESTRICTION
              pending_durations_ms: 3000
            }
          }
        }
        packet {
          timestamp: 8000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_END
            track_uuid: 1
          }
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.job_scheduler_states_track_events;
        SELECT
          s.ts,
          s.job_name,
          s.package_name,
          s.job_namespace,
          s.filtered_trace_tag,
          s.job_id,
          s.uid,
          r.reason_index,
          r.pending_reason,
          r.pending_duration_ms
        FROM android_job_scheduler_states_track_events AS s
        JOIN android_job_scheduler_pending_reasons_track_events AS r
          ON s.slice_id = r.slice_id
        ORDER BY s.job_id, r.reason_index;
      """,
        out=Csv("""
        "ts","job_name","package_name","job_namespace","filtered_trace_tag","job_id","uid","reason_index","pending_reason","pending_duration_ms"
        5000000000,"#sync_tag#@SYNC_NAMESPACE@com.example.app/com.example.app.SyncJobService#101","com.example.app","SYNC_NAMESPACE","sync_tag",101,10001,0,"PENDING_JOB_REASON_CONSTRAINT_CHARGING",1500
        5000000000,"#sync_tag#@SYNC_NAMESPACE@com.example.app/com.example.app.SyncJobService#101","com.example.app","SYNC_NAMESPACE","sync_tag",101,10001,1,"PENDING_JOB_REASON_CONSTRAINT_DEVICE_IDLE",4200
      """))

  def test_android_job_scheduler_pending_reasons_raw_view(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000000000
          trusted_packet_sequence_id: 1
          sequence_flags: 1
          process_descriptor {
            pid: 1000
            process_name: "system_server"
          }
        }
        packet {
          timestamp: 2000000000
          trusted_packet_sequence_id: 1
          thread_descriptor {
            pid: 1000
            tid: 1001
            thread_name: "JobScheduler"
          }
        }
        packet {
          timestamp: 3000000000
          trusted_packet_sequence_id: 1
          track_descriptor {
            uuid: 1
            parent_uuid: 0
            thread {
              pid: 1000
              tid: 1001
            }
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          interned_data {
            [com.android.internal.FrameworksBaseInternedData.android_job_name] {
              iid: 1
              name: "#sync_tag#@SYNC_NAMESPACE@com.example.app/com.example.app.SyncJobService#101"
            }
          }
        }
        packet {
          timestamp: 5000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_BEGIN
            track_uuid: 1
            categories: "jobscheduler"
            name: "JobSchedulerStateEvent"
            [com.android.internal.FrameworksBaseTrackEvent.job_scheduler_job] {
              job_id: 101
              source_uid: 10001
              state: JOB_STATE_STARTED
              job_name_iid: 1
              pending_reasons: PENDING_JOB_REASON_CONSTRAINT_CHARGING
              pending_durations_ms: 1500
            }
          }
        }
        packet {
          timestamp: 6000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_END
            track_uuid: 1
          }
        }
        packet {
          timestamp: 7000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_BEGIN
            track_uuid: 1
            categories: "jobscheduler"
            name: "JobSchedulerStateEvent"
            [com.android.internal.FrameworksBaseTrackEvent.job_scheduler_job] {
              job_id: 102
              source_uid: 10001
              state: JOB_STATE_CANCELLED
              job_name_iid: 1
              pending_reasons: PENDING_JOB_REASON_BACKGROUND_RESTRICTION
              pending_durations_ms: 3000
            }
          }
        }
        packet {
          timestamp: 8000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_END
            track_uuid: 1
          }
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.job_scheduler_states_track_events;
        SELECT
          r.reason_index,
          r.pending_reason,
          r.pending_duration_ms
        FROM android_job_scheduler_pending_reasons_track_events AS r
        ORDER BY r.pending_duration_ms;
      """,
        out=Csv("""
        "reason_index","pending_reason","pending_duration_ms"
        0,"PENDING_JOB_REASON_CONSTRAINT_CHARGING",1500
        0,"PENDING_JOB_REASON_BACKGROUND_RESTRICTION",3000
      """))

  def test_android_job_scheduler_pending_reasons_aggregations(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000000000
          trusted_packet_sequence_id: 1
          sequence_flags: 1
          process_descriptor {
            pid: 1000
            process_name: "system_server"
          }
        }
        packet {
          timestamp: 1000000000
          trusted_packet_sequence_id: 1
          track_descriptor {
            uuid: 1
            name: "JobScheduler"
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          interned_data {
            [com.android.internal.FrameworksBaseInternedData.android_job_name] {
              iid: 1
              name: "com.example.app/com.example.app.SyncJobService#101"
            }
            [com.android.internal.FrameworksBaseInternedData.android_job_name] {
              iid: 2
              name: "com.example.other/com.example.other.BackupService#102"
            }
          }
        }
        packet {
          timestamp: 2000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_BEGIN
            track_uuid: 1
            categories: "jobscheduler"
            name: "JobSchedulerStateEvent"
            [com.android.internal.FrameworksBaseTrackEvent.job_scheduler_job] {
              job_id: 101
              source_uid: 10001
              state: JOB_STATE_STARTED
              job_name_iid: 1
              pending_reasons: PENDING_JOB_REASON_CONSTRAINT_CHARGING
              pending_durations_ms: 1000
            }
          }
        }
        packet {
          timestamp: 3000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_END
            track_uuid: 1
          }
        }
        packet {
          timestamp: 4000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_BEGIN
            track_uuid: 1
            categories: "jobscheduler"
            name: "JobSchedulerStateEvent"
            [com.android.internal.FrameworksBaseTrackEvent.job_scheduler_job] {
              job_id: 102
              source_uid: 10002
              state: JOB_STATE_STARTED
              job_name_iid: 2
              pending_reasons: PENDING_JOB_REASON_CONSTRAINT_CHARGING
              pending_reasons: PENDING_JOB_REASON_QUOTA
              pending_durations_ms: 2500
              pending_durations_ms: 5000
            }
          }
        }
        packet {
          timestamp: 5000000000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_SLICE_END
            track_uuid: 1
          }
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.job_scheduler_states_track_events;
        SELECT
          pending_reason,
          COUNT() AS count,
          SUM(pending_duration_ms) AS total_duration_ms
        FROM android_job_scheduler_pending_reasons_track_events
        GROUP BY pending_reason
        ORDER BY pending_reason;
      """,
        out=Csv("""
        "pending_reason","count","total_duration_ms"
        "PENDING_JOB_REASON_CONSTRAINT_CHARGING",2,3500
        "PENDING_JOB_REASON_QUOTA",1,5000
      """))

  def test_android_kernel_wakelocks(self):
    return DiffTestBlueprint(
        trace=Path('android_kernel_wakelocks.textproto'),
        query="""
          INCLUDE PERFETTO MODULE android.kernel_wakelocks;

          SELECT *
          FROM android_kernel_wakelocks;
        """,
        out=Csv("""
"ts","dur","awake_dur","name","type","held_dur","held_ratio"
100000000000,5000000000,5000000000,"kernel_wakelock_1","kernel",1000000,0.000200
100000000000,5000000000,5000000000,"kernel_wakelock_3","kernel",3000000,0.000600
100000000000,5000000000,5000000000,"native_wakelock_2","native",2000000,0.000400
105000000000,5000000000,2000000000,"kernel_wakelock_1","kernel",10000000,0.005000
105000000000,10000000000,7000000000,"kernel_wakelock_3","kernel",0,0.000000
105000000000,10000000000,7000000000,"native_wakelock_2","native",0,0.000000
110000000000,5000000000,5000000000,"kernel_wakelock_1","kernel",10000000,0.002000
115000000000,5000000000,5000000000,"kernel_wakelock_1","kernel",100000000,0.020000
115000000000,5000000000,5000000000,"kernel_wakelock_3","kernel",300000000,0.060000
115000000000,5000000000,5000000000,"native_wakelock_2","native",200000000,0.040000
        """))

  def test_android_device_name_multi_machine(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          system_info {
            utsname {
              sysname: "Linux"
              release: "5.10.0-android12"
              version: "#1 SMP PREEMPT"
              machine: "aarch64"
            }
            android_build_fingerprint: "google/oriole/oriole:14/AP1A.240405.002/11487190:user/release-keys"
            num_cpus: 8
          }
          trusted_uid: 158158
          trusted_packet_sequence_id: 1
        }
        packet {
          system_info {
            utsname {
              sysname: "Linux"
              release: "5.10.0-android12"
              version: "#1 SMP PREEMPT"
              machine: "aarch64"
            }
            android_build_fingerprint: "google/raven/raven:14/AP1A.240405.002/11487190:user/release-keys"
            num_cpus: 8
          }
          machine_id: 1001
          trusted_uid: 158158
          trusted_packet_sequence_id: 2
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.device;
        SELECT name, machine_id FROM android_device_name ORDER BY name;
        """,
        out=Csv("""
        "name","machine_id"
        "oriole",0
        "raven",1
        """))

  def test_android_suspend_state_multi_machine(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          ftrace_events {
            cpu: 0
            event {
              timestamp: 100000000000
              pid: 1
              suspend_resume_minimal {
                start: 1
              }
            }
            event {
              timestamp: 103000000000
              pid: 1
              suspend_resume_minimal {
                start: 0
              }
            }
          }
          trusted_uid: 9999
          trusted_packet_sequence_id: 1
        }
        packet {
          ftrace_events {
            cpu: 0
            event {
              timestamp: 106000000000
              pid: 1
              suspend_resume_minimal {
                start: 1
              }
            }
            event {
              timestamp: 109000000000
              pid: 1
              suspend_resume_minimal {
                start: 0
              }
            }
          }
          machine_id: 1001
          trusted_uid: 9999
          trusted_packet_sequence_id: 2
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.suspend;
        SELECT ts, dur, power_state, machine_id FROM android_suspend_state ORDER BY machine_id, ts;
        """,
        out=Csv("""
        "ts","dur","power_state","machine_id"
          100000000000,3000000000,"suspended",0
          103000000000,6000000000,"awake",0
          100000000000,6000000000,"awake",1
          106000000000,3000000000,"suspended",1
          """))

  def test_android_suspend_state_one_machine_no_events(self):
    # Machine 0 has suspend events, machine 1 does not
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          ftrace_events {
            cpu: 0
            event {
              timestamp: 100000000000
              pid: 1
              suspend_resume_minimal {
                start: 1
              }
            }
            event {
              timestamp: 103000000000
              pid: 1
              suspend_resume_minimal {
                start: 0
              }
            }
          }
          trusted_uid: 9999
          trusted_packet_sequence_id: 1
        }
        packet {
          system_info {
            utsname {
              sysname: "Linux"
              release: "5.10.0-android12"
              version: "#1 SMP PREEMPT"
              machine: "aarch64"
            }
            android_build_fingerprint: "google/raven/raven:14/AP1A.240405.002/11487190:user/release-keys"
            num_cpus: 8
          }
          machine_id: 1001
          trusted_uid: 9999
          trusted_packet_sequence_id: 2
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.suspend;
        SELECT ts, dur, power_state, machine_id FROM android_suspend_state ORDER BY machine_id, ts;
        """,
        out=Csv("""
        "ts","dur","power_state","machine_id"
        100000000000,3000000000,"suspended",0
        """))

  def test_android_suspend_state_no_events(self):
    # Both machines have no suspend events, but have other trace events
    # to establish a timeline
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          ftrace_events {
            cpu: 0
            event {
              timestamp: 100000000000
              pid: 1
              print {
                buf: "some other event\n"
              }
            }
            event {
              timestamp: 105000000000
              pid: 1
              print {
                buf: "another event\n"
              }
            }
          }
          trusted_uid: 9999
          trusted_packet_sequence_id: 1
        }
        packet {
          ftrace_events {
            cpu: 0
            event {
              timestamp: 102000000000
              pid: 1
              print {
                buf: "event on machine 2\n"
              }
            }
            event {
              timestamp: 108000000000
              pid: 1
              print {
                buf: "another event on machine 2\n"
              }
            }
          }
          machine_id: 1001
          trusted_uid: 9999
          trusted_packet_sequence_id: 2
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.suspend;
        SELECT ts, dur, power_state, machine_id FROM android_suspend_state ORDER BY machine_id, ts;
        """,
        out=Csv("""
        "ts","dur","power_state","machine_id"
        100000000000,8000000000,"awake",0
        """))

  def test_android_suspend_state_unclosed_minimal(self):
    # An unclosed minimal suspend lasts until the trace end, unless a later
    # suspend follows it.
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          ftrace_events {
            cpu: 0
            event {
              timestamp: 100000000000
              pid: 1
              suspend_resume_minimal {
                start: 1
              }
            }
            event {
              timestamp: 103000000000
              pid: 1
              suspend_resume_minimal {
                start: 1
              }
            }
            event {
              timestamp: 105000000000
              pid: 1
              suspend_resume_minimal {
                start: 0
              }
            }
            event {
              timestamp: 108000000000
              pid: 1
              suspend_resume_minimal {
                start: 1
              }
            }
            event {
              timestamp: 110000000000
              pid: 1
              print {
                buf: "later event\n"
              }
            }
          }
          trusted_uid: 9999
          trusted_packet_sequence_id: 1
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.suspend;
        SELECT ts, dur, power_state, machine_id FROM android_suspend_state ORDER BY machine_id, ts;
        """,
        out=Csv("""
        "ts","dur","power_state","machine_id"
        100000000000,3000000000,"awake",0
        103000000000,2000000000,"suspended",0
        105000000000,3000000000,"awake",0
        108000000000,2000000000,"suspended",0
        """))

  def test_android_suspend_state_unclosed_latency(self):
    # Drop an unclosed latency suspend.
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          ftrace_events {
            cpu: 0
            event {
              timestamp: 100000000000
              pid: 1
              suspend_resume {
                action: "syscore_resume"
                val: 0
                start: 1
              }
            }
            event {
              timestamp: 102000000000
              pid: 1
              suspend_resume {
                action: "syscore_resume"
                val: 0
                start: 0
              }
            }
            event {
              timestamp: 104000000000
              pid: 1
              suspend_resume {
                action: "syscore_resume"
                val: 0
                start: 1
              }
            }
            event {
              timestamp: 110000000000
              pid: 1
              print {
                buf: "later event\n"
              }
            }
          }
          trusted_uid: 9999
          trusted_packet_sequence_id: 1
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.suspend;
        SELECT ts, dur, power_state, machine_id FROM android_suspend_state ORDER BY machine_id, ts;
        """,
        out=Csv("""
        "ts","dur","power_state","machine_id"
        100000000000,2000000000,"suspended",0
        102000000000,8000000000,"awake",0
        """))

  def test_android_redacted_startup_has_cold_startup_data(self):
    return DiffTestBlueprint(
        trace=DataPath('redacted-startup.pb'),
        query="""
        INCLUDE PERFETTO MODULE android.profiling_manager.startup;
        SELECT * FROM android_profiling_manager_cold_startup;
      """,
        out=Csv("""
        "ts","name","dur","startup_checkpoint"
        1883713423201,"app_startup_ttff",57720540,"TTFF"
        1883713423201,"app_startup_tti",39962036,"TTI"
      """))

  def test_android_package_lookup(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          packages_list {
            packages {
              name: "com.fake.package"
              uid: 10123
            }
          }
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.package_lookup;
        SELECT
          android_package_lookup(10123) as matching,
          android_package_lookup(1000) as system_pkg,
          android_package_lookup(12345) as no_package;
        """,
        out=Csv("""
        "matching","system_pkg","no_package"
        "com.fake.package","AID_SYSTEM_USER","uid=12345"
        """))

  def test_android_process_state_intervals(self):
    return DiffTestBlueprint(
        trace=Path('../../parser/android/android_process_state.textproto'),
        query="""
        INCLUDE PERFETTO MODULE android.process_state;
        SELECT
          ts,
          dur,
          pid,
          state,
          prev_state,
          prev_state_duration,
          state_rank,
          state_change_reason
        FROM _android_process_state_intervals
        ORDER BY pid, ts, state_rank;
        """,
        out=Csv("""
        "ts","dur","pid","state","prev_state","prev_state_duration","state_rank","state_change_reason"
        2000,-1,100,"TOP","[NULL]","[NULL]",2,"[NULL]"
        2000,0,200,"TOP","[NULL]","[NULL]",2,"[NULL]"
        2000,2000,200,"IMPORTANT_FOREGROUND","TOP",0,6,"OOM_ADJ_REASON_START_RECEIVER"
        4000,-1,200,"CACHED_ACTIVITY","IMPORTANT_FOREGROUND",2000,16,"OOM_ADJ_REASON_BIND_SERVICE"
        2000,-1,300,"PERSISTENT","[NULL]","[NULL]",0,"[NULL]"
        2000,-1,400,"FOREGROUND_SERVICE","[NULL]","[NULL]",4,"[NULL]"
        2000,0,500,"TOP","[NULL]","[NULL]",2,"[NULL]"
        2000,0,500,"BOUND_FOREGROUND_SERVICE","TOP",0,5,"OOM_ADJ_REASON_START_RECEIVER"
        2000,-1,500,"IMPORTANT_FOREGROUND","BOUND_FOREGROUND_SERVICE",0,6,"OOM_ADJ_REASON_BIND_SERVICE"
        """))

  def test_android_process_state_intervals_start_ts(self):
    return DiffTestBlueprint(
        trace=Path(
            '../../parser/android/android_process_state_start_ts.textproto'),
        query="""
        INCLUDE PERFETTO MODULE android.process_state;
        SELECT
          ts,
          dur,
          pid,
          state,
          prev_state,
          prev_state_duration,
          state_rank,
          state_change_reason
        FROM _android_process_state_intervals
        ORDER BY pid, ts, state_rank;
        """,
        out=Csv("""
        "ts","dur","pid","state","prev_state","prev_state_duration","state_rank","state_change_reason"
        1000,-1,100,"TOP","[NULL]","[NULL]",2,"[NULL]"
        1200,800,200,"TOP","[NULL]","[NULL]",2,"[NULL]"
        2000,1000,200,"IMPORTANT_FOREGROUND","TOP",800,6,"OOM_ADJ_REASON_START_RECEIVER"
        3000,-1,200,"CACHED_ACTIVITY","IMPORTANT_FOREGROUND",1000,16,"OOM_ADJ_REASON_BIND_SERVICE"
        1000,1000,300,"TOP","[NULL]","[NULL]",2,"[NULL]"
        2000,-1,300,"IMPORTANT_FOREGROUND","TOP",1000,6,"OOM_ADJ_REASON_START_RECEIVER"
        1000,-1,400,"FOREGROUND_SERVICE","[NULL]","[NULL]",4,"[NULL]"
        1500,-1,500,"RECEIVER","[NULL]","[NULL]",11,"[NULL]"
        1000,1000,600,"SERVICE","[NULL]","[NULL]",10,"[NULL]"
        2000,-1,600,"CACHED_EMPTY","SERVICE",1000,19,"OOM_ADJ_REASON_START_RECEIVER"
        1000,1000,700,"SERVICE","[NULL]","[NULL]",10,"[NULL]"
        2000,-1,700,"CACHED_EMPTY","SERVICE",1000,19,"OOM_ADJ_REASON_START_RECEIVER"
        1000,-1,800,"RECEIVER","[NULL]","[NULL]",11,"[NULL]"
        1000,-1,900,"RECEIVER","[NULL]","[NULL]",11,"[NULL]"
        1500,-1,1000,"RECEIVER","[NULL]","[NULL]",11,"[NULL]"
        2000,1000,1100,"TOP","[NULL]","[NULL]",2,"[NULL]"
        3000,-1,1100,"CACHED_EMPTY","TOP",1000,19,"OOM_ADJ_REASON_START_RECEIVER"
        2000,0,1200,"TOP","[NULL]","[NULL]",2,"[NULL]"
        2000,-1,1200,"CACHED_EMPTY","TOP",0,19,"OOM_ADJ_REASON_START_RECEIVER"
        """))

  def test_android_process_state_intervals_died(self):
    return DiffTestBlueprint(
        trace=Path('../../parser/android/android_process_state_died.textproto'),
        query="""
        INCLUDE PERFETTO MODULE android.process_state;
        SELECT
          ts,
          dur,
          pid,
          state,
          prev_state,
          prev_state_duration
        FROM _android_process_state_intervals
        ORDER BY pid, ts;
        """,
        out=Csv("""
        "ts","dur","pid","state","prev_state","prev_state_duration"
        500,1000,100,"TOP","[NULL]","[NULL]"
        1500,1001,100,"CACHED_EMPTY","TOP",1000
        2501,-1,100,"EXITED","CACHED_EMPTY",1001
        1000,2501,200,"FOREGROUND_SERVICE","[NULL]","[NULL]"
        3501,-1,200,"EXITED","FOREGROUND_SERVICE",2501
        500,3501,300,"SERVICE","[NULL]","[NULL]"
        4001,-1,300,"EXITED","SERVICE",3501
        700,1300,400,"SERVICE","[NULL]","[NULL]"
        2000,2501,400,"RECEIVER","SERVICE",1300
        4501,-1,400,"EXITED","RECEIVER",2501
        1300,-1,500,"CACHED_EMPTY","[NULL]","[NULL]"
        """))

  def test_android_process_state_intervals_public(self):
    return DiffTestBlueprint(
        trace=Path('../../parser/android/android_process_state.textproto'),
        query="""
        INCLUDE PERFETTO MODULE android.process_state;
        SELECT ts, dur, pid, process_name, state
        FROM android_process_state_intervals
        ORDER BY pid, ts, state;
        """,
        out=Csv("""
        "ts","dur","pid","process_name","state"
        2000,-1,100,"proc100","TOP"
        2000,2000,200,"proc200","IMPORTANT_FOREGROUND"
        2000,0,200,"proc200","TOP"
        4000,-1,200,"proc200","CACHED_ACTIVITY"
        2000,-1,300,"proc300","PERSISTENT"
        2000,-1,400,"proc400","FOREGROUND_SERVICE"
        2000,0,500,"proc500","BOUND_FOREGROUND_SERVICE"
        2000,-1,500,"proc500","IMPORTANT_FOREGROUND"
        2000,0,500,"proc500","TOP"
        """))

  def test_android_process_state_concurrency(self):
    return DiffTestBlueprint(
        trace=Path('../../parser/android/android_process_state.textproto'),
        query="""
        INCLUDE PERFETTO MODULE android.process_state;
        SELECT
          ts,
          dur,
          state,
          state_rank,
          concurrency
        FROM _android_process_state_concurrency
        ORDER BY state_rank, ts;
        """,
        out=Csv("""
        "ts","dur","state","state_rank","concurrency"
        2000,2000,"PERSISTENT",0,1
        2000,2000,"TOP",2,1
        2000,2000,"FOREGROUND_SERVICE",4,1
        2000,2000,"BOUND_FOREGROUND_SERVICE",5,0
        2000,2000,"IMPORTANT_FOREGROUND",6,2
        4000,0,"IMPORTANT_FOREGROUND",6,1
        4000,0,"CACHED_ACTIVITY",16,1
        """))

  def test_android_process_state_birth_death(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 500
          track_descriptor {
            uuid: 2
            thread {
              pid: 200
              tid: 200
              thread_name: "main"
            }
          }
        }
        packet {
          timestamp: 500
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 2
            name: "trace_begin"
          }
        }
        packet {
          timestamp: 1000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 2
            name: "process_start"
            [com.android.internal.FrameworksBaseTrackEvent.process_start_event] {
              pid: 200
              package_uid: 10002
            }
          }
        }
        packet {
          timestamp: 2000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 2
            name: "proc_state_change"
            [com.android.internal.FrameworksBaseTrackEvent.process_state_changed_event] {
              pid: 200
              uid: 10002
              prev_proc_state: PROCESS_STATE_NONEXISTENT
              cur_proc_state: PROCESS_STATE_CACHED_EMPTY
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
            track_uuid: 2
            name: "proc_state_change"
            [com.android.internal.FrameworksBaseTrackEvent.process_state_changed_event] {
              pid: 200
              uid: 10002
              prev_proc_state: PROCESS_STATE_CACHED_EMPTY
              cur_proc_state: PROCESS_STATE_RECEIVER
              reason: 4
              seq_id: 2
            }
          }
        }
        packet {
          timestamp: 5000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 2
            name: "binder_died"
            [com.android.internal.FrameworksBaseTrackEvent.binder_died_event] {
              uid: 10002
              pid: 200
              process_name: "com.example.app"
            }
          }
        }
        packet {
          timestamp: 10000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 2
            name: "end"
          }
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.process_state;
        SELECT
          ts,
          dur,
          pid,
          state,
          prev_state,
          prev_state_duration,
          state_rank,
          state_change_reason
        FROM _android_process_state_intervals
        ORDER BY ts, state_rank;
        """,
        out=Csv("""
        "ts","dur","pid","state","prev_state","prev_state_duration","state_rank","state_change_reason"
        1000,1000,200,"NONEXISTENT","[NULL]","[NULL]",20,"[NULL]"
        2000,1000,200,"CACHED_EMPTY","NONEXISTENT",1000,19,"OOM_ADJ_REASON_START_RECEIVER"
        3000,2000,200,"RECEIVER","CACHED_EMPTY",1000,11,"OOM_ADJ_REASON_BIND_SERVICE"
        5000,-1,200,"EXITED","RECEIVER",2000,21,"[NULL]"
        """))

  def test_android_process_capability_intervals(self):
    # pid 200: LOCATION|CAMERA (3) from its start, drops CAMERA (1), repeats
    # the same mask, regains CAMERA (3), dies. pid 300: gains MICROPHONE (4)
    # and stays alive.
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 500
          process_tree {
            processes { pid: 200 ppid: 1 cmdline: "app" }
            processes { pid: 300 ppid: 1 cmdline: "live" }
          }
        }
        packet {
          timestamp: 1000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            [com.android.internal.FrameworksBaseTrackEvent.process_start_event] {
              pid: 200
            }
          }
        }
        packet {
          timestamp: 2000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            [com.android.internal.FrameworksBaseTrackEvent.process_state_changed_event] {
              pid: 200 prev_capability_flags: 3 cur_capability_flags: 1
            }
          }
        }
        packet {
          timestamp: 2500
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            [com.android.internal.FrameworksBaseTrackEvent.process_state_changed_event] {
              pid: 200 prev_capability_flags: 1 cur_capability_flags: 1
            }
          }
        }
        packet {
          timestamp: 3000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            [com.android.internal.FrameworksBaseTrackEvent.process_state_changed_event] {
              pid: 200 prev_capability_flags: 1 cur_capability_flags: 3
            }
          }
        }
        packet {
          timestamp: 4000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            [com.android.internal.FrameworksBaseTrackEvent.process_state_changed_event] {
              pid: 300 prev_capability_flags: 0 cur_capability_flags: 4
            }
          }
        }
        packet {
          timestamp: 5000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            [com.android.internal.FrameworksBaseTrackEvent.binder_died_event] {
              pid: 200
            }
          }
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.process_state;
        SELECT
          'interval' AS kind,
          ts,
          dur,
          pid,
          capability AS label,
          0 AS count
        FROM _android_process_capability_intervals
        UNION ALL
        SELECT
          'count' AS kind,
          c.ts,
          0 AS dur,
          p.pid,
          '' AS label,
          c.count
        FROM _android_process_capability_count AS c
        JOIN process AS p USING (upid)
        ORDER BY kind DESC, pid, ts, label;
        """,
        out=Csv("""
        "kind","ts","dur","pid","label","count"
        "interval",1000,1000,200,"FOREGROUND_CAMERA",0
        "interval",1000,4000,200,"FOREGROUND_LOCATION",0
        "interval",3000,2000,200,"FOREGROUND_CAMERA",0
        "interval",4000,-1,300,"FOREGROUND_MICROPHONE",0
        "count",1000,0,200,"",2
        "count",2000,0,200,"",1
        "count",3000,0,200,"",2
        "count",4000,0,300,"",1
        """))

  def test_android_process_oom_scores(self):
    # pid 100: started before the trace (clamped to 1000), 0 -> 200 -> 900.
    # pid 200: starts at 1000 with INVALID_ADJ (-10000, dropped), 0 at 2500.
    # pid 300: starts at 1500, snapshot-only (-900) anchored at fw_start_ts.
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 500
          process_tree {
            processes { pid: 100 ppid: 1 cmdline: "app" process_start_from_boot: 100 }
            processes { pid: 200 ppid: 1 cmdline: "spawned" }
            processes { pid: 300 ppid: 1 cmdline: "sys" }
          }
        }
        packet {
          timestamp: 1000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            [com.android.internal.FrameworksBaseTrackEvent.process_start_event] {
              pid: 200
            }
          }
        }
        packet {
          timestamp: 1500
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            [com.android.internal.FrameworksBaseTrackEvent.process_start_event] {
              pid: 300
            }
          }
        }
        packet {
          timestamp: 2000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            [com.android.internal.FrameworksBaseTrackEvent.process_state_changed_event] {
              pid: 100 prev_oom_score: 0 cur_oom_score: 200
              reason: OOM_ADJ_REASON_START_SERVICE
            }
          }
        }
        packet {
          timestamp: 2500
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            [com.android.internal.FrameworksBaseTrackEvent.process_state_changed_event] {
              pid: 200 prev_oom_score: -10000 cur_oom_score: 0
            }
          }
        }
        packet {
          timestamp: 3000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            [com.android.internal.FrameworksBaseTrackEvent.process_state_changed_event] {
              pid: 100 prev_oom_score: 200 cur_oom_score: 900
              reason: OOM_ADJ_REASON_UNBIND_SERVICE
            }
          }
        }
        packet {
          timestamp: 4000
          [com.android.internal.FrameworksBaseTracePacket.android_process_state] {
            record { pid: 300 oom_score: -900 }
          }
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.process_state;
        SELECT o.ts, p.pid, o.oom_score, o.reason
        FROM _android_process_oom_scores AS o
        JOIN process AS p USING (upid);
        """,
        out=Csv("""
        "ts","pid","oom_score","reason"
        1000,100,0,"[NULL]"
        1500,300,-900,"[NULL]"
        2000,100,200,"OOM_ADJ_REASON_START_SERVICE"
        2500,200,0,"[NULL]"
        3000,100,900,"OOM_ADJ_REASON_UNBIND_SERVICE"
        """))

  def test_is_relevant_notifications_blocking_call(self):
    # Must keep the same slices as android_sysui_notifications_blocking_calls
    # (see test_android_sysui_notifications_blocking_calls).
    return DiffTestBlueprint(
        trace=Path(
            '../../metrics/android/android_sysui_notifications_blocking_calls_metric.py'
        ),
        query="""
        INCLUDE PERFETTO MODULE android.critical_blocking_calls;
        SELECT s.name, s.dur
        FROM slice AS s
        JOIN thread_track ON s.track_id = thread_track.id
        JOIN thread USING (utid)
        WHERE thread.is_main_thread
          AND _is_relevant_notifications_blocking_call(s.name, s.dur)
        ORDER BY s.name;
        """,
        out=Csv("""
        "name","dur"
        "ExpNotRow#onMeasure(BigTextStyle)",10000000
        "ExpNotRow#onMeasure(MessagingStyle)",10000000
        "ImageFloatingTextView#onMeasure",10000000
        "NotificationShadeWindowView#onMeasure",10000000
        "NotificationStackScrollLayout#onMeasure",10000000
        """))

  def test_android_fgs_state_intervals(self):
    return DiffTestBlueprint(
        trace=Path('../../parser/android/android_service_state.textproto'),
        query="""
        INCLUDE PERFETTO MODULE android.service_state;
        SELECT
          ts,
          dur,
          pid,
          uid,
          component_name,
          fgs_type,
          fgs_types,
          fgs_start_ts,
          is_initial
        FROM _android_fgs_state_intervals
        ORDER BY uid, component_name, ts;
        """,
        out=Csv("""
          "ts","dur","pid","uid","component_name","fgs_type","fgs_types","fgs_start_ts","is_initial"
          1000,1200,100,0,"com.example/.FgsRootZero",0,"[NULL]","[NULL]",1
          2200,-1,100,0,"com.example/.FgsRootZero",1,"DATA_SYNC","[NULL]",0
          2000,1000,100,10001,"com.example/.FgsNormal",1,"DATA_SYNC","[NULL]",0
          3000,2000,100,10001,"com.example/.FgsNormal",9,"DATA_SYNC, LOCATION",2000,0
          1200,2300,100,10001,"com.example/.FgsPreExistingStop",128,"MICROPHONE",1200,1
          1000,1500,200,10002,"com.example/.FgsPreExistingTypeChange",2,"MEDIA_PLAYBACK",500,1
          2500,-1,200,10002,"com.example/.FgsPreExistingTypeChange",64,"CAMERA",500,0
          1000,-1,600,10006,"com.example/.FgsSnapshotOnly",8,"LOCATION",400,1
          2000,2500,800,10008,"com.example/.FgsDyingHost",1,"DATA_SYNC","[NULL]",0
        """))

  def test_android_service_connection_intervals(self):
    return DiffTestBlueprint(
        trace=Path('../../parser/android/android_service_state.textproto'),
        query="""
        INCLUDE PERFETTO MODULE android.service_state;
        SELECT
          ts,
          dur,
          bind_id,
          bind_start_ts,
          host_pid,
          client_pid,
          component_name,
          bind_flags_32,
          bind_flags_32_to_64,
          bind_flags,
          service_dead,
          is_initial
        FROM _android_service_connection_intervals
        ORDER BY bind_id, ts;
        """,
        out=Csv("""
          "ts","dur","bind_id","bind_start_ts","host_pid","client_pid","component_name","bind_flags_32","bind_flags_32_to_64","bind_flags","service_dead","is_initial"
          2000,500,1,"[NULL]","[NULL]",300,"com.example/.BoundSvc",1,0,"AUTO_CREATE",0,0
          2500,500,1,"[NULL]",100,300,"com.example/.BoundSvc",1,0,"AUTO_CREATE",0,0
          3000,1000,1,"[NULL]",100,300,"com.example/.BoundSvc",65,4,"AUTO_CREATE, IMPORTANT, ALLOW_FREEZE",0,0
          4000,500,1,"[NULL]",100,300,"com.example/.BoundSvc",65,4,"AUTO_CREATE, IMPORTANT, ALLOW_FREEZE",1,0
          4500,1500,1,"[NULL]",500,300,"com.example/.BoundSvc",65,4,"AUTO_CREATE, IMPORTANT, ALLOW_FREEZE",0,0
          2100,1000,2,"[NULL]","[NULL]",300,"com.example/.ColdDieSvc",1,0,"AUTO_CREATE",0,0
          3100,1000,2,"[NULL]","[NULL]",300,"com.example/.ColdDieSvc",1,0,"AUTO_CREATE",1,0
          4100,-1,2,"[NULL]",500,300,"com.example/.ColdDieSvc",1,0,"AUTO_CREATE",0,0
          1000,2200,3,700,200,300,"com.example/.PreExistingBoundSvc",1,0,"AUTO_CREATE",0,1
          3200,-1,3,700,200,300,"com.example/.PreExistingBoundSvc",33,0,"AUTO_CREATE, WAIVE_PRIORITY",0,0
          1000,1800,4,"[NULL]",200,300,"com.example/.RemovedPreExistingSvc","[NULL]","[NULL]","[NULL]",0,1
          2800,1000,4,"[NULL]",200,300,"com.example/.RemovedPreExistingSvc","[NULL]","[NULL]","[NULL]",1,0
          1000,-1,5,600,600,300,"com.example/.FgsSnapshotOnly",1,0,"AUTO_CREATE",1,1
          1000,2400,6,800,100,300,"com.example/.PreExistingHostDiedSvc",1,0,"AUTO_CREATE",0,1
          3400,-1,6,800,100,300,"com.example/.PreExistingHostDiedSvc",1,0,"AUTO_CREATE",1,0
          2300,-1,7,"[NULL]","[NULL]",300,"com.example/.PendingHostSnap",1,0,"AUTO_CREATE",0,0
          2400,200,8,"[NULL]","[NULL]",300,"com.example/.UnknownHostPid",1,0,"AUTO_CREATE",0,0
          2600,-1,8,"[NULL]",100,300,"com.example/.UnknownHostPid",1,0,"AUTO_CREATE",0,0
          2000,2600,9,"[NULL]",200,801,"com.example/.ClientDeathSvc",1,0,"AUTO_CREATE",0,0
        """))

  def test_android_service_group_intervals(self):
    return DiffTestBlueprint(
        trace=Path('../../parser/android/android_service_state.textproto'),
        query="""
        INCLUDE PERFETTO MODULE android.service_state;
        SELECT
          g.ts,
          g.dur,
          g.pid,
          g.uid,
          g.component_name,
          g.connection_group,
          g.connection_importance,
          cp.pid AS caller_pid,
          g.caller_uid,
          g.is_initial
        FROM _android_service_group_intervals g
        LEFT JOIN process cp ON cp.upid = g.caller_upid
        ORDER BY g.uid, g.component_name, g.ts;
        """,
        out=Csv("""
          "ts","dur","pid","uid","component_name","connection_group","connection_importance","caller_pid","caller_uid","is_initial"
          1000,1200,400,10004,"com.example/.IsolatedSvc",1,10,"[NULL]","[NULL]",1
          2200,2800,400,10004,"com.example/.IsolatedSvc",2,20,300,10003,0
          1000,-1,700,10007,"com.example/.IsolatedSvc2",3,30,"[NULL]","[NULL]",1
          2000,2500,800,10008,"com.example/.IsolatedDyingHost",4,40,"[NULL]","[NULL]",0
        """))

  def test_android_service_connection_host_death_interval(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000
          process_tree {
            processes { pid: 10 ppid: 1 cmdline: "system_server" }
            processes { pid: 100 ppid: 1 cmdline: "com.example.host" }
            processes { pid: 300 ppid: 1 cmdline: "com.example.client" }
          }
        }
        packet {
          timestamp: 1000
          track_descriptor {
            uuid: 1
            thread { pid: 10 tid: 10 thread_name: "system_server" }
          }
        }
        packet {
          timestamp: 2000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 1
            name: "service_binding"
            [com.android.internal.FrameworksBaseTrackEvent.service_state_changed_event] {
              uid: 10001
              pid: 100
              component_name: "com.example/.HostDeathSvc"
              bind_id: 1
              caller_uid: 10003
              caller_pid: 300
              bind_flags_32: 1
            }
          }
        }
        packet {
          timestamp: 4500
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 1
            name: "binder_died"
            [com.android.internal.FrameworksBaseTrackEvent.binder_died_event] {
              uid: 10001
              pid: 100
              process_name: "com.example.host"
            }
          }
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.service_state;
        SELECT ts, dur, bind_id, host_pid, client_pid, service_dead
        FROM _android_service_connection_intervals;
        """,
        out=Csv("""
          "ts","dur","bind_id","host_pid","client_pid","service_dead"
          2000,2500,1,100,300,0
        """))

  def test_android_service_connection_flags_cleared(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000
          process_tree {
            processes { pid: 10 ppid: 1 cmdline: "system_server" }
            processes { pid: 100 ppid: 1 cmdline: "com.example.host" }
            processes { pid: 300 ppid: 1 cmdline: "com.example.client" }
          }
        }
        packet {
          timestamp: 1000
          track_descriptor {
            uuid: 1
            thread { pid: 10 tid: 10 thread_name: "system_server" }
          }
        }
        packet {
          timestamp: 2000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 1
            name: "service_binding"
            [com.android.internal.FrameworksBaseTrackEvent.service_state_changed_event] {
              uid: 10001
              pid: 100
              component_name: "com.example/.FlagClearSvc"
              bind_id: 1
              caller_uid: 10003
              caller_pid: 300
              bind_flags_32: 1
            }
          }
        }
        packet {
          timestamp: 3000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 1
            name: "service_connection_flags_changed"
            [com.android.internal.FrameworksBaseTrackEvent.service_state_changed_event] {
              uid: 10001
              pid: 100
              bind_id: 1
              caller_uid: 10003
              caller_pid: 300
              bind_flags_32: 0
              prev_bind_flags_32: 1
            }
          }
        }
        packet {
          timestamp: 4000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 1
            name: "service_connection_removed"
            [com.android.internal.FrameworksBaseTrackEvent.service_state_changed_event] {
              uid: 10001
              pid: 100
              bind_id: 1
              caller_uid: 10003
              caller_pid: 300
            }
          }
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.service_state;
        SELECT ts, dur, bind_id, component_name, bind_flags_32, bind_flags
        FROM _android_service_connection_intervals
        ORDER BY ts;
        """,
        out=Csv("""
          "ts","dur","bind_id","component_name","bind_flags_32","bind_flags"
          2000,1000,1,"com.example/.FlagClearSvc",1,"AUTO_CREATE"
          3000,1000,1,"com.example/.FlagClearSvc",0,"[NULL]"
        """))

  def test_android_fgs_state_dedup(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000
          process_tree {
            processes { pid: 10 ppid: 1 cmdline: "system_server" }
            processes { pid: 100 ppid: 1 cmdline: "com.example.app" }
          }
        }
        packet {
          timestamp: 1000
          track_descriptor {
            uuid: 1
            thread { pid: 10 tid: 10 thread_name: "system_server" }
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
              uid: 10001
              pid: 100
              component_name: "com.example/.DedupFgs"
              foreground_service_type: 1
            }
          }
        }
        packet {
          timestamp: 3000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 1
            name: "fgs_type_change"
            [com.android.internal.FrameworksBaseTrackEvent.fg_service_state_changed_event] {
              uid: 10001
              pid: 100
              component_name: "com.example/.DedupFgs"
              foreground_service_type: 1
              prev_foreground_service_type: 1
            }
          }
        }
        packet {
          timestamp: 4000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 1
            name: "fgs_stop"
            [com.android.internal.FrameworksBaseTrackEvent.fg_service_state_changed_event] {
              uid: 10001
              pid: 100
              component_name: "com.example/.DedupFgs"
              foreground_service_type: 1
            }
          }
        }
        packet {
          timestamp: 5000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 1
            name: "fgs_start"
            [com.android.internal.FrameworksBaseTrackEvent.fg_service_state_changed_event] {
              uid: 10001
              pid: 100
              component_name: "com.example/.DedupFgs"
              foreground_service_type: 1
            }
          }
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.service_state;
        SELECT ts, dur, component_name, fgs_type, fgs_types
        FROM _android_fgs_state_intervals
        ORDER BY ts;
        """,
        out=Csv("""
          "ts","dur","component_name","fgs_type","fgs_types"
          2000,2000,"com.example/.DedupFgs",1,"DATA_SYNC"
          5000,-1,"com.example/.DedupFgs",1,"DATA_SYNC"
        """))

  def test_android_service_connection_dead_flags_changed_and_out_of_order_snap(
      self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000
          process_tree {
            processes { pid: 10 ppid: 1 cmdline: "system_server" }
            processes { pid: 100 ppid: 1 cmdline: "com.example.host" }
            processes { pid: 300 ppid: 1 cmdline: "com.example.client" }
          }
        }
        packet {
          timestamp: 1000
          track_descriptor {
            uuid: 1
            thread { pid: 10 tid: 10 thread_name: "system_server" }
          }
        }
        # Pre-existing dead binding whose flags change; snapshot should keep
        # service_dead = 1 (not hardcoded 0 or clobbered to NULL).
        packet {
          timestamp: 1000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 1
            name: "trace_start_marker"
          }
        }
        packet {
          timestamp: 3000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 1
            name: "service_connection_flags_changed"
            [com.android.internal.FrameworksBaseTrackEvent.service_state_changed_event] {
              uid: 10001
              component_name: "com.example/.DeadFlagSvc"
              bind_id: 10
              caller_uid: 10003
              caller_pid: 300
              bind_flags_32: 65
              prev_bind_flags_32: 1
            }
          }
        }
        # Out-of-order END snapshot (ts=9000) arriving before CLONE (ts=6000).
        packet {
          timestamp: 9000
          [com.android.internal.FrameworksBaseTracePacket.android_service_state] {
            record {
              uid: 10001
              host_pid: 100
              component_name: "com.example/.DeadFlagSvc"
              connection {
                bind_id: 10
                client_uid: 10003
                client_pid: 300
                bind_flags_32: 65
                service_dead: false
                bind_start_ns: 500
              }
            }
          }
        }
        packet {
          timestamp: 6000
          [com.android.internal.FrameworksBaseTracePacket.android_service_state] {
            record {
              uid: 10001
              host_pid: 100
              component_name: "com.example/.DeadFlagSvc"
              connection {
                bind_id: 10
                client_uid: 10003
                client_pid: 300
                bind_flags_32: 65
                service_dead: true
                bind_start_ns: 500
              }
            }
          }
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.service_state;
        SELECT ts, dur, bind_id, host_pid, client_pid, bind_flags, service_dead, is_initial
        FROM _android_service_connection_intervals
        ORDER BY ts;
        """,
        out=Csv("""
          "ts","dur","bind_id","host_pid","client_pid","bind_flags","service_dead","is_initial"
          1000,2000,10,100,300,"AUTO_CREATE",1,1
          3000,-1,10,100,300,"AUTO_CREATE, IMPORTANT",1,0
        """))

  def test_android_service_state_snapshot_precedence_and_bit31(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000
          process_tree {
            processes { pid: 10 ppid: 1 cmdline: "system_server" }
            processes { pid: 100 ppid: 1 cmdline: "com.example.host1" }
            processes { pid: 200 ppid: 1 cmdline: "com.example.host2" }
            processes { pid: 300 ppid: 1 cmdline: "com.example.client" }
          }
        }
        packet {
          timestamp: 1000
          track_descriptor {
            uuid: 1
            thread { pid: 10 tid: 10 thread_name: "system_server" }
          }
        }
        packet {
          timestamp: 1000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 1
            name: "trace_start_marker"
          }
        }
        # Bug 1 + bit 31: flags_changed -> host_died + END snapshot(dead=true).
        packet {
          timestamp: 2000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 1
            name: "service_connection_flags_changed"
            [com.android.internal.FrameworksBaseTrackEvent.service_state_changed_event] {
              uid: 10001
              pid: 100
              component_name: "com.example/.FlagsThenDied"
              bind_id: 11
              caller_uid: 10003
              caller_pid: 300
              bind_flags_32: -2147483648
              prev_bind_flags_32: 1
            }
          }
        }
        packet {
          timestamp: 3000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 1
            name: "service_connection_host_died"
            [com.android.internal.FrameworksBaseTrackEvent.service_state_changed_event] {
              uid: 10001
              pid: 100
              component_name: "com.example/.FlagsThenDied"
              bind_id: 11
              caller_uid: 10003
              caller_pid: 300
            }
          }
        }
        # Bug 2: service_connection_added as earliest event + END snapshot.
        packet {
          timestamp: 2500
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 1
            name: "service_connection_added"
            [com.android.internal.FrameworksBaseTrackEvent.service_state_changed_event] {
              uid: 10002
              pid: 200
              component_name: "com.example/.RestartedHost"
              bind_id: 12
              caller_uid: 10003
              caller_pid: 300
            }
          }
        }
        # Bug 3: CLONE(ts=6000) has inactive FGS/group; END(ts=8000) is active.
        packet {
          timestamp: 6000
          [com.android.internal.FrameworksBaseTracePacket.android_service_state] {
            record {
              uid: 10004
              host_pid: 100
              component_name: "com.example/.InactiveClone"
              start_requested: true
              is_foreground: false
              connection_group: 0
              connection_importance: 0
            }
          }
        }
        packet {
          timestamp: 8000
          [com.android.internal.FrameworksBaseTracePacket.android_service_state] {
            record {
              uid: 10001
              host_pid: 100
              component_name: "com.example/.FlagsThenDied"
              connection {
                bind_id: 11
                client_uid: 10003
                client_pid: 300
                bind_flags_32: -2147483648
                service_dead: true
              }
            }
            record {
              uid: 10002
              host_pid: 200
              component_name: "com.example/.RestartedHost"
              connection {
                bind_id: 12
                client_uid: 10003
                client_pid: 300
                bind_flags_32: 1
                service_dead: false
              }
            }
            record {
              uid: 10004
              host_pid: 100
              component_name: "com.example/.InactiveClone"
              is_foreground: true
              foreground_service_type: 1
              connection_group: 5
              connection_importance: 10
            }
          }
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.service_state;
        SELECT 'conn' AS kind, ts, dur, bind_id, host_pid, bind_flags, service_dead, is_initial
        FROM _android_service_connection_intervals
        UNION ALL
        SELECT 'fgs' AS kind, ts, dur, NULL, pid, fgs_types, NULL, is_initial
        FROM _android_fgs_state_intervals
        UNION ALL
        SELECT 'grp' AS kind, ts, dur, NULL, pid, NULL, connection_group, is_initial
        FROM _android_service_group_intervals
        ORDER BY 1, 4, 2;
        """,
        out=Csv("""
          "kind","ts","dur","bind_id","host_pid","bind_flags","service_dead","is_initial"
          "conn",1000,1000,11,100,"AUTO_CREATE",0,1
          "conn",2000,1000,11,100,"EXTERNAL_SERVICE",0,0
          "conn",3000,-1,11,100,"EXTERNAL_SERVICE",1,0
          "conn",1000,1500,12,"[NULL]","AUTO_CREATE","[NULL]",1
          "conn",2500,-1,12,200,"AUTO_CREATE",0,0
        """))

  def test_android_service_state_multi_machine(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000
          process_tree {
            processes { pid: 10 ppid: 1 cmdline: "system_server" }
            processes { pid: 100 ppid: 1 cmdline: "com.example.host" }
            processes { pid: 300 ppid: 1 cmdline: "com.example.client" }
          }
        }
        packet {
          timestamp: 1000
          track_descriptor {
            uuid: 1
            thread { pid: 10 tid: 10 thread_name: "system_server" }
          }
        }
        # Machine 0: bind_id=1 + FGS(10001, .SharedSvc) with DATA_SYNC.
        packet {
          timestamp: 2000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 1
            name: "service_binding"
            [com.android.internal.FrameworksBaseTrackEvent.service_state_changed_event] {
              uid: 10001
              pid: 100
              component_name: "com.example/.SharedSvc"
              bind_id: 1
              caller_uid: 10003
              caller_pid: 300
              bind_flags_32: 1
            }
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
              uid: 10001
              pid: 100
              component_name: "com.example/.SharedSvc"
              foreground_service_type: 1
            }
          }
        }
        # Remote machine 1001: colliding bind_id=1 + FGS(10001, .SharedSvc).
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
          timestamp: 1000
          trusted_packet_sequence_id: 1
          process_tree {
            processes { pid: 10 ppid: 1 cmdline: "remote_system_server" }
            processes { pid: 100 ppid: 1 cmdline: "com.example.remote_host" }
            processes { pid: 300 ppid: 1 cmdline: "com.example.remote_client" }
          }
        }
        packet {
          machine_id: 1001
          timestamp: 1000
          trusted_packet_sequence_id: 1
          track_descriptor {
            uuid: 1
            thread { pid: 10 tid: 10 thread_name: "remote_system_server" }
          }
        }
        packet {
          machine_id: 1001
          timestamp: 3000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 1
            name: "service_binding"
            [com.android.internal.FrameworksBaseTrackEvent.service_state_changed_event] {
              uid: 10001
              pid: 100
              component_name: "com.example/.SharedSvc"
              bind_id: 1
              caller_uid: 10003
              caller_pid: 300
              bind_flags_32: 64
            }
          }
        }
        packet {
          machine_id: 1001
          timestamp: 3000
          trusted_packet_sequence_id: 1
          track_event {
            type: TYPE_INSTANT
            track_uuid: 1
            name: "fgs_start"
            [com.android.internal.FrameworksBaseTrackEvent.fg_service_state_changed_event] {
              uid: 10001
              pid: 100
              component_name: "com.example/.SharedSvc"
              foreground_service_type: 8
            }
          }
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.service_state;
        SELECT 'conn' AS kind, m.raw_id AS raw_machine_id, c.ts, c.dur, c.bind_id, c.bind_flags AS val
        FROM _android_service_connection_intervals c
        LEFT JOIN machine m ON c.machine_id = m.id
        UNION ALL
        SELECT 'fgs' AS kind, m.raw_id AS raw_machine_id, f.ts, f.dur, NULL, f.fgs_types AS val
        FROM _android_fgs_state_intervals f
        LEFT JOIN machine m ON f.machine_id = m.id
        ORDER BY 1, 2, 3;
        """,
        out=Csv("""
          "kind","raw_machine_id","ts","dur","bind_id","val"
          "conn",0,2000,-1,1,"AUTO_CREATE"
          "conn",1001,3000,-1,1,"IMPORTANT"
          "fgs",0,2000,-1,"[NULL]","DATA_SYNC"
          "fgs",1001,3000,-1,"[NULL]","LOCATION"
        """))
