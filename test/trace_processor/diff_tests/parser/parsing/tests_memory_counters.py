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

from python.generators.diff_tests.testing import Path, DataPath, Metric
from python.generators.diff_tests.testing import Csv, Json, TextProto
from python.generators.diff_tests.testing import DiffTestBlueprint
from python.generators.diff_tests.testing import TestSuite


class ParsingMemoryCounters(TestSuite):

  def test_memory_counters_args_string_filter_null(self):
    return DiffTestBlueprint(
        trace=DataPath('memory_counters.pb'),
        query=Path('args_string_filter_null_test.sql'),
        out=Csv("""
        "string_value"
        """))

  def test_memory_counters_args_string_is_null(self):
    return DiffTestBlueprint(
        trace=DataPath('memory_counters.pb'),
        query="""
        SELECT string_value
        FROM args
        WHERE string_value IS NULL
        LIMIT 10;
        """,
        out=Csv("""
        "string_value"
        "[NULL]"
        "[NULL]"
        "[NULL]"
        "[NULL]"
        "[NULL]"
        "[NULL]"
        "[NULL]"
        "[NULL]"
        "[NULL]"
        "[NULL]"
        """))

  def test_memory_counters_args_string_is_not_null(self):
    return DiffTestBlueprint(
        trace=DataPath('memory_counters.pb'),
        query="""
        SELECT string_value
        FROM args
        WHERE string_value IS NOT NULL
        LIMIT 10;
        """,
        out=Csv("""
        "string_value"
        "traced_probes"
        "rcuos/0"
        "rcuos/0"
        "rcu_sched"
        "rcu_sched"
        "atrace"
        "atrace"
        "traced_probes"
        "swapper/1"
        "rcu_preempt"
        """))

  def test_memory_counters_b120605557(self):
    return DiffTestBlueprint(
        trace=DataPath('memory_counters.pb'),
        query="""
        SELECT count(*)
        FROM counter
        JOIN counter_track ON counter_track.id = counter.track_id;
        """,
        out=Csv("""
        "count(*)"
        98688
        """))

  def test_global_memory_counter_memory_counters(self):
    return DiffTestBlueprint(
        trace=DataPath('memory_counters.pb'),
        query="""
          SELECT ts, value, name
          FROM counter
          JOIN counter_track ON counter.track_id = counter_track.id
          WHERE name = 'MemAvailable'
          LIMIT 10;
        """,
        out=Csv("""
        "ts","value","name"
        22240334823167,2696392704.000000,"MemAvailable"
        22240356169836,2696392704.000000,"MemAvailable"
        22240468594483,2696392704.000000,"MemAvailable"
        22240566948190,2696392704.000000,"MemAvailable"
        22240667383304,2696392704.000000,"MemAvailable"
        22240766505085,2696392704.000000,"MemAvailable"
        22240866794106,2696392704.000000,"MemAvailable"
        22240968271928,2696392704.000000,"MemAvailable"
        22241065777407,2696392704.000000,"MemAvailable"
        22241165839708,2696392704.000000,"MemAvailable"
        """))

  def test_ion_stat(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          ftrace_events {
            cpu: 4
            event {
              timestamp: 1234
              pid: 4321
              ion_stat {
                buffer_id: 101010
                len: 100
                total_allocated: 200
              }
            }
          }
        }
        """),
        query="""
        SELECT t.name, c.ts, c.value
        FROM counter c
        JOIN track t ON c.track_id = t.id
        WHERE t.name GLOB 'mem.ion*';
        """,
        out=Csv("""
        "name","ts","value"
        "mem.ion",1234,200.000000
        "mem.ion_change",1234,100.000000
        """))

  def test_buddy_info_page_size(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet { system_info { page_size: 16384 } }
        # Only names the machine: must not reset its page size.
        packet { system_info { machine_name: "host" } }
        packet {
          timestamp: 1000
          sys_stats { buddy_info { node: "0" zone: "DMA" order_pages: 7 } }
        }
        # No SystemInfo for this machine: assume 4 KiB pages.
        packet {
          machine_id: 1001
          timestamp: 1000
          sys_stats { buddy_info { node: "0" zone: "DMA" order_pages: 5 } }
        }
        """),
        query="""
        SELECT t.name, t.machine_id, c.value
        FROM counter c
        JOIN track t ON c.track_id = t.id
        WHERE t.type = 'buddyinfo'
        ORDER BY t.machine_id;
        """,
        out=Csv("""
        "name","machine_id","value"
        "mem.buddyinfo[0][DMA][16 kB]",0,7.000000
        "mem.buddyinfo[0][DMA][4 kB]",1,5.000000
        """))

  def test_slab_info(self):
    return DiffTestBlueprint(
        trace=DataPath('poll_slabinfo.pb'),
        query="""
        SELECT
          name,
          cast_int!(MAX(value)) AS bytes,
          cast_int!(EXTRACT_ARG(arg_set_id, 'pages_per_slab')) as pages_per_slab,
          cast_int!(EXTRACT_ARG(arg_set_id, 'num_slabs')) as num_slabs
        FROM counter
        JOIN counter_track ON counter.track_id = counter_track.id
        WHERE name = 'mem.slab.AF_VSOCK' OR name = 'mem.slab.RAW'
        GROUP BY name
        ORDER BY name;
        """,
        out=Csv("""
        "name","bytes","pages_per_slab","num_slabs"
        "mem.slab.AF_VSOCK",32768,2,1
        "mem.slab.RAW",229376,2,7
        """))
