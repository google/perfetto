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

from python.generators.trace_processor_table.public import Column as C
from python.generators.trace_processor_table.public import CppInt64
from python.generators.trace_processor_table.public import CppString
from python.generators.trace_processor_table.public import CppTableId
from python.generators.trace_processor_table.public import Table
from python.generators.trace_processor_table.public import TableDoc
from src.trace_processor.tables.metadata_tables import MACHINE_TABLE
from src.trace_processor.tables.metadata_tables import TRACE_FILE_TABLE

WINSCOPE_BUFFER_STATS_TABLE = Table(
    python_module=__file__,
    class_name='WinscopeBufferStatsTable',
    sql_name='__intrinsic_winscope_buffer_stats',
    columns=[
        C('trace_id', CppTableId(TRACE_FILE_TABLE)),
        C('machine_id', CppTableId(MACHINE_TABLE)),
        C('trace_type', CppString()),
        C('packet_count', CppInt64()),
        C('size_bytes', CppInt64()),
        C('protovm_state_bytes', CppInt64()),
    ],
    tabledoc=TableDoc(
        doc='''
          Per-trace-type Winscope packet counts and raw (pre-ProtoVM,
          post-decompression) byte sizes, including packets skipped due to
          invalid incremental state. One row per non-empty
          (trace_id, machine_id, trace_type) tuple; empty on traces without
          Winscope data.
        ''',
        group='Winscope',
        columns={
            'trace_id': 'Trace file identifier.',
            'machine_id': 'Machine identifier.',
            'trace_type': 'Winscope trace type name (e.g. "protolog", '
                          '"surfaceflinger_layers_snapshot").',
            'packet_count': 'Number of raw packets attributed to this trace '
                            'type (excluding ProtoVM instance packets).',
            'size_bytes': 'Total serialized size in bytes of raw packets '
                          'attributed to this trace type before ProtoVM '
                          'expansion and after compressed-bundle inflation.',
            'protovm_state_bytes': 'Total serialized bytes of materialized '
                                   'ProtoVM base state blobs attributed to '
                                   'this trace type.',
        },
    ),
)

# Keep this list sorted.
ALL_TABLES = [
    WINSCOPE_BUFFER_STATS_TABLE,
]
