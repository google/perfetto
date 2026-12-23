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

from python.generators.diff_tests.testing import Csv, TextProto
from python.generators.diff_tests.testing import DiffTestBlueprint
from python.generators.diff_tests.testing import TestSuite


class FtraceSingleEvent(TestSuite):

  # Single-event packets across two CPUs (CPU 0 omits FtraceEvent.cpu) with
  # sched_switch, print, and a kernel symbol arg.
  def test_single_event_basic_events(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          trusted_packet_sequence_id: 1
          sequence_flags: 1
          timestamp: 1000
          interned_data {
            kernel_symbols { iid: 1 str: "do_sys_open" }
          }
          ftrace_event {
            pid: 42
            funcgraph_entry { func: 1 depth: 0 }
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 2000
          ftrace_event {
            cpu: 1
            pid: 10
            sched_switch {
              prev_comm: "t1"
              prev_pid: 10
              prev_prio: 120
              prev_state: 1
              next_comm: "t2"
              next_pid: 20
              next_prio: 120
            }
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 3000
          ftrace_event {
            cpu: 1
            pid: 20
            print { buf: "hello\n" }
          }
        }
        """),
        query="""
        select
          ts,
          cpu,
          name,
          coalesce(
            extract_arg(arg_set_id, "func"),
            rtrim(extract_arg(arg_set_id, "buf"), char(0x0a)),
            extract_arg(arg_set_id, "next_comm")
          ) as val
        from ftrace_event
        order by ts asc
        """,
        out=Csv("""
        "ts","cpu","name","val"
        1000,0,"funcgraph_entry","do_sys_open"
        2000,1,"sched_switch","t2"
        3000,1,"print","hello"
        """))

  # Single-event packets using FTRACE_CLOCK_LOCAL (sequence clock 64) resolve
  # timestamps through the snapshot on the FtraceEventBundle.
  def test_single_event_local_clock(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          trusted_packet_sequence_id: 2
          ftrace_events {
            cpu: 2
            previous_bundle_end_timestamp: 1000
            ftrace_clock: FTRACE_CLOCK_LOCAL
            ftrace_timestamp: 1000
            boot_timestamp: 5000
          }
        }
        packet {
          trusted_packet_sequence_id: 2
          sequence_flags: 1
          timestamp: 1100
          timestamp_clock_id: 64
          interned_data {
            kernel_symbols { iid: 1 str: "do_sys_open" }
          }
          ftrace_event {
            cpu: 2
            pid: 99
            funcgraph_entry { func: 1 depth: 0 }
          }
        }
        """),
        query="""
        select
          ts,
          cpu,
          name,
          extract_arg(arg_set_id, "func") as func_sym
        from ftrace_event
        """,
        out=Csv("""
        "ts","cpu","name","func_sym"
        5100,2,"funcgraph_entry","do_sys_open"
        """))

  # common_flags on single sched_waking events populates both
  # thread_state.irq_context and ftrace_event.common_flags.
  def test_single_event_sched_waking_common_flags(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000
          ftrace_event {
            pid: 1
            common_flags: 0
            sched_waking {
              comm: "t1"
              pid: 10
              prio: 120
              target_cpu: 0
            }
          }
        }
        packet {
          timestamp: 2000
          ftrace_event {
            pid: 1
            common_flags: 16
            sched_waking {
              comm: "t2"
              pid: 20
              prio: 120
              target_cpu: 0
            }
          }
        }
        """),
        query="""
        select
          e.ts,
          e.common_flags,
          s.irq_context
        from ftrace_event e
        join thread_state s on s.ts = e.ts
        order by e.ts
        """,
        out=Csv("""
        "ts","common_flags","irq_context"
        1000,0,0
        2000,16,1
        """))
