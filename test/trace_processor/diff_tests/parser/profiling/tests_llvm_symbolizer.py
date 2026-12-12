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
from python.generators.diff_tests.testing import Csv, Json, TextProto, Zip
from python.generators.diff_tests.testing import DiffTestBlueprint
from python.generators.diff_tests.testing import TestSuite


class ProfilingLlvmSymbolizer(TestSuite):
  # this uses llvm-symbolizer to test the offline symbolization built into
  def test_stack_profile_symbols(self):
    return DiffTestBlueprint(
        trace=DataPath('heapprofd_standalone_client_example-trace'),
        query="""
        SELECT name, source_file, line_number FROM stack_profile_symbol;
        """,
        out=Path('stack_profile_symbols.out'))

  def test_callstack_sampling_flamegraph(self):
    return DiffTestBlueprint(
        trace=DataPath('callstack_sampling.pftrace'),
        query="""
        SELECT
          ef.ts,
          ef.depth,
          ef.name,
          ef.map_name,
          ef.count,
          ef.cumulative_count,
          ef.size,
          ef.cumulative_size,
          alloc_count,
          cumulative_alloc_count,
          alloc_size,
          cumulative_alloc_size,
          ef.source_file,
          ef.line_number
        FROM process
        JOIN experimental_flamegraph(
          'perf',
          NULL,
          '<=7689491063351',
          process.upid,
          NULL,
          NULL
        ) ef
        WHERE pid = 1728
        ORDER BY ef.depth, ef.name, ef.map_name, ef.cumulative_size,
                 ef.cumulative_count
        LIMIT 10;
        """,
        out=Csv('''
          "ts","depth","name","map_name","count","cumulative_count","size","cumulative_size","alloc_count","cumulative_alloc_count","alloc_size","cumulative_alloc_size","source_file","line_number"
          7689491063351,0,"ERROR INVALID_MAP","/ERROR",0,1,0,1,0,0,0,0,"[NULL]","[NULL]"
          7689491063351,0,"__libc_init","/apex/com.android.runtime/lib64/bionic/libc.so",0,10,0,10,0,0,0,0,"[NULL]","[NULL]"
          7689491063351,0,"__start_thread","/apex/com.android.runtime/lib64/bionic/libc.so",0,560,0,560,0,0,0,0,"[NULL]","[NULL]"
          7689491063351,0,"clone","/apex/com.android.runtime/lib64/bionic/libc.so",0,1,0,1,0,0,0,0,"[NULL]","[NULL]"
          7689491063351,1,"","",0,1,0,1,0,0,0,0,"[NULL]","[NULL]"
          7689491063351,1,"_ZL15__pthread_startPv","/apex/com.android.runtime/lib64/bionic/libc.so",0,560,0,560,0,0,0,0,"[NULL]","[NULL]"
          7689491063351,1,"__bionic_clone","/apex/com.android.runtime/lib64/bionic/libc.so",0,1,0,1,0,0,0,0,"[NULL]","[NULL]"
          7689491063351,1,"main","/system/bin/app_process64",0,10,0,10,0,0,0,0,"[NULL]","[NULL]"
          7689491063351,1,"main","/system/bin/surfaceflinger",0,0,0,0,0,0,0,0,"[NULL]","[NULL]"
          7689491063351,2,"_ZN13thread_data_t10trampolineEPKS_","/system/lib64/libutils.so",0,246,0,246,0,0,0,0,"[NULL]","[NULL]"
        '''))

  def test_callstack_sampling_flamegraph_multi_process(self):
    return DiffTestBlueprint(
        trace=DataPath('callstack_sampling.pftrace'),
        query="""
        SELECT count(*) AS count, 'BothProcesses' AS description
        FROM experimental_flamegraph(
          'perf',
          NULL,
          '<=7689491063351',
          NULL,
          (
            SELECT group_concat(DISTINCT upid)
            FROM perf_sample
            JOIN thread t USING (utid)
            JOIN process p USING (upid)
          ),
          NULL
        )
        WHERE size > 0
        UNION ALL
        SELECT count(*) AS count, 'FirstProcess' AS description
        FROM process
        JOIN experimental_flamegraph(
          'perf',
          NULL,
          '<=7689491063351',
          process.upid,
          NULL,
          NULL
        )
        WHERE pid = 1728 AND size > 0
        UNION ALL
        SELECT count(*) AS count, 'SecondProcess' AS description
        FROM process
        JOIN experimental_flamegraph(
          'perf',
          NULL,
          '<=7689491063351',
          process.upid,
          NULL,
          NULL
        )
        WHERE pid = 703 AND size > 0;
        """,
        out=Csv("""
        "count","description"
        658,"BothProcesses"
        483,"FirstProcess"
        175,"SecondProcess"
        """))

  def test_no_build_id(self):
    return DiffTestBlueprint(
        trace=Path('heap_profile_data_local_tmp.textproto'),
        query="""
        SELECT value FROM stats WHERE name = 'symbolization_tmp_build_id_not_found';
        """,
        out=Csv("""
        "value"
        1
        """))

  def test_no_build_id_multi_machine(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          clock_snapshot {
            primary_trace_clock: BUILTIN_CLOCK_BOOTTIME
            clocks { clock_id: 6 timestamp: 0 }
            clocks { clock_id: 4 timestamp: 0 }
          }
          trusted_uid: 9999
          trusted_packet_sequence_id: 1
        }
        packet {
          interned_data {
            build_ids { iid: 0 str: "" }
            mapping_paths { iid: 0 str: "" }
            function_names { iid: 0 str: "" }
          }
          sequence_flags: 1
          trusted_uid: 9999
          trusted_packet_sequence_id: 3
          trusted_pid: 14809
        }
        packet {
          profile_packet {
            index: 0
            process_dumps {
              heap_name: "libc.malloc"
              sampling_interval_bytes: 1
              orig_sampling_interval_bytes: 1
              samples {
                callstack_id: 1
                self_allocated: 4096
                alloc_count: 1
              }
            }
          }
          interned_data {
            mapping_paths { iid: 1 str: "data" }
            mapping_paths { iid: 2 str: "local" }
            mapping_paths { iid: 3 str: "tmp" }
            mapping_paths { iid: 4 str: "mallocer" }
            build_ids { iid: 1 str: "" }
            mappings {
              iid: 1
              exact_offset: 4096
              start_offset: 0
              start: 418850668544
              end: 418850672640
              load_bias: 0
              build_id: 1
              path_string_ids: 1
              path_string_ids: 2
              path_string_ids: 3
              path_string_ids: 4
            }
            function_names { iid: 1 str: "" }
            frames { iid: 1 function_name_id: 1 mapping_id: 1 rel_pc: 4476 }
            callstacks { iid: 1 frame_ids: 1 }
          }
          trusted_uid: 9999
          trusted_packet_sequence_id: 3
          trusted_pid: 14809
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
          timestamp: 100
          process_tree {
            processes { pid: 2000 ppid: 1 cmdline: "remote_proc" }
          }
          trusted_uid: 9999
          trusted_packet_sequence_id: 1
        }
        packet {
          machine_id: 1001
          clock_snapshot {
            clocks { clock_id: 6 timestamp: 1500 }
            clocks { clock_id: 4 timestamp: 1500 }
          }
          trusted_uid: 9999
          trusted_packet_sequence_id: 1
        }
        packet {
          machine_id: 1001
          interned_data {
            build_ids { iid: 0 str: "" }
            mapping_paths { iid: 0 str: "" }
            function_names { iid: 0 str: "" }
          }
          sequence_flags: 1
          trusted_uid: 9999
          trusted_packet_sequence_id: 3
          trusted_pid: 2000
        }
        packet {
          machine_id: 1001
          profile_packet {
            index: 0
            process_dumps {
              timestamp: 1500
              heap_name: "libc.malloc"
              sampling_interval_bytes: 1
              orig_sampling_interval_bytes: 1
              samples {
                callstack_id: 1
                self_allocated: 4096
                alloc_count: 1
              }
            }
          }
          interned_data {
            mapping_paths { iid: 1 str: "data" }
            mapping_paths { iid: 2 str: "local" }
            mapping_paths { iid: 3 str: "tmp" }
            mapping_paths { iid: 4 str: "with_build_id" }
            build_ids { iid: 1 str: "\001\002\003\004" }
            mappings {
              iid: 1
              exact_offset: 4096
              start_offset: 0
              start: 418850668544
              end: 418850672640
              load_bias: 0
              build_id: 1
              path_string_ids: 1
              path_string_ids: 2
              path_string_ids: 3
              path_string_ids: 4
            }
            function_names { iid: 1 str: "" }
            frames { iid: 1 function_name_id: 1 mapping_id: 1 rel_pc: 4476 }
            callstacks { iid: 1 frame_ids: 1 }
          }
          trusted_uid: 9999
          trusted_packet_sequence_id: 3
          trusted_pid: 2000
        }
        packet {
          machine_id: 1002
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
          machine_id: 1002
          clock_snapshot {
            clocks { clock_id: 6 timestamp: 2000 }
            clocks { clock_id: 4 timestamp: 2000 }
          }
          trusted_uid: 9999
          trusted_packet_sequence_id: 1
        }
        packet {
          machine_id: 1002
          interned_data {
            build_ids { iid: 0 str: "" }
            mapping_paths { iid: 0 str: "" }
            function_names { iid: 0 str: "" }
          }
          sequence_flags: 1
          trusted_uid: 9999
          trusted_packet_sequence_id: 3
          trusted_pid: 24809
        }
        packet {
          machine_id: 1002
          profile_packet {
            index: 0
            process_dumps {
              timestamp: 2000
              heap_name: "libc.malloc"
              sampling_interval_bytes: 1
              orig_sampling_interval_bytes: 1
              samples {
                callstack_id: 1
                self_allocated: 4096
                alloc_count: 1
              }
            }
          }
          interned_data {
            mapping_paths { iid: 1 str: "data" }
            mapping_paths { iid: 2 str: "local" }
            mapping_paths { iid: 3 str: "tmp" }
            mapping_paths { iid: 4 str: "remote_bin" }
            build_ids { iid: 1 str: "" }
            mappings {
              iid: 1
              exact_offset: 4096
              start_offset: 0
              start: 418850668544
              end: 418850672640
              load_bias: 0
              build_id: 1
              path_string_ids: 1
              path_string_ids: 2
              path_string_ids: 3
              path_string_ids: 4
            }
            function_names { iid: 1 str: "" }
            frames { iid: 1 function_name_id: 1 mapping_id: 1 rel_pc: 4476 }
            callstacks { iid: 1 frame_ids: 1 }
          }
          trusted_uid: 9999
          trusted_packet_sequence_id: 3
          trusted_pid: 24809
        }
        """),
        query="""
        SELECT m.raw_id, s.value
        FROM stats s
        LEFT JOIN machine m ON s.machine_id = m.id
        WHERE s.name = 'symbolization_tmp_build_id_not_found'
        ORDER BY m.raw_id;
        """,
        out=Csv("""
        "raw_id","value"
        0,1
        1001,0
        1002,1
        """))

  def test_no_build_id_multi_trace_same_machine(self):
    return DiffTestBlueprint(
        trace=Zip({
            'trace_a.pb':
                TextProto(r"""
                packet {
                  clock_snapshot {
                    primary_trace_clock: BUILTIN_CLOCK_BOOTTIME
                    clocks { clock_id: 6 timestamp: 0 }
                    clocks { clock_id: 4 timestamp: 0 }
                  }
                  trusted_uid: 9999
                  trusted_packet_sequence_id: 1
                }
                packet {
                  interned_data {
                    build_ids { iid: 0 str: "" }
                    mapping_paths { iid: 0 str: "" }
                    function_names { iid: 0 str: "" }
                  }
                  sequence_flags: 1
                  trusted_uid: 9999
                  trusted_packet_sequence_id: 3
                  trusted_pid: 14809
                }
                packet {
                  profile_packet {
                    index: 0
                    process_dumps {
                      heap_name: "libc.malloc"
                      sampling_interval_bytes: 1
                      orig_sampling_interval_bytes: 1
                      samples {
                        callstack_id: 1
                        self_allocated: 4096
                        alloc_count: 1
                      }
                    }
                  }
                  interned_data {
                    mapping_paths { iid: 1 str: "data" }
                    mapping_paths { iid: 2 str: "local" }
                    mapping_paths { iid: 3 str: "tmp" }
                    mapping_paths { iid: 4 str: "mallocer" }
                    build_ids { iid: 1 str: "" }
                    mappings {
                      iid: 1
                      exact_offset: 4096
                      start_offset: 0
                      start: 418850668544
                      end: 418850672640
                      load_bias: 0
                      build_id: 1
                      path_string_ids: 1
                      path_string_ids: 2
                      path_string_ids: 3
                      path_string_ids: 4
                    }
                    function_names { iid: 1 str: "" }
                    frames { iid: 1 function_name_id: 1 mapping_id: 1 rel_pc: 4476 }
                    callstacks { iid: 1 frame_ids: 1 }
                  }
                  trusted_uid: 9999
                  trusted_packet_sequence_id: 3
                  trusted_pid: 14809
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
                  clock_snapshot {
                    clocks { clock_id: 6 timestamp: 1500 }
                    clocks { clock_id: 4 timestamp: 1500 }
                  }
                  trusted_uid: 9999
                  trusted_packet_sequence_id: 1
                }
                packet {
                  machine_id: 1001
                  interned_data {
                    build_ids { iid: 0 str: "" }
                    mapping_paths { iid: 0 str: "" }
                    function_names { iid: 0 str: "" }
                  }
                  sequence_flags: 1
                  trusted_uid: 9999
                  trusted_packet_sequence_id: 3
                  trusted_pid: 2000
                }
                packet {
                  machine_id: 1001
                  profile_packet {
                    index: 0
                    process_dumps {
                      timestamp: 1500
                      heap_name: "libc.malloc"
                      sampling_interval_bytes: 1
                      orig_sampling_interval_bytes: 1
                      samples {
                        callstack_id: 1
                        self_allocated: 4096
                        alloc_count: 1
                      }
                    }
                  }
                  interned_data {
                    mapping_paths { iid: 1 str: "data" }
                    mapping_paths { iid: 2 str: "local" }
                    mapping_paths { iid: 3 str: "tmp" }
                    mapping_paths { iid: 4 str: "with_build_id" }
                    build_ids { iid: 1 str: "\001\002\003\004" }
                    mappings {
                      iid: 1
                      exact_offset: 4096
                      start_offset: 0
                      start: 418850668544
                      end: 418850672640
                      load_bias: 0
                      build_id: 1
                      path_string_ids: 1
                      path_string_ids: 2
                      path_string_ids: 3
                      path_string_ids: 4
                    }
                    function_names { iid: 1 str: "" }
                    frames { iid: 1 function_name_id: 1 mapping_id: 1 rel_pc: 4476 }
                    callstacks { iid: 1 frame_ids: 1 }
                  }
                  trusted_uid: 9999
                  trusted_packet_sequence_id: 3
                  trusted_pid: 2000
                }
                """),
            'trace_b.pb':
                TextProto(r"""
                packet {
                  clock_snapshot {
                    primary_trace_clock: BUILTIN_CLOCK_BOOTTIME
                    clocks { clock_id: 6 timestamp: 0 }
                    clocks { clock_id: 4 timestamp: 0 }
                  }
                  trusted_uid: 9999
                  trusted_packet_sequence_id: 1
                }
                packet {
                  interned_data {
                    build_ids { iid: 0 str: "" }
                    mapping_paths { iid: 0 str: "" }
                    function_names { iid: 0 str: "" }
                  }
                  sequence_flags: 1
                  trusted_uid: 9999
                  trusted_packet_sequence_id: 3
                  trusted_pid: 24809
                }
                packet {
                  profile_packet {
                    index: 0
                    process_dumps {
                      heap_name: "libc.malloc"
                      sampling_interval_bytes: 1
                      orig_sampling_interval_bytes: 1
                      samples {
                        callstack_id: 1
                        self_allocated: 4096
                        alloc_count: 1
                      }
                    }
                  }
                  interned_data {
                    mapping_paths { iid: 1 str: "data" }
                    mapping_paths { iid: 2 str: "local" }
                    mapping_paths { iid: 3 str: "tmp" }
                    mapping_paths { iid: 4 str: "with_build_id" }
                    build_ids { iid: 1 str: "\001\002\003\004" }
                    mappings {
                      iid: 1
                      exact_offset: 4096
                      start_offset: 0
                      start: 418850668544
                      end: 418850672640
                      load_bias: 0
                      build_id: 1
                      path_string_ids: 1
                      path_string_ids: 2
                      path_string_ids: 3
                      path_string_ids: 4
                    }
                    function_names { iid: 1 str: "" }
                    frames { iid: 1 function_name_id: 1 mapping_id: 1 rel_pc: 4476 }
                    callstacks { iid: 1 frame_ids: 1 }
                  }
                  trusted_uid: 9999
                  trusted_packet_sequence_id: 3
                  trusted_pid: 24809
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
                  clock_snapshot {
                    clocks { clock_id: 6 timestamp: 2000 }
                    clocks { clock_id: 4 timestamp: 2000 }
                  }
                  trusted_uid: 9999
                  trusted_packet_sequence_id: 1
                }
                packet {
                  machine_id: 1001
                  interned_data {
                    build_ids { iid: 0 str: "" }
                    mapping_paths { iid: 0 str: "" }
                    function_names { iid: 0 str: "" }
                  }
                  sequence_flags: 1
                  trusted_uid: 9999
                  trusted_packet_sequence_id: 3
                  trusted_pid: 2001
                }
                packet {
                  machine_id: 1001
                  profile_packet {
                    index: 0
                    process_dumps {
                      timestamp: 2000
                      heap_name: "libc.malloc"
                      sampling_interval_bytes: 1
                      orig_sampling_interval_bytes: 1
                      samples {
                        callstack_id: 1
                        self_allocated: 4096
                        alloc_count: 1
                      }
                    }
                  }
                  interned_data {
                    mapping_paths { iid: 1 str: "data" }
                    mapping_paths { iid: 2 str: "local" }
                    mapping_paths { iid: 3 str: "tmp" }
                    mapping_paths { iid: 4 str: "remote_bin" }
                    build_ids { iid: 1 str: "" }
                    mappings {
                      iid: 1
                      exact_offset: 4096
                      start_offset: 0
                      start: 418850668544
                      end: 418850672640
                      load_bias: 0
                      build_id: 1
                      path_string_ids: 1
                      path_string_ids: 2
                      path_string_ids: 3
                      path_string_ids: 4
                    }
                    function_names { iid: 1 str: "" }
                    frames { iid: 1 function_name_id: 1 mapping_id: 1 rel_pc: 4476 }
                    callstacks { iid: 1 frame_ids: 1 }
                  }
                  trusted_uid: 9999
                  trusted_packet_sequence_id: 3
                  trusted_pid: 2001
                }
                """),
        }),
        query="""
        SELECT m.raw_id, tf.name, s.value
        FROM stats s
        LEFT JOIN machine m ON s.machine_id = m.id
        JOIN __intrinsic_trace_file tf ON s.trace_id = tf.id
        WHERE s.name = 'symbolization_tmp_build_id_not_found'
        ORDER BY m.raw_id, tf.name;
        """,
        out=Csv("""
        "raw_id","name","value"
        0,"trace_a.pb",1
        0,"trace_b.pb",0
        1001,"trace_a.pb",0
        1001,"trace_b.pb",1
        """))

  def test_no_build_id_multi_trace_shared_mapping(self):
    shared_trace = TextProto(r"""
        packet {
          clock_snapshot {
            primary_trace_clock: BUILTIN_CLOCK_BOOTTIME
            clocks { clock_id: 6 timestamp: 0 }
            clocks { clock_id: 4 timestamp: 0 }
          }
          trusted_uid: 9999
          trusted_packet_sequence_id: 1
        }
        packet {
          profile_packet {
            index: 0
            strings { iid: 1 str: "data" }
            strings { iid: 2 str: "local" }
            strings { iid: 3 str: "tmp" }
            strings { iid: 4 str: "shared_bin" }
            strings { iid: 5 str: "foo" }
            mappings {
              iid: 1
              exact_offset: 4096
              start_offset: 0
              start: 418850668544
              end: 418850672640
              load_bias: 0
              build_id: 0
              path_string_ids: 1
              path_string_ids: 2
              path_string_ids: 3
              path_string_ids: 4
            }
            frames { iid: 1 function_name_id: 5 mapping_id: 1 rel_pc: 4476 }
            callstacks { iid: 1 frame_ids: 1 }
            process_dumps {
              pid: 14809
              heap_name: "libc.malloc"
              sampling_interval_bytes: 1
              orig_sampling_interval_bytes: 1
              samples {
                callstack_id: 1
                self_allocated: 4096
                alloc_count: 1
              }
            }
          }
          trusted_uid: 9999
          trusted_packet_sequence_id: 3
          trusted_pid: 14809
        }
        """)
    return DiffTestBlueprint(
        trace=Zip({
            'trace_a.pb': shared_trace,
            'trace_b.pb': shared_trace,
        }),
        query="""
        SELECT
          m.raw_id,
          tf.name,
          s.value,
          (SELECT COUNT(*) FROM stack_profile_mapping) AS mapping_count
        FROM stats s
        LEFT JOIN machine m ON s.machine_id = m.id
        JOIN __intrinsic_trace_file tf ON s.trace_id = tf.id
        WHERE s.name = 'symbolization_tmp_build_id_not_found'
        ORDER BY m.raw_id, tf.name;
        """,
        out=Csv("""
        "raw_id","name","value","mapping_count"
        0,"trace_a.pb",1,1
        0,"trace_b.pb",1,1
        """))
