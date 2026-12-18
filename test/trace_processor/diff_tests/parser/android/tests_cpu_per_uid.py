#!/usr/bin/env python3
# Copyright (C) 2025 The Android Open Source Project
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License a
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
from python.generators.diff_tests.testing import Zip as ZipTrace


class AndroidCpuPerUid(TestSuite):

  def test_android_cpu_per_uid_basic(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 10000
          cpu_per_uid_data {
            cluster_count: 3
            uid: 0
            uid: 1000
            uid: 1001
            total_time_ms: 1000000
            total_time_ms: 1000000
            total_time_ms: 1000000
            total_time_ms: 1000000
            total_time_ms: 1000000
            total_time_ms: 1000000
            total_time_ms: 1000000
            total_time_ms: 1000000
            total_time_ms: 1000000
          }
        }
        packet {
          timestamp: 12000
          cpu_per_uid_data {
            uid: 0
            uid: 1000
            total_time_ms: 100
            total_time_ms: 0
            total_time_ms: 0
            total_time_ms: 2000
            total_time_ms: 200
            total_time_ms: 20
          }
        }
        """),
        query="""
        SELECT t.name, c.ts, c.value
        FROM counter_track t JOIN counter c ON t.id = c.track_id
        WHERE type = 'android_cpu_per_uid'
        ORDER BY 1, 2;
        """,
        out=Csv("""
        "name","ts","value"
        "CPU for UID 0 CL0",10000,1000000.000000
        "CPU for UID 0 CL0",12000,1000100.000000
        "CPU for UID 0 CL1",10000,1000000.000000
        "CPU for UID 0 CL2",10000,1000000.000000
        "CPU for UID 1000 CL0",10000,1000000.000000
        "CPU for UID 1000 CL0",12000,1002000.000000
        "CPU for UID 1000 CL1",10000,1000000.000000
        "CPU for UID 1000 CL1",12000,1000200.000000
        "CPU for UID 1000 CL2",10000,1000000.000000
        "CPU for UID 1000 CL2",12000,1000020.000000
        "CPU for UID 1001 CL0",10000,1000000.000000
        "CPU for UID 1001 CL1",10000,1000000.000000
        "CPU for UID 1001 CL2",10000,1000000.000000
        """))

  def test_android_cpu_per_uid_malformed(self):
    # Too few total_time_ms, then too many.
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 10000
          cpu_per_uid_data {
            cluster_count: 3
            uid: 0
            uid: 1000
            total_time_ms: 1000000
            total_time_ms: 1000000
            total_time_ms: 1000000
            total_time_ms: 1000000
            total_time_ms: 1000000
          }
        }
        packet {
          timestamp: 12000
          cpu_per_uid_data {
            uid: 0
            total_time_ms: 1000000
            total_time_ms: 1000000
            total_time_ms: 1000000
            total_time_ms: 1000000
            total_time_ms: 1000000
          }
        }
        """),
        query="""
        SELECT t.name, c.ts, c.value
        FROM counter_track t JOIN counter c ON t.id = c.track_id
        WHERE type = 'android_cpu_per_uid'
        ORDER BY 1, 2;
        """,
        out=Csv("""
        "name","ts","value"
        "CPU for UID 0 CL0",10000,1000000.000000
        "CPU for UID 0 CL0",12000,2000000.000000
        "CPU for UID 0 CL1",10000,1000000.000000
        "CPU for UID 0 CL1",12000,2000000.000000
        "CPU for UID 0 CL2",10000,1000000.000000
        "CPU for UID 0 CL2",12000,2000000.000000
        "CPU for UID 1000 CL0",10000,1000000.000000
        "CPU for UID 1000 CL1",10000,1000000.000000
        """))

  def test_android_cpu_per_uid_isolated_uids(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 10000
          cpu_per_uid_data {
            cluster_count: 1
            uid: 90000
            uid: 90001
            uid: 91000
            total_time_ms: 1000000
            total_time_ms: 100000
            total_time_ms: 10000
          }
        }
        packet {
          timestamp: 12000
          cpu_per_uid_data {
            uid: 91000
            total_time_ms: 50
          }
        }
        packet {
          timestamp: 14000
          cpu_per_uid_data {
            uid: 90001
            total_time_ms: 60
          }
        }
        """),
        query="""
        SELECT t.name, c.ts, c.value
        FROM counter_track t JOIN counter c ON t.id = c.track_id
        WHERE type = 'android_cpu_per_uid'
        ORDER BY 1, 2;
        """,
        out=Csv("""
        "name","ts","value"
        "CPU for UID 90000 CL0",10000,0.000000
        "CPU for UID 90000 CL0",12000,50.000000
        "CPU for UID 90000 CL0",14000,110.000000
        """))

  def test_android_cpu_per_uid_cumulative_tracks(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 10000
          cpu_per_uid_data {
            cluster_count: 3
            uid: 0
            uid: 1000
            uid: 1001
            total_time_ms: 1000000
            total_time_ms: 1000000
            total_time_ms: 1000000
            total_time_ms: 1000000
            total_time_ms: 1000000
            total_time_ms: 1000000
            total_time_ms: 1000000
            total_time_ms: 1000000
            total_time_ms: 1000000
          }
        }
        packet {
          timestamp: 12000
          cpu_per_uid_data {
            uid: 0
            uid: 1000
            total_time_ms: 100
            total_time_ms: 0
            total_time_ms: 0
            total_time_ms: 2000
            total_time_ms: 200
            total_time_ms: 20
          }
        }
        """),
        query="""
        SELECT t.name, c.ts, c.value
        FROM counter_track t JOIN counter c ON t.id = c.track_id
        WHERE type = 'android_cpu_per_uid_totals'
        ORDER BY 1, 2;
        """,
        out=Csv("""
        "name","ts","value"
        "CPU for System CL0",10000,0.000000
        "CPU for System CL0",12000,2100.000000
        "CPU for System CL1",10000,0.000000
        "CPU for System CL1",12000,200.000000
        "CPU for System CL2",10000,0.000000
        "CPU for System CL2",12000,20.000000
        """))

  def test_android_cpu_per_uid_track_summaries(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 10000
          cpu_per_uid_data {
            cluster_count: 2
            uid: 0
            uid: 1000
            uid: 1001
            uid: 1090001
            total_time_ms: 1000000
            total_time_ms: 1000000
            total_time_ms: 1000000
            total_time_ms: 1000000
            total_time_ms: 1000000
            total_time_ms: 1000000
            total_time_ms: 1000000
            total_time_ms: 1000000
          }
        }
        packet {
          timestamp: 12000
          cpu_per_uid_data {
            uid: 0
            uid: 1000
            total_time_ms: 100
            total_time_ms: 0
            total_time_ms: 2000
            total_time_ms: 200
          }
        }
        packet {
          timestamp: 14000
          cpu_per_uid_data {
            uid: 1090001
            total_time_ms: 60
            total_time_ms: 80
          }
        }
        """),
        query="""
        SELECT uid, cluster, total_cpu_millis
        FROM __intrinsic_android_cpu_per_uid_track
        ORDER BY uid, cluster;
        """,
        out=Csv("""
        "uid","cluster","total_cpu_millis"
        0,0,100
        0,1,0
        1000,0,2000
        1000,1,200
        1001,0,0
        1001,1,0
        1090000,0,60
        1090000,1,80
        """))

  def test_android_cpu_per_uid_multi_machine(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          clock_snapshot {
            primary_trace_clock: BUILTIN_CLOCK_BOOTTIME
            clocks { clock_id: 6 timestamp: 0 }
          }
          trusted_packet_sequence_id: 1
        }
        packet {
          timestamp: 10000
          trusted_packet_sequence_id: 1
          cpu_per_uid_data {
            cluster_count: 1
            uid: 1000
            total_time_ms: 100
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
              client_clocks { clocks { clock_id: 6 timestamp: 10000 } }
              host_clocks { clocks { clock_id: 6 timestamp: 10000 } }
            }
          }
        }
        packet {
          machine_id: 1001
          timestamp: 10000
          trusted_packet_sequence_id: 1
          cpu_per_uid_data {
            cluster_count: 1
            uid: 1000
            total_time_ms: 50
          }
        }
        packet {
          timestamp: 12000
          trusted_packet_sequence_id: 1
          cpu_per_uid_data {
            uid: 1000
            uid: 2000
            total_time_ms: 15
            total_time_ms: 200
          }
        }
        packet {
          machine_id: 1001
          timestamp: 12000
          trusted_packet_sequence_id: 1
          cpu_per_uid_data {
            uid: 1000
            total_time_ms: 7
          }
        }
        """),
        query="""
        SELECT
          m.raw_id,
          t.uid,
          t.cluster,
          t.total_cpu_millis,
          t.track_id > COALESCE(LAG(t.track_id) OVER (ORDER BY t.id), -1)
            AS track_id_sorted
        FROM __intrinsic_android_cpu_per_uid_track t
        JOIN track tr ON t.track_id = tr.id
        LEFT JOIN machine m ON tr.machine_id = m.id
        ORDER BY t.id;
        """,
        out=Csv("""
        "raw_id","uid","cluster","total_cpu_millis","track_id_sorted"
        0,1000,0,15,1
        1001,1000,0,7,1
        0,2000,0,0,1
        """))

  def test_android_cpu_per_uid_multi_trace(self):
    return DiffTestBlueprint(
        trace=ZipTrace({
            'a.pb':
                TextProto(r"""
                packet {
                  timestamp: 10000
                  trusted_packet_sequence_id: 1
                  cpu_per_uid_data {
                    cluster_count: 1
                    uid: 1000
                    total_time_ms: 100
                  }
                }
                packet {
                  timestamp: 12000
                  trusted_packet_sequence_id: 1
                  cpu_per_uid_data {
                    uid: 1000
                    total_time_ms: 25
                  }
                }
                """),
            'b.pb':
                TextProto(r"""
                packet {
                  timestamp: 10000
                  trusted_packet_sequence_id: 1
                  cpu_per_uid_data {
                    cluster_count: 1
                    uid: 2000
                    total_time_ms: 50
                  }
                }
                packet {
                  timestamp: 12000
                  trusted_packet_sequence_id: 1
                  cpu_per_uid_data {
                    uid: 2000
                    total_time_ms: 40
                  }
                }
                """),
        }),
        query="""
        SELECT
          t.uid,
          t.cluster,
          t.total_cpu_millis,
          t.track_id > COALESCE(LAG(t.track_id) OVER (ORDER BY t.id), -1)
            AS track_id_sorted
        FROM __intrinsic_android_cpu_per_uid_track t
        ORDER BY t.id;
        """,
        out=Csv("""
        "uid","cluster","total_cpu_millis","track_id_sorted"
        1000,0,25,1
        2000,0,40,1
        """))

  def test_android_cpu_per_uid_multi_trace_same_uid(self):
    return DiffTestBlueprint(
        trace=ZipTrace({
            'a.pb':
                TextProto(r"""
                packet {
                  timestamp: 10000
                  trusted_packet_sequence_id: 1
                  cpu_per_uid_data {
                    cluster_count: 1
                    uid: 1000
                    total_time_ms: 100
                  }
                }
                packet {
                  timestamp: 12000
                  trusted_packet_sequence_id: 1
                  cpu_per_uid_data {
                    uid: 1000
                    total_time_ms: 25
                  }
                }
                """),
            'b.pb':
                TextProto(r"""
                packet {
                  timestamp: 10000
                  trusted_packet_sequence_id: 1
                  cpu_per_uid_data {
                    cluster_count: 1
                    uid: 1000
                    total_time_ms: 50
                  }
                }
                packet {
                  timestamp: 12000
                  trusted_packet_sequence_id: 1
                  cpu_per_uid_data {
                    uid: 1000
                    total_time_ms: 40
                  }
                }
                """),
        }),
        query="""
        SELECT
          t.uid,
          t.cluster,
          t.total_cpu_millis,
          t.track_id > COALESCE(LAG(t.track_id) OVER (ORDER BY t.id), -1)
            AS track_id_sorted
        FROM __intrinsic_android_cpu_per_uid_track t
        ORDER BY t.id;
        """,
        out=Csv("""
        "uid","cluster","total_cpu_millis","track_id_sorted"
        1000,0,25,1
        1000,0,40,1
        """))
