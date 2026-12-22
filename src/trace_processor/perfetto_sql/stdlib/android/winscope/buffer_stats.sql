--
-- Copyright 2026 The Android Open Source Project
--
-- Licensed under the Apache License, Version 2.0 (the "License");
-- you may not use this file except in compliance with the License.
-- You may obtain a copy of the License at
--
--     https://www.apache.org/licenses/LICENSE-2.0
--
-- Unless required by applicable law or agreed to in writing, software
-- distributed under the License is distributed on an "AS IS" BASIS,
-- WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
-- See the License for the specific language governing permissions and
-- limitations under the License.

-- Per-trace-type Winscope packet counts and raw (pre-ProtoVM,
-- post-decompression) byte sizes, including packets skipped due to invalid
-- incremental state. Contains one row per non-empty
-- (trace_id, machine_id, trace_type) tuple.
CREATE PERFETTO VIEW android_winscope_buffer_stats(
  -- Row id.
  id ID,
  -- Trace file identifier.
  trace_id LONG,
  -- Machine identifier.
  machine_id JOINID(machine.id),
  -- Winscope trace type name (e.g. 'protolog', 'surfaceflinger_layers_snapshot').
  trace_type STRING,
  -- Number of raw packets attributed to this trace type (excluding ProtoVM
  -- instance packets).
  packet_count LONG,
  -- Total serialized size in bytes of raw packets attributed to this trace type
  -- before ProtoVM expansion and after compressed-bundle inflation.
  size_bytes LONG,
  -- Total serialized bytes of materialized ProtoVM base state blobs attributed
  -- to this trace type.
  protovm_state_bytes LONG
)
AS
SELECT
  id,
  trace_id,
  machine_id,
  trace_type,
  packet_count,
  size_bytes,
  protovm_state_bytes
FROM __intrinsic_winscope_buffer_stats;
