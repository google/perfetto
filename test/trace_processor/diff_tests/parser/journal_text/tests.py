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
from python.generators.diff_tests.testing import Path
from python.generators.diff_tests.testing import TestSuite
from python.generators.diff_tests.testing import TextProto
from python.generators.diff_tests.testing import Zip

# A trace to read the journal against: BOOTTIME 1 s is 2025-09-08T10:50:56Z, recorded
# in UTC+2, with pid 42 named. 2025 rather than the current year, so a year
# taken from the wall clock instead of the trace shows up as a wrong ts.
TRACE_PACKETS = r"""
packet {
  clock_snapshot {
    clocks { clock_id: 6 timestamp: 1000000000 }
    clocks { clock_id: 1 timestamp: 1757328656000000000 }
  }
}
packet {
  system_info { timezone_off_mins: 120 }
}
packet {
  timestamp: 2000000000
  process_tree {
    processes { pid: 42 ppid: 1 cmdline: "/usr/bin/mydaemon" }
  }
}
"""
TRACE_FILE = TextProto(TRACE_PACKETS)

# Local 12:50:57.5 in UTC+2 is BOOTTIME 2.5 s.
CURRENT_BOOT = ('Sep 08 12:50:57.500000 myhost mydaemon[42]: ERR: hello\n')


class JournalText(TestSuite):

  def test_short_precise_rows(self):
    # No trace alongside, so the year is guessed and only offsets are stable.
    return DiffTestBlueprint(
        trace=Path('short_precise.log'),
        query="""
        SELECT
          ts - (SELECT MIN(ts) FROM logs) AS rel_ts,
          prio,
          tag,
          msg,
          t.tid,
          log_source
        FROM logs
        LEFT JOIN thread t USING (utid)
        ORDER BY ts;
        """,
        out=Csv("""
        "rel_ts","prio","tag","msg","tid","log_source"
        0,6,"kernel","Booting Linux","[NULL]","systemd_journald"
        250000000,3,"sshd","ERR: auth failed",1441,"systemd_journald"
        1000000000,4,"mydaemon","W0908 12:00:01.000000  3197 Utils.cpp:38] slow frame",2836,"systemd_journald"
        1500000000,7,"myservice","[D/mytag] tick",4610,"systemd_journald"
        2000000000,6,"cron","Session 551 ended",4625,"systemd_journald"
        """))

  def test_journald_view_sees_text_rows(self):
    return DiffTestBlueprint(
        trace=Path('short_precise.log'),
        query="""
        INCLUDE PERFETTO MODULE linux.systemd_journald;
        SELECT COUNT(*) AS n, MIN(hostname) AS hostname
        FROM linux_systemd_journald_logs;
        """,
        out=Csv("""
        "n","hostname"
        5,"myhost"
        """))

  def test_multiline_messages(self):
    # Lines indented to the message column continue the entry above, as
    # journalctl prints them.
    return DiffTestBlueprint(
        trace=Path('multiline.log'),
        query="""
        SELECT tag, REPLACE(msg, char(10), ' | ') AS msg
        FROM logs
        ORDER BY ts;
        """,
        out=Csv("""
        "tag","msg"
        "svc","first"
        "myservice","extensions: | ext_a | ext_b"
        "svc","last"
        """))

  def test_merged_with_trace_uses_its_zone_and_year(self):
    return DiffTestBlueprint(
        trace=Zip({
            'trace.perfetto': TRACE_FILE,
            'journal.log': CURRENT_BOOT,
        }),
        query="""
        SELECT l.ts, l.prio, l.msg, p.name AS process
        FROM logs l
        JOIN thread USING (utid)
        JOIN process p USING (upid);
        """,
        out=Csv("""
        "ts","prio","msg","process"
        2500000000,3,"ERR: hello","/usr/bin/mydaemon"
        """))

  def test_merged_across_new_year(self):
    # The trace ends 2025-12-31T23:00:01Z; in UTC+2 the journal is already
    # in January, so its entry belongs to 2026.
    return DiffTestBlueprint(
        trace=Zip({
            'trace.perfetto':
                TextProto(
                    TRACE_PACKETS.replace('1757328656000000000',
                                          '1767222000000000000')),
            'journal.log':
                'Jan 01 01:00:01.000000 myhost mydaemon[42]: hi\n',
        }),
        query="""
        SELECT ts, msg FROM logs;
        """,
        out=Csv("""
        "ts","msg"
        2000000000,"hi"
        """))
