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

from python.generators.diff_tests.testing import Path
from python.generators.diff_tests.testing import Csv
from python.generators.diff_tests.testing import DiffTestBlueprint
from python.generators.diff_tests.testing import TestSuite
from python.generators.diff_tests.testing import TextProto


# Tests a simple ProtoVM program that consumes surfaceflinger_transaction packets
# as patches and applies them to surfaceflinger_layers_snapshot packets.
# See protovm_incremental_tracing.textproto for more details.
class ProtoVmIncrementalTracing(TestSuite):

  def test_timestamps(self):
    return DiffTestBlueprint(
        trace=Path('protovm_incremental_tracing.textproto'),
        query="""
        SELECT
          id, ts
        FROM
          surfaceflinger_layers_snapshot LIMIT 2;
        """,
        out=Csv("""
        "id","ts"
        0,2749532000001
        1,2749555000001
        """))

  def test_vsync_id(self):
    return DiffTestBlueprint(
        trace=Path('protovm_incremental_tracing.textproto'),
        query="""
        SELECT
          args.display_value
        FROM
          surfaceflinger_layers_snapshot AS sfs JOIN args ON sfs.arg_set_id = args.arg_set_id
        WHERE args.key = "vsync_id"
        ORDER BY sfs.id;
        """,
        out=Csv("""
        "display_value"
        "24776"
        "24805"
        """))

  def test_where(self):
    return DiffTestBlueprint(
        trace=Path('protovm_incremental_tracing.textproto'),
        query="""
        SELECT
          args.display_value
        FROM
          surfaceflinger_layers_snapshot AS sfs JOIN args ON sfs.arg_set_id = args.arg_set_id
        WHERE args.key = "where"
        ORDER BY sfs.id;
        """,
        out=Csv("""
        "display_value"
        "value set in initial state and never touched by the ProtoVM"
        "value set in initial state and never touched by the ProtoVM"
        """))

  def test_creation_error(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          protovms {
            instance {
              program {
                instructions {}
              }
              memory_limit_kb: 1
              producer_id: 10
            }
          }
        }
        """),
        query="""
        SELECT name, severity, value
        FROM stats
        WHERE name IN ('protovm_creation_error', 'protovm_registration_error')
        ORDER BY name;
        """,
        out=Csv("""
        "name","severity","value"
        "protovm_creation_error","error",1
        "protovm_registration_error","error",0
        """))

  def test_proto_content_records_raw_patch(self):
    return DiffTestBlueprint(
        trace=Path('protovm_incremental_tracing.textproto'),
        query="""
        SELECT path, total_size, count
        FROM experimental_proto_content
        WHERE path LIKE '%surfaceflinger%'
        ORDER BY path;
        """,
        out=Csv("""
        "path","total_size","count"
        "TracePacket.#protovms.ProtoVms.#instance.Instance.#state.TracePacket.#surfaceflinger_layers_snapshot.LayersSnapshotProto",2,1
        "TracePacket.#protovms.ProtoVms.#instance.Instance.#state.TracePacket.#surfaceflinger_layers_snapshot.LayersSnapshotProto.#where.string",59,1
        "TracePacket.#surfaceflinger_transactions.TransactionTraceEntry",6,3
        "TracePacket.#surfaceflinger_transactions.TransactionTraceEntry.#elapsed_realtime_nanos.int64",13,3
        "TracePacket.#surfaceflinger_transactions.TransactionTraceEntry.#vsync_id.int64",7,3
        """))

  # The expanded VM state sets SEQ_NEEDS_INCREMENTAL_STATE while the raw patch
  # does not, so seeing skipped_packet='invalid_incremental_state' proves
  # ProtoVM expanded the patch and the skipped path analyzed the raw bytes.
  def test_proto_content_records_raw_patch_when_skipped(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          trace_provenance {
            buffers {
              sequences { id: 1 producer_id: 10 }
            }
          }
        }
        packet {
          protovms {
            instance {
              program {
                instructions {
                  select {
                    relative_path { field_id: 94 }
                    relative_path { field_id: 2 }
                  }
                  nested_instructions {
                    select {
                      cursor: VM_CURSOR_DST
                      create_if_not_exist: true
                      relative_path { field_id: 93 }
                      relative_path { field_id: 8 }
                    }
                    nested_instructions { set {} }
                  }
                }
              }
              memory_limit_kb: 1
              producer_id: 10
              state {
                sequence_flags: 2  # SEQ_NEEDS_INCREMENTAL_STATE
                [com.android.internal.FrameworksNativeWinscopeTracePacket.surfaceflinger_layers_snapshot] {
                  where: "initial state"
                }
              }
            }
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          [com.android.internal.FrameworksNativeWinscopeTracePacket.surfaceflinger_transactions] {
            vsync_id: 42
          }
        }
        """),
        query="""
        SELECT content.path, content.total_size, content.count
        FROM experimental_proto_content AS content
        JOIN experimental_proto_path AS frame ON content.path_id = frame.id
        JOIN experimental_proto_path AS root ON frame.parent_id = root.id
        WHERE EXTRACT_ARG(root.arg_set_id, 'skipped_packet') =
            'invalid_incremental_state'
        ORDER BY content.path;
        """,
        out=Csv("""
        "path","total_size","count"
        "TracePacket.#surfaceflinger_transactions.TransactionTraceEntry",1,1
        "TracePacket.#trusted_packet_sequence_id.uint32",1,1
        """))
