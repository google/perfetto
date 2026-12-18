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

from python.generators.diff_tests.testing import Path, DataPath
from python.generators.diff_tests.testing import Csv, TextProto
from python.generators.diff_tests.testing import DiffTestBlueprint
from python.generators.diff_tests.testing import TestSuite


class Startups(TestSuite):

  def test_hot_startups(self):
    return DiffTestBlueprint(
        trace=DataPath('api31_startup_hot.perfetto-trace'),
        query="""
        INCLUDE PERFETTO MODULE android.startup.startups;
        SELECT * FROM android_startups;
        """,
        out=Csv("""
        "startup_id","ts","ts_end","dur","dur_without_trampoline","package","startup_type"
        0,186969441973689,186969489302704,47329015,47329015,"androidx.benchmark.integration.macrobenchmark.target","hot"
        """))

  def test_warm_startups(self):
    return DiffTestBlueprint(
        trace=DataPath('api31_startup_warm.perfetto-trace'),
        query="""
        INCLUDE PERFETTO MODULE android.startup.startups;
        SELECT * FROM android_startups;
        """,
        out=Csv("""
        "startup_id","ts","ts_end","dur","dur_without_trampoline","package","startup_type"
        0,186982050780778,186982115528805,64748027,64748027,"androidx.benchmark.integration.macrobenchmark.target","warm"
        """))

  def test_cold_startups(self):
    return DiffTestBlueprint(
        trace=DataPath('api31_startup_cold.perfetto-trace'),
        query="""
        INCLUDE PERFETTO MODULE android.startup.startups;
        SELECT * FROM android_startups;
        """,
        out=Csv("""
        "startup_id","ts","ts_end","dur","dur_without_trampoline","package","startup_type"
        0,186974938196632,186975083989042,145792410,145792410,"androidx.benchmark.integration.macrobenchmark.target","cold"
        """))

  def test_startup_processes_phase_durs_cold(self):
    return DiffTestBlueprint(
        trace=DataPath('api31_startup_cold.perfetto-trace'),
        query="""
        INCLUDE PERFETTO MODULE android.startup.startups;
        SELECT
          startup_id,
          startup_type,
          bind_application_dur,
          activity_start_dur,
          activity_resume_dur
        FROM android_startup_processes;
        """,
        out=Csv("""
        "startup_id","startup_type","bind_application_dur","activity_start_dur","activity_resume_dur"
        0,"cold",17565939,29580628,6570418
        """))

  def test_startup_processes_phase_durs_warm(self):
    return DiffTestBlueprint(
        trace=DataPath('api31_startup_warm.perfetto-trace'),
        query="""
        INCLUDE PERFETTO MODULE android.startup.startups;
        SELECT
          startup_id,
          startup_type,
          bind_application_dur,
          activity_start_dur,
          activity_resume_dur
        FROM android_startup_processes;
        """,
        out=Csv("""
        "startup_id","startup_type","bind_application_dur","activity_start_dur","activity_resume_dur"
        0,"warm","[NULL]",10707813,11126928
        """))

  def test_startup_processes_phase_durs_hot(self):
    return DiffTestBlueprint(
        trace=DataPath('api31_startup_hot.perfetto-trace'),
        query="""
        INCLUDE PERFETTO MODULE android.startup.startups;
        SELECT
          startup_id,
          startup_type,
          bind_application_dur,
          activity_start_dur,
          activity_resume_dur
        FROM android_startup_processes;
        """,
        out=Csv("""
        "startup_id","startup_type","bind_application_dur","activity_start_dur","activity_resume_dur"
        0,"hot","[NULL]","[NULL]",321979
        """))

  def test_hot_startups_maxsdk28(self):
    return DiffTestBlueprint(
        trace=DataPath('api24_startup_hot.perfetto-trace'),
        query="""
        INCLUDE PERFETTO MODULE android.startup.startups;
        SELECT * FROM android_startups;
        """,
        out=Csv("""
        "startup_id","ts","ts_end","dur","dur_without_trampoline","package","startup_type"
        0,779860286416,779893485322,33198906,33198906,"com.google.android.googlequicksearchbox","hot"
        1,780778904571,780813944498,35039927,35039927,"androidx.benchmark.integration.macrobenchmark.target","hot"
        """))

  def test_warm_startups_maxsdk28(self):
    return DiffTestBlueprint(
        trace=DataPath('api24_startup_warm.perfetto-trace'),
        query="""
        INCLUDE PERFETTO MODULE android.startup.startups;
        SELECT * FROM android_startups;
        """,
        out=Csv("""
        "startup_id","ts","ts_end","dur","dur_without_trampoline","package","startup_type"
        0,799979565075,800014194731,34629656,34629656,"com.google.android.googlequicksearchbox","hot"
        1,800868511677,800981929562,113417885,113417885,"androidx.benchmark.integration.macrobenchmark.target","[NULL]"
        """))

  def test_cold_startups_maxsdk28(self):
    return DiffTestBlueprint(
        trace=DataPath('api24_startup_cold.perfetto-trace'),
        query="""
        INCLUDE PERFETTO MODULE android.startup.startups;
        SELECT * FROM android_startups;
        """,
        out=Csv("""
        "startup_id","ts","ts_end","dur","dur_without_trampoline","package","startup_type"
        0,791231114368,791501060868,269946500,269946500,"androidx.benchmark.integration.macrobenchmark.target","[NULL]"
        """))

  def test_android_startup_time_to_display_hot_maxsdk28(self):
    return DiffTestBlueprint(
        trace=DataPath('api24_startup_hot.perfetto-trace'),
        query="""
        INCLUDE PERFETTO MODULE android.startup.time_to_display;
        SELECT * FROM android_startup_time_to_display;
        """,
        out=Csv("""
        "startup_id","time_to_initial_display","time_to_full_display","ttid_frame_id","ttfd_frame_id","upid"
        0,33198906,"[NULL]",1,"[NULL]",355
        1,35039927,537343160,4,5,383
        """))

  def test_android_startup_time_to_display_warm_maxsdk28(self):
    return DiffTestBlueprint(
        trace=DataPath('api24_startup_warm.perfetto-trace'),
        query="""
        INCLUDE PERFETTO MODULE android.startup.time_to_display;
        SELECT * FROM android_startup_time_to_display;
        """,
        out=Csv("""
        "startup_id","time_to_initial_display","time_to_full_display","ttid_frame_id","ttfd_frame_id","upid"
        0,34629656,"[NULL]",1,"[NULL]",355
        1,108563770,581026583,4,5,388
        """))

  def test_android_startup_time_to_display_cold_maxsdk28(self):
    return DiffTestBlueprint(
        trace=DataPath('api24_startup_cold.perfetto-trace'),
        query="""
        INCLUDE PERFETTO MODULE android.startup.time_to_display;
        SELECT * FROM android_startup_time_to_display;
        """,
        out=Csv("""
        "startup_id","time_to_initial_display","time_to_full_display","ttid_frame_id","ttfd_frame_id","upid"
        0,264869885,715406822,65,66,396
        """))

  def test_android_startup_time_to_display_hot(self):
    return DiffTestBlueprint(
        trace=DataPath('api31_startup_hot.perfetto-trace'),
        query="""
        INCLUDE PERFETTO MODULE android.startup.time_to_display;
        SELECT * FROM android_startup_time_to_display;
        """,
        out=Csv("""
        "startup_id","time_to_initial_display","time_to_full_display","ttid_frame_id","ttfd_frame_id","upid"
        0,40534066,542222554,5872867,5872953,184
        """))

  def test_android_startup_time_to_display_warm(self):
    return DiffTestBlueprint(
        trace=DataPath('api31_startup_warm.perfetto-trace'),
        query="""
        INCLUDE PERFETTO MODULE android.startup.time_to_display;
        SELECT * FROM android_startup_time_to_display;
        """,
        out=Csv("""
        "startup_id","time_to_initial_display","time_to_full_display","ttid_frame_id","ttfd_frame_id","upid"
        0,62373965,555968701,5873800,5873889,185
        """))

  def test_android_startup_time_to_display_cold(self):
    return DiffTestBlueprint(
        trace=DataPath('api31_startup_cold.perfetto-trace'),
        query="""
        INCLUDE PERFETTO MODULE android.startup.time_to_display;
        SELECT * FROM android_startup_time_to_display;
        """,
        out=Csv("""
        "startup_id","time_to_initial_display","time_to_full_display","ttid_frame_id","ttfd_frame_id","upid"
        0,143980066,620815843,5873276,5873353,229
        """))

  def test_android_startup_breakdown(self):
    return DiffTestBlueprint(
        trace=DataPath('api31_startup_cold.perfetto-trace'),
        query="""
        INCLUDE PERFETTO MODULE android.startup.startup_breakdowns;
        SELECT
          SUM(dur) AS dur,
          reason
          FROM android_startup_opinionated_breakdown
          GROUP BY reason ORDER BY dur DESC;
        """,
        out=Csv("""
        "dur","reason"
        28663023,"choreographer_do_frame"
        22564487,"binder"
        22011252,"launch_delay"
        16351925,"Running"
        13212137,"activity_start"
        10264635,"io"
        6779947,"inflate"
        6240207,"bind_application"
        5214375,"R+"
        3072397,"resources_manager_get_resources"
        2722869,"D"
        2574273,"open_dex_files_from_oat"
        2392761,"S"
        2353124,"activity_resume"
        1325727,"R"
        43698,"art_lock_contention"
        5573,"verify_class"
        """))

  def test_startup_processes_partial_package_list(self):
    # Verifies per-package fallback when android.packages_list is partially
    # populated (e.g. via package_name_filter):
    # 1. Listed package matches via UID even with a custom process name.
    # 2. Unlisted package matches exact and prefix-matched subprocess names,
    #    preserving phase durations.
    # 3. Unlisted package sharing uid=1000 with the sole listed uid=1000
    #    package (com.android.settings, causing android_process_metadata to
    #    attribute it to com.android.settings) still matches via fallback.
    # 4. Listed package does not fall back to matching a process with a
    #    different UID solely by process name.
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          system_info {
            android_sdk_version: 35
          }
        }
        packet {
          packages_list {
            packages {
              name: "com.example.included"
              uid: 10001
            }
            packages {
              name: "com.android.settings"
              uid: 1000
            }
            packages {
              name: "com.example.listed_other_uid"
              uid: 10005
            }
          }
        }
        packet {
          process_tree {
            processes {
              pid: 10
              cmdline: "system_server"
              uid: 1000
            }
            processes {
              pid: 100
              cmdline: "com.example.custom_proc"
              uid: 10001
            }
            processes {
              pid: 200
              cmdline: "com.example.unlisted"
              uid: 10002
            }
            processes {
              pid: 201
              cmdline: "com.example.unlisted:sub"
              uid: 10002
            }
            processes {
              pid: 300
              cmdline: "com.example.shared_uid"
              uid: 1000
            }
            processes {
              pid: 400
              cmdline: "com.example.listed_other_uid"
              uid: 10006
            }
          }
        }
        packet {
          ftrace_events {
            cpu: 0
            # Startup 1: listed package with custom process name.
            event {
              timestamp: 1000
              pid: 10
              print { buf: "S|10|launchingActivity#1|0\n" }
            }
            event {
              timestamp: 1100
              pid: 100
              print { buf: "B|100|activityResume\n" }
            }
            event {
              timestamp: 1200
              pid: 100
              print { buf: "E|100\n" }
            }
            event {
              timestamp: 1500
              pid: 10
              print { buf: "F|10|launchingActivity#1|0\n" }
            }
            event {
              timestamp: 1501
              pid: 10
              print { buf: "I|10|launchingActivity#1:completed-hot:com.example.included\n" }
            }
            # Startup 2: unlisted package (exact match).
            event {
              timestamp: 2000
              pid: 10
              print { buf: "S|10|launchingActivity#2|0\n" }
            }
            event {
              timestamp: 2100
              pid: 200
              print { buf: "B|200|bindApplication\n" }
            }
            event {
              timestamp: 2250
              pid: 200
              print { buf: "E|200\n" }
            }
            event {
              timestamp: 2300
              pid: 200
              print { buf: "B|200|activityStart\n" }
            }
            event {
              timestamp: 2400
              pid: 200
              print { buf: "E|200\n" }
            }
            event {
              timestamp: 2500
              pid: 200
              print { buf: "B|200|activityResume\n" }
            }
            event {
              timestamp: 2550
              pid: 200
              print { buf: "E|200\n" }
            }
            event {
              timestamp: 2900
              pid: 10
              print { buf: "F|10|launchingActivity#2|0\n" }
            }
            event {
              timestamp: 2901
              pid: 10
              print { buf: "I|10|launchingActivity#2:completed-cold:com.example.unlisted\n" }
            }
            # Startup 3: unlisted package in :sub subprocess.
            event {
              timestamp: 3000
              pid: 10
              print { buf: "S|10|launchingActivity#3|0\n" }
            }
            event {
              timestamp: 3100
              pid: 201
              print { buf: "B|201|activityResume\n" }
            }
            event {
              timestamp: 3180
              pid: 201
              print { buf: "E|201\n" }
            }
            event {
              timestamp: 3500
              pid: 10
              print { buf: "F|10|launchingActivity#3|0\n" }
            }
            event {
              timestamp: 3501
              pid: 10
              print { buf: "I|10|launchingActivity#3:completed-hot:com.example.unlisted\n" }
            }
            # Startup 4: unlisted shared-UID (1000) package.
            event {
              timestamp: 4000
              pid: 10
              print { buf: "S|10|launchingActivity#4|0\n" }
            }
            event {
              timestamp: 4100
              pid: 300
              print { buf: "B|300|activityStart\n" }
            }
            event {
              timestamp: 4200
              pid: 300
              print { buf: "E|300\n" }
            }
            event {
              timestamp: 4250
              pid: 300
              print { buf: "B|300|activityResume\n" }
            }
            event {
              timestamp: 4300
              pid: 300
              print { buf: "E|300\n" }
            }
            event {
              timestamp: 4500
              pid: 10
              print { buf: "F|10|launchingActivity#4|0\n" }
            }
            event {
              timestamp: 4501
              pid: 10
              print { buf: "I|10|launchingActivity#4:completed-warm:com.example.shared_uid\n" }
            }
            # Startup 5: listed package with mismatched process UID.
            event {
              timestamp: 5000
              pid: 10
              print { buf: "S|10|launchingActivity#5|0\n" }
            }
            event {
              timestamp: 5100
              pid: 400
              print { buf: "B|400|activityResume\n" }
            }
            event {
              timestamp: 5200
              pid: 400
              print { buf: "E|400\n" }
            }
            event {
              timestamp: 5500
              pid: 10
              print { buf: "F|10|launchingActivity#5|0\n" }
            }
            event {
              timestamp: 5501
              pid: 10
              print { buf: "I|10|launchingActivity#5:completed-hot:com.example.listed_other_uid\n" }
            }
          }
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.startup.startups;
        SELECT
          s.startup_id,
          s.package,
          p.pid,
          p.startup_type,
          p.bind_application_dur,
          p.activity_start_dur,
          p.activity_resume_dur
        FROM android_startups AS s
        LEFT JOIN android_startup_processes AS p USING (startup_id)
        ORDER BY s.startup_id, p.pid;
        """,
        out=Csv("""
        "startup_id","package","pid","startup_type","bind_application_dur","activity_start_dur","activity_resume_dur"
        1,"com.example.included",100,"hot","[NULL]","[NULL]",100
        2,"com.example.unlisted",200,"cold",150,100,50
        3,"com.example.unlisted",201,"hot","[NULL]","[NULL]",80
        4,"com.example.shared_uid",300,"warm","[NULL]",100,50
        5,"com.example.listed_other_uid","[NULL]","[NULL]","[NULL]","[NULL]","[NULL]"
        """))
