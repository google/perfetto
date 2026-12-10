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
from python.generators.diff_tests.testing import RawText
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

# The same instant with BOOTTIME equal to REALTIME, so a ts reads as a UTC
# date. The trace ends 2025-09-08T10:50:56Z, local 12:50:56 in UTC+2.
EPOCH_TRACE_FILE = TextProto(r"""
packet {
  clock_snapshot {
    clocks { clock_id: 6 timestamp: 1757328656000000000 }
    clocks { clock_id: 1 timestamp: 1757328656000000000 }
  }
}
packet {
  system_info { timezone_off_mins: 120 }
}
packet {
  timestamp: 1757328656000000000
  process_tree {
    processes { pid: 42 ppid: 1 cmdline: "/usr/bin/mydaemon" }
  }
}
""")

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

  def test_year_rule_long_span_across_new_year(self):
    # Nine months of journal ending at the trace. The first entry is in the
    # year before the trace (December 2025 would be after it), later ones
    # move to 2025 at New Year and stay there.
    return DiffTestBlueprint(
        trace=Zip({
            'trace.perfetto':
                EPOCH_TRACE_FILE,
            'journal.log': ('Dec 30 10:00:00 myhost mydaemon[42]: a\n'
                            'Jan 02 10:00:00 myhost mydaemon[42]: b\n'
                            'Jun 15 10:00:00 myhost mydaemon[42]: c\n'
                            'Sep 08 12:00:00 myhost mydaemon[42]: d\n'),
        }),
        query="""
        SELECT datetime(ts / 1000000000, 'unixepoch') AS utc, msg
        FROM logs
        ORDER BY ts;
        """,
        out=Csv("""
        "utc","msg"
        "2024-12-30 08:00:00","a"
        "2025-01-02 08:00:00","b"
        "2025-06-15 08:00:00","c"
        "2025-09-08 10:00:00","d"
        """))

  def test_short_markers_and_banner(self):
    # `-o short` (no fraction). journalctl's `-- ... --` lines are skipped
    # without counting as failures and end the entry above: the indented lines
    # after `-- Boot ... --` and `-- Reboot --` continue nothing, so they are
    # the two failures.
    return DiffTestBlueprint(
        trace=RawText('-- Logs begin at Mon 2025-09-08 11:00:00 CEST, '
                      'end at Mon 2025-09-08 13:00:00 CEST. --\n'
                      'Sep 08 12:00:00 myhost svc[10]: multi:\n'
                      '                                line two\n'
                      '-- Boot 0123456789abcdef0123456789abcdef --\n'
                      '                                after boot\n'
                      'Sep 08 12:00:01 myhost kernel: Booting Linux\n'
                      '-- Reboot --\n'
                      '                                orphan\n'
                      'Sep 08 12:00:02 myhost svc[10]: after reboot\n'
                      '-- No entries --\n'),
        query="""
        SELECT
          ts - (SELECT MIN(ts) FROM logs) AS rel_ts,
          tag,
          REPLACE(msg, char(10), ' | ') AS msg,
          (SELECT value FROM stats
           WHERE name = 'journal_text_parse_failure') AS failures
        FROM logs
        ORDER BY ts;
        """,
        out=Csv("""
        "rel_ts","tag","msg","failures"
        0,"svc","multi: | line two",2
        1000000000,"kernel","Booting Linux",2
        2000000000,"svc","after reboot",2
        """))

  def test_syslog_space_padded_day(self):
    return DiffTestBlueprint(
        trace=RawText('Sep  9 23:59:59 myhost kernel: a\n'
                      'Sep 10 00:00:00 myhost CRON[123]: b\n'),
        query="""
        SELECT
          ts - (SELECT MIN(ts) FROM logs) AS rel_ts,
          tag,
          msg,
          (SELECT value FROM stats
           WHERE name = 'journal_text_parse_failure') AS failures
        FROM logs
        ORDER BY ts;
        """,
        out=Csv("""
        "rel_ts","tag","msg","failures"
        0,"kernel","a",0
        1000000000,"CRON","b",0
        """))

  def test_priority_markers(self):
    # Only unambiguous markers set a level: `[X/tag]`, glog prefixes and
    # uppercase words. Mixed case and single letters stay INFO.
    msgs = [
        '[E/mytag] failed',
        '[V/x] y',
        'W20250908 12:00:00.000000  3197 Utils.cpp:38] m',
        'E0908 12:00:00.000000 m',
        'ERR:RPMB init failed',
        'WARNING: low',
        'DBG:mydaemon: checking',
        'INFO: starting',
        'FATAL: abort',
        'Contacted time server',
        'Error: mixed case is not a marker',
        'D: a single letter is not a marker',
        'Event: something',
    ]
    log = '-- Journal begins at Mon 2025-09-08 11:00:00 CEST. --\n' + ''.join(
        f'Sep 08 12:00:{i:02d} host svc[10]: {m}\n' for i, m in enumerate(msgs))
    return DiffTestBlueprint(
        trace=RawText(log),
        query="""
        SELECT prio, msg FROM logs ORDER BY ts;
        """,
        out=Csv("""
        "prio","msg"
        3,"[E/mytag] failed"
        7,"[V/x] y"
        4,"W20250908 12:00:00.000000  3197 Utils.cpp:38] m"
        3,"E0908 12:00:00.000000 m"
        3,"ERR:RPMB init failed"
        4,"WARNING: low"
        7,"DBG:mydaemon: checking"
        6,"INFO: starting"
        2,"FATAL: abort"
        6,"Contacted time server"
        6,"Error: mixed case is not a marker"
        6,"D: a single letter is not a marker"
        6,"Event: something"
        """))

  def test_header_edge_cases(self):
    # A pid too long for a uint32 stays part of the tag; only the first ": "
    # ends the tag; "tag:" at the end of the line is an empty message.
    return DiffTestBlueprint(
        trace=RawText(
            'Sep 08 12:00:00 host t[9999999999]: overlong pid\n'
            'Sep 08 12:00:01 host mydaemon[2836]: W0908 Utils.cpp:38] x: y\n'
            'Sep 08 12:00:02 host tag[1]:\n'),
        query="""
        SELECT tag, t.tid, msg
        FROM logs
        LEFT JOIN thread t USING (utid)
        ORDER BY ts;
        """,
        out=Csv("""
        "tag","tid","msg"
        "t[9999999999]","[NULL]","overlong pid"
        "mydaemon",2836,"W0908 Utils.cpp:38] x: y"
        "tag",1,""
        """))

  def test_unparsable_lines_are_counted(self):
    return DiffTestBlueprint(
        trace=RawText('Sep 08 12:00:00 host kernel: a\n'
                      'not a journal line\n'
                      'Foo 08 12:00:00 host t: bad month\n'
                      'Sep 08 25:00:00 host t: bad hour\n'
                      'Sep 08 12:00:00 host no tag colon\n'
                      '2025-09-08T12:00:00+0200 host t: short-iso\n'
                      '06-24 23:10:00.123  1 1 D tag: logcat\n'
                      'Sep 08 12:00:01 host kernel: b\n'),
        query="""
        SELECT
          msg,
          (SELECT value FROM stats
           WHERE name = 'journal_text_parse_failure') AS failures
        FROM logs
        ORDER BY ts;
        """,
        out=Csv("""
        "msg","failures"
        "a",6
        "b",6
        """))

  def test_detects_first_line_longer_than_sniff(self):
    # Detection sees only the first 128 bytes, which here end inside the tag.
    return DiffTestBlueprint(
        trace=RawText('Sep 08 12:00:00.000000 myhost ' + 'd' * 120 +
                      '[1]: m\n'),
        query="""
        SELECT LENGTH(tag) AS tag_len, msg FROM logs;
        """,
        out=Csv("""
        "tag_len","msg"
        120,"m"
        """))
