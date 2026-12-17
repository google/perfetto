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

import zlib

from python.generators.diff_tests.testing import Csv
from python.generators.diff_tests.testing import DiffTestBlueprint
from python.generators.diff_tests.testing import Path
from python.generators.diff_tests.testing import TestSuite
from python.generators.diff_tests.testing import TextProto


def _compressed_packets(trace_bytes):
  escaped = ''.join('\\%03o' % b for b in zlib.compress(trace_bytes))
  return 'packet { compressed_packets: "%s" }' % escaped


# Builds a valid Trace containing one TracePacket with timestamp=100 and a
# 100-byte surfaceflinger_transactions payload (field 94). The serialized inner
# TracePacket is 105 bytes and compresses far smaller with zlib.
def _compressed_sf_transactions_trace():
  payload = b'\x08\x01' * 50  # elapsed_realtime_nanos: 1 repeated (100 bytes)
  inner_packet = b'\x40\x64' + b'\xf2\x05\x64' + payload  # 2 + 3 + 100 = 105
  trace = bytes([0x0a, len(inner_packet)]) + inner_packet
  return _compressed_packets(trace)


class WinscopeBufferStats(TestSuite):

  def test_all_winscope_types(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1
          [com.android.internal.FrameworksNativeWinscopeTracePacket.surfaceflinger_layers_snapshot] {}
        }
        packet {
          timestamp: 2
          [com.android.internal.FrameworksNativeWinscopeTracePacket.winscope_extensions] {
            [com.android.internal.FrameworksNativeWinscopeExtensions.surfaceflinger_layers_patch] {}
          }
        }
        packet {
          timestamp: 3
          [com.android.internal.FrameworksNativeWinscopeTracePacket.surfaceflinger_transactions] {}
        }
        packet {
          timestamp: 4
          [com.android.internal.FrameworksBaseWinscopeTracePacket.shell_transition] {}
        }
        packet {
          timestamp: 5
          [com.android.internal.FrameworksBaseWinscopeTracePacket.shell_handler_mappings] {}
        }
        packet {
          timestamp: 6
          [com.android.internal.FrameworksNativeWinscopeTracePacket.protolog_message] {}
        }
        packet {
          timestamp: 7
          [com.android.internal.FrameworksNativeWinscopeTracePacket.protolog_viewer_config] {}
        }
        packet {
          timestamp: 8
          [com.android.internal.FrameworksNativeWinscopeTracePacket.winscope_extensions] {
            [com.android.internal.FrameworksBaseWinscopeExtensions.inputmethod_clients] {}
          }
        }
        packet {
          timestamp: 9
          [com.android.internal.FrameworksNativeWinscopeTracePacket.winscope_extensions] {
            [com.android.internal.FrameworksBaseWinscopeExtensions.inputmethod_manager_service] {}
          }
        }
        packet {
          timestamp: 10
          [com.android.internal.FrameworksNativeWinscopeTracePacket.winscope_extensions] {
            [com.android.internal.FrameworksBaseWinscopeExtensions.inputmethod_service] {}
          }
        }
        packet {
          timestamp: 11
          [com.android.internal.FrameworksNativeWinscopeTracePacket.winscope_extensions] {
            [com.android.internal.FrameworksBaseWinscopeExtensions.viewcapture] {}
          }
        }
        packet {
          timestamp: 12
          [com.android.internal.FrameworksNativeWinscopeTracePacket.winscope_extensions] {
            [com.android.internal.FrameworksBaseWinscopeExtensions.windowmanager] {}
          }
        }
        packet {
          timestamp: 13
          [com.android.internal.FrameworksNativeWinscopeTracePacket.winscope_extensions] {
            [com.android.internal.FrameworksBaseWinscopeExtensions.windowmanager_patch] {}
          }
        }
        packet {
          timestamp: 14
          [com.android.internal.FrameworksNativeWinscopeTracePacket.winscope_extensions] {
            [com.android.internal.FrameworksNativeWinscopeExtensions.android_input_event] {
              dispatcher_motion_event {}
            }
          }
        }
        packet {
          timestamp: 15
          [com.android.internal.FrameworksNativeWinscopeTracePacket.winscope_extensions] {
            [com.android.internal.FrameworksNativeWinscopeExtensions.android_input_event] {
              dispatcher_motion_event_redacted {}
            }
          }
        }
        packet {
          timestamp: 16
          [com.android.internal.FrameworksNativeWinscopeTracePacket.winscope_extensions] {
            [com.android.internal.FrameworksNativeWinscopeExtensions.android_input_event] {
              dispatcher_key_event {}
            }
          }
        }
        packet {
          timestamp: 17
          [com.android.internal.FrameworksNativeWinscopeTracePacket.winscope_extensions] {
            [com.android.internal.FrameworksNativeWinscopeExtensions.android_input_event] {
              dispatcher_window_dispatch_event {}
            }
          }
        }
        packet {
          timestamp: 18
          [com.android.internal.FrameworksNativeWinscopeTracePacket.winscope_extensions] {
            [com.android.internal.FrameworksNativeWinscopeExtensions.android_input_event] {
              dispatcher_window_dispatch_event_redacted {}
            }
          }
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.winscope.buffer_stats;
        SELECT
          trace_id,
          machine_id,
          trace_type,
          packet_count,
          size_bytes > 0 AS has_bytes,
          protovm_state_bytes
        FROM android_winscope_buffer_stats
        ORDER BY trace_type;
        """,
        out=Csv("""
        "trace_id","machine_id","trace_type","packet_count","has_bytes","protovm_state_bytes"
        0,0,"input_event_dispatch",2,1,0
        0,0,"input_key_events",1,1,0
        0,0,"input_motion_events",2,1,0
        0,0,"inputmethod_clients",1,1,0
        0,0,"inputmethod_manager_service",1,1,0
        0,0,"inputmethod_service",1,1,0
        0,0,"protolog",1,1,0
        0,0,"protolog_viewer_config",1,1,0
        0,0,"surfaceflinger_layers_snapshot",2,1,0
        0,0,"surfaceflinger_transactions",1,1,0
        0,0,"viewcapture",1,1,0
        0,0,"window_manager",2,1,0
        0,0,"window_manager_shell_transitions",2,1,0
        """),
    )

  def test_protovm_raw_patch_and_state(self):
    # protovm_incremental_tracing.textproto stores a
    # surfaceflinger_layers_snapshot in protovms.instance.state and feeds 3
    # surfaceflinger_transactions packets (2 expanded by ProtoVM into
    # surfaceflinger_layers_snapshot). Verify patches are counted at their raw
    # pre-ProtoVM type/size and instance state bytes are attributed separately.
    return DiffTestBlueprint(
        trace=Path('protovm_incremental_tracing.textproto'),
        query="""
        INCLUDE PERFETTO MODULE android.winscope.buffer_stats;
        SELECT
          trace_type,
          packet_count,
          size_bytes,
          protovm_state_bytes
        FROM android_winscope_buffer_stats
        ORDER BY trace_type;
        """,
        out=Csv("""
        "trace_type","packet_count","size_bytes","protovm_state_bytes"
        "surfaceflinger_layers_snapshot",0,0,64
        "surfaceflinger_transactions",3,77,0
        """),
    )

  def test_protovm_wm_and_vc_state_only_materialized(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          protovms {
            instance {
              state {
                [com.android.internal.FrameworksNativeWinscopeTracePacket.winscope_extensions] {
                  [com.android.internal.FrameworksBaseWinscopeExtensions.windowmanager] {}
                }
              }
            }
            instance {
              state {
                [com.android.internal.FrameworksNativeWinscopeTracePacket.winscope_extensions] {
                  [com.android.internal.FrameworksBaseWinscopeExtensions.viewcapture] {}
                }
              }
            }
          }
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.winscope.buffer_stats;
        SELECT
          trace_type,
          packet_count,
          size_bytes,
          protovm_state_bytes > 0 AS has_state
        FROM android_winscope_buffer_stats
        ORDER BY trace_type;
        """,
        out=Csv("""
        "trace_type","packet_count","size_bytes","has_state"
        "viewcapture",0,0,1
        "window_manager",0,0,1
        """),
    )

  def test_skipped_incremental_state_counted(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 10
          trusted_packet_sequence_id: 99
          sequence_flags: 2  # SEQ_NEEDS_INCREMENTAL_STATE
          [com.android.internal.FrameworksNativeWinscopeTracePacket.protolog_message] {}
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.winscope.buffer_stats;
        SELECT trace_type, packet_count, size_bytes > 0 AS has_bytes
        FROM android_winscope_buffer_stats;
        """,
        out=Csv("""
        "trace_type","packet_count","has_bytes"
        "protolog",1,1
        """),
    )

  def test_compressed_packet_counted_decompressed(self):
    return DiffTestBlueprint(
        trace=TextProto(_compressed_sf_transactions_trace()),
        query="""
        INCLUDE PERFETTO MODULE android.winscope.buffer_stats;
        SELECT trace_type, packet_count, size_bytes, protovm_state_bytes
        FROM android_winscope_buffer_stats;
        """,
        out=Csv("""
        "trace_type","packet_count","size_bytes","protovm_state_bytes"
        "surfaceflinger_transactions",1,105,0
        """),
    )

  def test_interned_data_and_non_winscope_ignored(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        # Standalone ProtoLog interned_data -> counted once.
        packet {
          timestamp: 1
          trusted_packet_sequence_id: 1
          sequence_flags: 1
          interned_data {
            [com.android.internal.FrameworksNativeInternedData.protolog_string_args] {
              iid: 1
              str: "arg"
            }
          }
        }
        # Standalone ViewCapture interned_data -> counted once.
        packet {
          timestamp: 2
          trusted_packet_sequence_id: 2
          sequence_flags: 1
          interned_data {
            [com.android.internal.FrameworksBaseInternedData.viewcapture_package_name] {
              iid: 1
              str: "com.example"
            }
          }
        }
        # Co-located ProtoLog message + interned_data -> counted once.
        packet {
          timestamp: 3
          trusted_packet_sequence_id: 1
          [com.android.internal.FrameworksNativeWinscopeTracePacket.protolog_message] {}
          interned_data {
            [com.android.internal.FrameworksNativeInternedData.protolog_stacktrace] {
              iid: 2
              str: "trace"
            }
          }
        }
        # TrackEvent carrying interned_data -> skipped on fast path.
        packet {
          timestamp: 4
          trusted_packet_sequence_id: 3
          track_event {}
          interned_data {
            [com.android.internal.FrameworksNativeInternedData.protolog_string_args] {
              iid: 3
              str: "ignored"
            }
          }
        }
        # Non-Winscope payload carrying interned_data -> skipped (no scan).
        packet {
          timestamp: 5
          trusted_packet_sequence_id: 4
          for_testing { seq_value: 1 }
          interned_data {
            [com.android.internal.FrameworksNativeInternedData.protolog_string_args] {
              iid: 4
              str: "ignored"
            }
          }
        }
        # Standalone non-Winscope interned_data -> ignored.
        packet {
          timestamp: 6
          trusted_packet_sequence_id: 5
          interned_data {
            event_names { iid: 1 name: "ev" }
          }
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.winscope.buffer_stats;
        SELECT trace_type, packet_count, size_bytes > 0 AS has_bytes
        FROM android_winscope_buffer_stats
        ORDER BY trace_type;
        """,
        out=Csv("""
        "trace_type","packet_count","has_bytes"
        "protolog",2,1
        "viewcapture",1,1
        """),
    )

  def test_empty_on_non_winscope_trace(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1
          trusted_packet_sequence_id: 1
          track_event {}
        }
        packet {
          timestamp: 2
          ftrace_events { cpu: 0 }
        }
        packet {
          timestamp: 3
          trusted_packet_sequence_id: 2
          perf_sample {}
          interned_data {
            event_names { iid: 1 name: "ev" }
          }
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE android.winscope.buffer_stats;
        SELECT COUNT(*) AS cnt FROM android_winscope_buffer_stats;
        """,
        out=Csv("""
        "cnt"
        0
        """),
    )
