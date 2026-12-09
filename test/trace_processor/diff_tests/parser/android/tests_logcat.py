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
from python.generators.diff_tests.testing import RawText
from python.generators.diff_tests.testing import TestSuite
from python.generators.diff_tests.testing import TextProto
from python.generators.diff_tests.testing import Zip

# Ends 2025-09-01T00:00:00Z (BOOTTIME equals REALTIME), recorded in UTC+2.
TRACE_IN_UTC_PLUS_2 = TextProto(r"""
packet {
  clock_snapshot {
    clocks { clock_id: 6 timestamp: 1756684800000000000 }
    clocks { clock_id: 1 timestamp: 1756684800000000000 }
  }
}
packet {
  system_info { timezone_off_mins: 120 }
}
packet {
  timestamp: 1756684800000000000
  process_tree { processes { pid: 1 ppid: 0 cmdline: "init" } }
}
""")


class AndroidLogcat(TestSuite):

  # Logcat lines have no year. A log that crosses New Year stays in order.
  def test_logcat_yearless_lines_cross_new_year(self):
    return DiffTestBlueprint(
        trace=RawText("12-31 23:59:59.000000 1 2 I Tag: last of the year\n"
                      "01-01 00:00:01.000000 1 2 I Tag: first of the year\n"),
        query="""
        SELECT msg, ts - LAG(ts) OVER (ORDER BY ts) AS since_prev
        FROM android_logs
        ORDER BY ts
        """,
        out=Csv("""
        "msg","since_prev"
        "last of the year","[NULL]"
        "first of the year",2000000000
        """))

  # With no trace alongside, the year comes from the current calendar time:
  # the line is within the year up to a week from now, not 1970.
  def test_logcat_yearless_lines_without_trace(self):
    return DiffTestBlueprint(
        trace=RawText("06-01 12:00:00.000000 1 2 I Tag: message\n"),
        query="""
        SELECT
          ts / 1000000000 > CAST(strftime('%s', 'now') AS INT) - 366 * 86400
            AS after_a_year_ago,
          ts / 1000000000 <= CAST(strftime('%s', 'now') AS INT) + 8 * 86400
            AS before_next_week
        FROM android_logs
        """,
        out=Csv("""
        "after_a_year_ago","before_next_week"
        1,1
        """))

  # The reference is the trace's end in local time. The line is local
  # 09-08 01:00, under a week after the trace's local end (09-01 02:00) but
  # over a week after its UTC end, so it stays in 2025 only if the zone is
  # applied first.
  def test_logcat_year_from_trace_in_local_time(self):
    return DiffTestBlueprint(
        trace=Zip({
            'trace.perfetto': TRACE_IN_UTC_PLUS_2,
            'logcat.txt': '09-08 01:00:00.000000 1 2 I Tag: message\n',
        }),
        query="""
        SELECT datetime(ts / 1000000000, 'unixepoch') AS utc, msg
        FROM android_logs
        """,
        out=Csv("""
        "utc","msg"
        "2025-09-07 23:00:00","message"
        """))

  # A standalone dumpstate takes the year of the date in its header, not
  # today's.
  def test_dumpstate_year_from_its_header(self):
    return DiffTestBlueprint(
        trace=RawText(
            "========================================================\n"
            "== dumpstate: 2021-08-24 23:35:40\n"
            "========================================================\n"
            "------ DUMPSYS (/system/bin/dumpsys) ------\n"
            "DUMP OF SERVICE alarm:\n"
            "  nowRTC=1629848140000=2021-08-24 23:35:40.000 nowELAPSED=1\n"
            "------ SYSTEM LOG (logcat -v threadtime -v printable -v uid) ------\n"
            "08-24 23:30:00.000  1000   100   101 I Tag: message\n"),
        query="""
        SELECT datetime(ts / 1000000000, 'unixepoch') AS utc, msg
        FROM android_logs
        """,
        out=Csv("""
        "utc","msg"
        "2021-08-24 23:30:00","message"
        """))

  # A bug report takes the year from the time in its file name, and its logs
  # cross New Year in order.
  def test_bugreport_year_across_new_year(self):
    return DiffTestBlueprint(
        trace=Zip({
            'bugreport-product-BUILD-2022-01-02-08-00-00.txt': (
                "========================================================\n"
                "== dumpstate: 2022-01-02 08:00:00\n"
                "========================================================\n"
                "------ DUMPSYS (/system/bin/dumpsys) ------\n"
                "DUMP OF SERVICE alarm:\n"
                "  nowRTC=1641110400000=2022-01-02 08:00:00.000 nowELAPSED=1\n"
                "------ SYSTEM LOG (logcat -v threadtime) ------\n"
                "12-31 23:59:59.000  1000   100   101 I Tag: last of the year\n"
                "01-01 00:00:01.000  1000   100   101 I Tag: first of the year\n"
            ),
            'FS/data/misc/logd/logcat':
                '12-30 10:00:00.000  1000   100   101 I Tag: persistent\n',
        }),
        query="""
        SELECT datetime(ts / 1000000000, 'unixepoch') AS utc, msg
        FROM android_logs
        ORDER BY ts
        """,
        out=Csv("""
        "utc","msg"
        "2021-12-30 10:00:00","persistent"
        "2021-12-31 23:59:59","last of the year"
        "2022-01-01 00:00:01","first of the year"
        """))
