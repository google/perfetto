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

import struct

from python.generators.diff_tests.testing import Csv, TextProto, Zip
from python.generators.diff_tests.testing import DiffTestBlueprint
from python.generators.diff_tests.testing import TestSuite

_COUNTERS_QUERY = """
SELECT
  c.ts,
  t.name,
  CAST(c.value AS INTEGER) AS value
FROM counter c
JOIN process_counter_track t ON c.track_id = t.id
WHERE t.name GLOB 'vulkan.mem.*'
ORDER BY c.ts, c.id;
"""

_APP_USAGE_COUNTERS_QUERY = """
SELECT
  c.ts,
  t.name,
  CAST(c.value AS INTEGER) AS value
FROM counter c
JOIN process_counter_track t ON c.track_id = t.id
WHERE t.name GLOB 'vulkan.mem.app.usage.*'
ORDER BY c.ts, c.id;
"""

_USAGE_COUNTERS_QUERY = """
SELECT
  c.ts,
  t.name,
  CAST(c.value AS INTEGER) AS value
FROM counter c
JOIN process_counter_track t ON c.track_id = t.id
WHERE t.name GLOB 'vulkan.mem.app.usage.*'
   OR t.name GLOB 'vulkan.mem.driver.usage.*'
ORDER BY c.ts, c.id;
"""

_CLUSTERS_QUERY = """
SELECT
  id,
  cluster
FROM vulkan_memory_allocations
ORDER BY id;
"""


def _encode_varint(value: int) -> bytes:
  if value < 0:
    value &= (1 << 64) - 1
  encoded = bytearray()
  while value >= 0x80:
    encoded.append((value & 0x7F) | 0x80)
    value >>= 7
  encoded.append(value)
  return bytes(encoded)


def _varint_field(field_number: int, value: int) -> bytes:
  return _encode_varint(field_number << 3) + _encode_varint(value)


def _fixed64_field(field_number: int, value: int) -> bytes:
  return _encode_varint((field_number << 3) | 1) + struct.pack('<Q', value)


def _bytes_field(field_number: int, payload: bytes) -> bytes:
  return (_encode_varint((field_number << 3) | 2) +
          _encode_varint(len(payload)) + payload)


def _make_vulkan_packet(
    ts: int,
    source: int,
    op: int,
    dm: int,
    obj: int,
    size: int,
    offset=None,
    usage_flags: int = 0,
    pid: int = 42,
    allocation_scope=None,
    interned_keys=None,
    cluster_ann=None,
) -> bytes:
  vme = bytearray()
  vme += _varint_field(1, source)
  vme += _varint_field(2, op)
  vme += _varint_field(3, ts)
  vme += _varint_field(4, pid)
  vme += _fixed64_field(16, 0x1000)
  if dm != 0:
    vme += _fixed64_field(17, dm)
  if obj != 0:
    vme += _fixed64_field(20, obj)
  vme += _varint_field(6, size)
  if allocation_scope is not None:
    vme += _varint_field(8, allocation_scope)
  if cluster_ann is not None:
    ann = _varint_field(1, cluster_ann[0]) + _varint_field(4, cluster_ann[1])
    vme += _bytes_field(9, ann)
  if offset is not None:
    vme += _varint_field(21, offset)
  if usage_flags:
    vme += _varint_field(23, usage_flags)

  pkt = bytearray()
  pkt += _varint_field(8, ts)
  pkt += _varint_field(10, 1)
  if interned_keys:
    pkt += _varint_field(13, 1)
    idata = bytearray()
    for iid, s in interned_keys:
      entry = _varint_field(1, iid) + _bytes_field(2, s.encode('utf-8'))
      idata += _bytes_field(22, entry)
    pkt += _bytes_field(12, bytes(idata))
  pkt += _bytes_field(62, bytes(vme))
  return _bytes_field(1, bytes(pkt))


class GraphicsVulkanMemory(TestSuite):

  def test_vulkan_memory_clustering_from_flags(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 1000
            pid: 42
            device_memory: 0x1000
            object_handle: 0x1000
            memory_size: 16777216
            memory_property_flags: 0x2
          }
        }
        packet {
          timestamp: 1100
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1100
            pid: 42
            device_memory: 0x1000
            object_handle: 0x2001
            memory_size: 4096
            usage_flags: 0x1
          }
        }
        packet {
          timestamp: 1200
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1200
            pid: 42
            device_memory: 0x1000
            object_handle: 0x2002
            memory_size: 8192
            usage_flags: 0x82
          }
        }
        packet {
          timestamp: 1300
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 1300
            pid: 42
            device_memory: 0x3000
            object_handle: 0x3000
            memory_size: 4194304
            memory_property_flags: 0x10
          }
        }
        packet {
          timestamp: 1400
          vulkan_memory_event {
            source: SOURCE_IMAGE
            operation: OP_BIND
            timestamp: 1400
            pid: 42
            device_memory: 0x3000
            object_handle: 0x4001
            memory_size: 2097152
            usage_flags: 0x14
          }
        }
        packet {
          timestamp: 1500
          vulkan_memory_event {
            source: SOURCE_DRIVER
            operation: OP_CREATE
            timestamp: 1500
            pid: 42
            device_memory: 0x9001
            memory_size: 1024
          }
        }
        """),
        query=_CLUSTERS_QUERY,
        out=Csv("""
          "id","cluster"
          0,"unbound_memory"
          1,"staging_transfer"
          2,"geometry_mesh"
          3,"unbound_memory"
          4,"transient_memoryless"
          5,"driver"
        """))

  def test_vulkan_memory_live_handle_reuse_resets_legacy_counters(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 1000
            pid: 42
            device_memory: 0x1000
            object_handle: 0x1000
            memory_size: 1000
            memory_type: 1
          }
        }
        packet {
          timestamp: 1100
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1100
            pid: 42
            device_memory: 0x1000
            object_handle: 0x2001
            memory_size: 400
            memory_type: 1
            usage_flags: 0x80
          }
        }
        packet {
          timestamp: 1200
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 1200
            pid: 42
            device_memory: 0x1000
            object_handle: 0x1000
            memory_size: 700
            memory_type: 2
          }
        }
        packet {
          timestamp: 1300
          vulkan_memory_event {
            source: SOURCE_DRIVER
            operation: OP_CREATE
            timestamp: 1300
            pid: 42
            device_memory: 0x9001
            memory_size: 500
            allocation_scope: SCOPE_COMMAND
          }
        }
        packet {
          timestamp: 1400
          vulkan_memory_event {
            source: SOURCE_DRIVER
            operation: OP_CREATE
            timestamp: 1400
            pid: 42
            device_memory: 0x9001
            memory_size: 300
            allocation_scope: SCOPE_OBJECT
          }
        }
        """),
        query=_COUNTERS_QUERY,
        out=Csv("""
          "ts","name","value"
          1000,"vulkan.mem.device.memory.type.1.allocation",1000
          1000,"vulkan.mem.app.usage.unbound_memory",1000
          1100,"vulkan.mem.device.memory.type.1.bind",400
          1100,"vulkan.mem.app.usage.geometry_mesh",400
          1100,"vulkan.mem.app.usage.unbound_memory",600
          1200,"vulkan.mem.device.memory.type.1.allocation",0
          1200,"vulkan.mem.device.memory.type.2.allocation",700
          1200,"vulkan.mem.device.memory.type.1.bind",0
          1200,"vulkan.mem.app.usage.unbound_memory",700
          1200,"vulkan.mem.app.usage.geometry_mesh",0
          1300,"vulkan.mem.driver.scope.COMMAND",500
          1300,"vulkan.mem.driver.usage.driver",500
          1400,"vulkan.mem.driver.scope.COMMAND",0
          1400,"vulkan.mem.driver.scope.OBJECT",300
          1400,"vulkan.mem.driver.usage.driver",300
        """))

  def test_vulkan_memory_counters_overlap_and_fallback(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          trusted_packet_sequence_id: 1
          sequence_flags: 1
          timestamp: 900
          interned_data {
            vulkan_memory_keys { iid: 1 str: "offset" }
            vulkan_memory_keys { iid: 2 str: "object_type" }
            vulkan_memory_keys { iid: 3 str: "cluster" }
            vulkan_memory_keys { iid: 4 str: "geometry_mesh" }
          }
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 900
            pid: 42
            device_memory: 0x1000
            object_handle: 0x1000
            memory_size: 1000
            memory_property_flags: 0x2
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 1000
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1000
            pid: 42
            device_memory: 0x1000
            object_handle: 0x2001
            memory_size: 500
            offset: 100
            usage_flags: 0x1
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 1100
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1100
            pid: 42
            device_memory: 0x1000
            object_handle: 0x2002
            memory_size: 500
            annotations { key_iid: 1 int_value: 300 }
            annotations { key_iid: 3 string_iid: 4 }
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 1200
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_DESTROY_BOUND
            timestamp: 1200
            pid: 42
            device_memory: 0x1000
            object_handle: 0x2001
            memory_size: 500
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 1300
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_DESTROY_BOUND
            timestamp: 1300
            pid: 42
            device_memory: 0x1000
            object_handle: 0x2002
            memory_size: 500
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 1400
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 1400
            pid: 42
            device_memory: 0x1000
            object_handle: 0x1000
            memory_size: 2000
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 1500
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1500
            pid: 42
            device_memory: 0x1000
            object_handle: 0x2003
            memory_size: 256
            usage_flags: 0x1
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 1600
          vulkan_memory_event {
            source: SOURCE_DRIVER
            operation: OP_CREATE
            timestamp: 1600
            pid: 42
            device_memory: 0x9001
            memory_size: 2048
            usage_flags: 0x4
            annotations { key_iid: 2 int_value: 10 }
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 1700
          vulkan_memory_event {
            source: SOURCE_DRIVER
            operation: OP_DESTROY
            timestamp: 1700
            pid: 42
            device_memory: 0x9001
            memory_size: 2048
          }
        }
        """),
        query="""
        SELECT
          c.ts,
          t.name,
          CAST(c.value AS INTEGER) AS value,
          (SELECT cluster FROM vulkan_memory_allocations WHERE timestamp = c.ts LIMIT 1) AS row_cluster
        FROM counter c
        JOIN process_counter_track t ON c.track_id = t.id
        WHERE t.name GLOB 'vulkan.mem.app.usage.*'
           OR t.name GLOB 'vulkan.mem.driver.usage.*'
        ORDER BY c.ts, c.id;
        """,
        out=Csv("""
          "ts","name","value","row_cluster"
          900,"vulkan.mem.app.usage.unbound_memory",1000,"unbound_memory"
          1000,"vulkan.mem.app.usage.staging_transfer",500,"staging_transfer"
          1000,"vulkan.mem.app.usage.unbound_memory",500,"staging_transfer"
          1100,"vulkan.mem.app.usage.geometry_mesh",500,"geometry_mesh"
          1100,"vulkan.mem.app.usage.unbound_memory",300,"geometry_mesh"
          1200,"vulkan.mem.app.usage.staging_transfer",0,"staging_transfer"
          1200,"vulkan.mem.app.usage.unbound_memory",500,"staging_transfer"
          1300,"vulkan.mem.app.usage.geometry_mesh",0,"geometry_mesh"
          1300,"vulkan.mem.app.usage.unbound_memory",1000,"geometry_mesh"
          1400,"vulkan.mem.app.usage.unbound_memory",2000,"unbound_memory"
          1500,"vulkan.mem.app.usage.general_buffer",256,"general_buffer"
          1500,"vulkan.mem.app.usage.unbound_memory",1744,"general_buffer"
          1600,"vulkan.mem.driver.usage.static_texture",2048,"static_texture"
          1700,"vulkan.mem.driver.usage.static_texture",0,"static_texture"
        """))

  def test_vulkan_memory_freed_block_releases_bindings(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 1000
            pid: 42
            device_memory: 0x1000
            object_handle: 0x1000
            memory_size: 1000
            memory_type: 1
          }
        }
        packet {
          timestamp: 1100
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1100
            pid: 42
            device_memory: 0x1000
            object_handle: 0x2001
            memory_size: 400
            memory_type: 1
            usage_flags: 0x80
          }
        }
        packet {
          timestamp: 1200
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_DESTROY
            timestamp: 1200
            pid: 42
            device_memory: 0x1000
            object_handle: 0x1000
            memory_size: 1000
            memory_type: 1
          }
        }
        packet {
          timestamp: 1300
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 1300
            pid: 42
            device_memory: 0x1000
            object_handle: 0x1000
            memory_size: 1000
            memory_type: 1
          }
        }
        packet {
          timestamp: 1400
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_DESTROY_BOUND
            timestamp: 1400
            pid: 42
            device_memory: 0x1000
            object_handle: 0x2001
            memory_size: 400
            memory_type: 1
          }
        }
        """),
        query="""
        SELECT
          c.ts,
          t.name,
          CAST(c.value AS INTEGER) AS value
        FROM counter c
        JOIN process_counter_track t ON c.track_id = t.id
        WHERE t.name GLOB 'vulkan.mem.app.usage.*'
           OR t.name GLOB 'vulkan.mem.device.memory.type.*'
        ORDER BY c.ts, c.id;
        """,
        out=Csv("""
          "ts","name","value"
          1000,"vulkan.mem.device.memory.type.1.allocation",1000
          1000,"vulkan.mem.app.usage.unbound_memory",1000
          1100,"vulkan.mem.device.memory.type.1.bind",400
          1100,"vulkan.mem.app.usage.geometry_mesh",400
          1100,"vulkan.mem.app.usage.unbound_memory",600
          1200,"vulkan.mem.device.memory.type.1.allocation",0
          1200,"vulkan.mem.device.memory.type.1.bind",0
          1200,"vulkan.mem.app.usage.unbound_memory",0
          1200,"vulkan.mem.app.usage.geometry_mesh",0
          1300,"vulkan.mem.device.memory.type.1.allocation",1000
          1300,"vulkan.mem.app.usage.unbound_memory",1000
        """))

  def test_vulkan_memory_multi_process_isolation(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 1000
            pid: 42
            device_memory: 0x1000
            object_handle: 0x1000
            memory_size: 1000
            memory_type: 1
          }
        }
        packet {
          timestamp: 1100
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 1100
            pid: 99
            device_memory: 0x1000
            object_handle: 0x1000
            memory_size: 2000
            memory_type: 1
          }
        }
        packet {
          timestamp: 1200
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1200
            pid: 42
            device_memory: 0x1000
            object_handle: 0x2001
            memory_size: 400
            memory_type: 1
            usage_flags: 0x80
          }
        }
        packet {
          timestamp: 1300
          vulkan_memory_event {
            source: SOURCE_IMAGE
            operation: OP_BIND
            timestamp: 1300
            pid: 99
            device_memory: 0x1000
            object_handle: 0x2001
            memory_size: 500
            memory_type: 1
            usage_flags: 0x10
          }
        }
        packet {
          timestamp: 1400
          vulkan_memory_event {
            source: SOURCE_DRIVER
            operation: OP_CREATE
            timestamp: 1400
            pid: 42
            device_memory: 0x9001
            memory_size: 300
            allocation_scope: SCOPE_COMMAND
          }
        }
        packet {
          timestamp: 1500
          vulkan_memory_event {
            source: SOURCE_DRIVER
            operation: OP_CREATE
            timestamp: 1500
            pid: 99
            device_memory: 0x9001
            memory_size: 700
            allocation_scope: SCOPE_COMMAND
          }
        }
        packet {
          timestamp: 1600
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_DESTROY
            timestamp: 1600
            pid: 42
            device_memory: 0x1000
            object_handle: 0x1000
            memory_size: 1000
            memory_type: 1
          }
        }
        packet {
          timestamp: 1700
          vulkan_memory_event {
            source: SOURCE_DRIVER
            operation: OP_DESTROY
            timestamp: 1700
            pid: 42
            device_memory: 0x9001
            memory_size: 300
          }
        }
        """),
        query="""
        SELECT
          c.ts,
          p.pid,
          t.name,
          CAST(c.value AS INTEGER) AS value
        FROM counter c
        JOIN process_counter_track t ON c.track_id = t.id
        JOIN process p USING (upid)
        WHERE t.name GLOB 'vulkan.mem.*'
        ORDER BY c.ts, c.id;
        """,
        out=Csv("""
          "ts","pid","name","value"
          1000,42,"vulkan.mem.device.memory.type.1.allocation",1000
          1000,42,"vulkan.mem.app.usage.unbound_memory",1000
          1100,99,"vulkan.mem.device.memory.type.1.allocation",2000
          1100,99,"vulkan.mem.app.usage.unbound_memory",2000
          1200,42,"vulkan.mem.device.memory.type.1.bind",400
          1200,42,"vulkan.mem.app.usage.geometry_mesh",400
          1200,42,"vulkan.mem.app.usage.unbound_memory",600
          1300,99,"vulkan.mem.device.memory.type.1.bind",500
          1300,99,"vulkan.mem.app.usage.color_render_target",500
          1300,99,"vulkan.mem.app.usage.unbound_memory",1500
          1400,42,"vulkan.mem.driver.scope.COMMAND",300
          1400,42,"vulkan.mem.driver.usage.driver",300
          1500,99,"vulkan.mem.driver.scope.COMMAND",700
          1500,99,"vulkan.mem.driver.usage.driver",700
          1600,42,"vulkan.mem.device.memory.type.1.allocation",0
          1600,42,"vulkan.mem.device.memory.type.1.bind",0
          1600,42,"vulkan.mem.app.usage.unbound_memory",0
          1600,42,"vulkan.mem.app.usage.geometry_mesh",0
          1700,42,"vulkan.mem.driver.scope.COMMAND",0
          1700,42,"vulkan.mem.driver.usage.driver",0
        """))

  def test_vulkan_memory_missing_handles_and_orphan_bindings(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1000
            pid: 42
            device_memory: 0x1000
            object_handle: 0x2001
            memory_size: 400
            memory_type: 1
            usage_flags: 0x80
          }
        }
        packet {
          timestamp: 1100
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 1100
            pid: 42
            device_memory: 0x1000
            object_handle: 0x1000
            memory_size: 1000
            memory_type: 1
          }
        }
        packet {
          timestamp: 1200
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 1200
            pid: 42
            memory_size: 500
            memory_type: 1
          }
        }
        packet {
          timestamp: 1300
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 1300
            pid: 42
            memory_size: 300
            memory_type: 1
          }
        }
        packet {
          timestamp: 1400
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1400
            pid: 42
            memory_size: 100
            memory_type: 1
          }
        }
        packet {
          timestamp: 1500
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1500
            pid: 42
            memory_size: 200
            memory_type: 1
          }
        }
        packet {
          timestamp: 1600
          vulkan_memory_event {
            source: SOURCE_DRIVER
            operation: OP_CREATE
            timestamp: 1600
            pid: 42
            memory_size: 600
            memory_address: 0xA000
            allocation_scope: SCOPE_COMMAND
          }
        }
        packet {
          timestamp: 1700
          vulkan_memory_event {
            source: SOURCE_DRIVER
            operation: OP_DESTROY
            timestamp: 1700
            pid: 42
            memory_size: 0
            memory_address: 0xA000
          }
        }
        packet {
          timestamp: 1800
          vulkan_memory_event {
            source: SOURCE_DRIVER
            operation: OP_CREATE
            timestamp: 1800
            pid: 42
            memory_size: 250
            allocation_scope: SCOPE_OBJECT
          }
        }
        packet {
          timestamp: 1900
          vulkan_memory_event {
            source: SOURCE_DRIVER
            operation: OP_CREATE
            timestamp: 1900
            pid: 42
            memory_size: 150
            allocation_scope: SCOPE_OBJECT
          }
        }
        packet {
          timestamp: 2000
          vulkan_memory_event {
            source: SOURCE_DRIVER
            operation: OP_DESTROY
            timestamp: 2000
            pid: 42
            memory_size: 150
            allocation_scope: SCOPE_OBJECT
          }
        }
        """),
        query=_COUNTERS_QUERY,
        out=Csv("""
          "ts","name","value"
          1000,"vulkan.mem.device.memory.type.1.bind",400
          1000,"vulkan.mem.app.usage.geometry_mesh",400
          1100,"vulkan.mem.device.memory.type.1.allocation",1000
          1100,"vulkan.mem.device.memory.type.1.bind",0
          1100,"vulkan.mem.app.usage.geometry_mesh",0
          1100,"vulkan.mem.app.usage.unbound_memory",1000
          1200,"vulkan.mem.device.memory.type.1.allocation",1500
          1200,"vulkan.mem.app.usage.unbound_memory",1500
          1300,"vulkan.mem.device.memory.type.1.allocation",1800
          1300,"vulkan.mem.app.usage.unbound_memory",1800
          1400,"vulkan.mem.device.memory.type.1.bind",100
          1400,"vulkan.mem.app.usage.general_buffer",100
          1500,"vulkan.mem.device.memory.type.1.bind",300
          1500,"vulkan.mem.app.usage.general_buffer",300
          1600,"vulkan.mem.driver.scope.COMMAND",600
          1600,"vulkan.mem.driver.usage.driver",600
          1700,"vulkan.mem.driver.scope.COMMAND",0
          1700,"vulkan.mem.driver.usage.driver",0
          1800,"vulkan.mem.driver.scope.OBJECT",250
          1800,"vulkan.mem.driver.usage.driver",250
          1900,"vulkan.mem.driver.scope.OBJECT",400
          1900,"vulkan.mem.driver.usage.driver",400
          2000,"vulkan.mem.driver.scope.OBJECT",250
          2000,"vulkan.mem.driver.usage.driver",250
        """))

  def test_vulkan_memory_cluster_taxonomy(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 1000
            pid: 42
            device_memory: 0x1000
            object_handle: 0x1000
            memory_size: 1048576
            memory_property_flags: 0x2
          }
        }
        packet {
          timestamp: 1010
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 1010
            pid: 42
            device_memory: 0x1001
            object_handle: 0x1001
            memory_size: 1048576
            memory_property_flags: 0x1
          }
        }
        packet {
          timestamp: 1100
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1100
            pid: 42
            device_memory: 0x1000
            object_handle: 0x2001
            memory_size: 4096
            usage_flags: 0x2
          }
        }
        packet {
          timestamp: 1110
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1110
            pid: 42
            device_memory: 0x1000
            object_handle: 0x2002
            memory_size: 4096
            usage_flags: 0x20001
          }
        }
        packet {
          timestamp: 1120
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1120
            pid: 42
            device_memory: 0x1001
            object_handle: 0x2003
            memory_size: 4096
            usage_flags: 0x100000
          }
        }
        packet {
          timestamp: 1130
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1130
            pid: 42
            device_memory: 0x1001
            object_handle: 0x2004
            memory_size: 4096
            usage_flags: 0x100
          }
        }
        packet {
          timestamp: 1140
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1140
            pid: 42
            device_memory: 0x1001
            object_handle: 0x2005
            memory_size: 4096
            usage_flags: 0x20
          }
        }
        packet {
          timestamp: 1150
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1150
            pid: 42
            device_memory: 0x1001
            object_handle: 0x2006
            memory_size: 4096
            usage_flags: 0x10
          }
        }
        packet {
          timestamp: 1160
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1160
            pid: 42
            device_memory: 0x1001
            object_handle: 0x2007
            memory_size: 4096
            usage_flags: 0x40
          }
        }
        packet {
          timestamp: 1170
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1170
            pid: 42
            device_memory: 0x1001
            object_handle: 0x2008
            memory_size: 4096
            usage_flags: 0x800
          }
        }
        packet {
          timestamp: 1180
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1180
            pid: 42
            device_memory: 0x1001
            object_handle: 0x2009
            memory_size: 4096
          }
        }
        packet {
          timestamp: 1200
          vulkan_memory_event {
            source: SOURCE_IMAGE
            operation: OP_BIND
            timestamp: 1200
            pid: 42
            device_memory: 0x1001
            object_handle: 0x3001
            memory_size: 4096
            usage_flags: 0x40
          }
        }
        packet {
          timestamp: 1210
          vulkan_memory_event {
            source: SOURCE_IMAGE
            operation: OP_BIND
            timestamp: 1210
            pid: 42
            device_memory: 0x1001
            object_handle: 0x3002
            memory_size: 4096
            usage_flags: 0x8
          }
        }
        packet {
          timestamp: 1220
          vulkan_memory_event {
            source: SOURCE_IMAGE
            operation: OP_BIND
            timestamp: 1220
            pid: 42
            device_memory: 0x1001
            object_handle: 0x3003
            memory_size: 4096
            usage_flags: 0x20
          }
        }
        packet {
          timestamp: 1230
          vulkan_memory_event {
            source: SOURCE_IMAGE
            operation: OP_BIND
            timestamp: 1230
            pid: 42
            device_memory: 0x1001
            object_handle: 0x3004
            memory_size: 4096
            usage_flags: 0x4
          }
        }
        packet {
          timestamp: 1240
          vulkan_memory_event {
            source: SOURCE_IMAGE
            operation: OP_BIND
            timestamp: 1240
            pid: 42
            device_memory: 0x1001
            object_handle: 0x3005
            memory_size: 4096
          }
        }
        """),
        query=_CLUSTERS_QUERY,
        out=Csv("""
          "id","cluster"
          0,"unbound_memory"
          1,"unbound_memory"
          2,"staging_transfer"
          3,"general_buffer"
          4,"ray_tracing"
          5,"indirect_gpu_driven"
          6,"compute_storage"
          7,"uniform_constants"
          8,"geometry_mesh"
          9,"transform_feedback"
          10,"general_buffer"
          11,"transient_memoryless"
          12,"storage_compute_image"
          13,"depth_stencil_target"
          14,"static_texture"
          15,"general_image"
        """))

  def test_vulkan_memory_multi_binding_and_create_usage_flags(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 1000
            pid: 42
            device_memory: 0x1000
            object_handle: 0x1000
            memory_size: 1000
          }
        }
        packet {
          timestamp: 1050
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 1050
            pid: 42
            device_memory: 0x1001
            object_handle: 0x1001
            memory_size: 1000
          }
        }
        packet {
          timestamp: 1100
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_CREATE
            timestamp: 1100
            pid: 42
            object_handle: 0x2001
            memory_size: 0
            usage_flags: 0x20
          }
        }
        packet {
          timestamp: 1150
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1150
            pid: 42
            device_memory: 0x1000
            object_handle: 0x2001
            memory_size: 400
            offset: 0
          }
        }
        packet {
          timestamp: 1200
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1200
            pid: 42
            device_memory: 0x1000
            object_handle: 0x2001
            memory_size: 0
            offset: 0
          }
        }
        packet {
          timestamp: 1250
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_DESTROY
            timestamp: 1250
            pid: 42
            object_handle: 0x2001
            memory_size: 0
          }
        }
        packet {
          timestamp: 1300
          vulkan_memory_event {
            source: SOURCE_IMAGE
            operation: OP_CREATE
            timestamp: 1300
            pid: 42
            object_handle: 0x4001
            memory_size: 0
            usage_flags: 0x10
          }
        }
        packet {
          timestamp: 1350
          vulkan_memory_event {
            source: SOURCE_IMAGE
            operation: OP_BIND
            timestamp: 1350
            pid: 42
            device_memory: 0x1000
            object_handle: 0x4001
            memory_size: 300
            offset: 0
          }
        }
        packet {
          timestamp: 1400
          vulkan_memory_event {
            source: SOURCE_IMAGE
            operation: OP_BIND
            timestamp: 1400
            pid: 42
            device_memory: 0x1000
            object_handle: 0x4001
            memory_size: 200
            offset: 400
          }
        }
        packet {
          timestamp: 1450
          vulkan_memory_event {
            source: SOURCE_IMAGE
            operation: OP_BIND
            timestamp: 1450
            pid: 42
            device_memory: 0x1001
            object_handle: 0x4001
            memory_size: 250
            offset: 0
          }
        }
        packet {
          timestamp: 1500
          vulkan_memory_event {
            source: SOURCE_IMAGE
            operation: OP_DESTROY_BOUND
            timestamp: 1500
            pid: 42
            device_memory: 0x1000
            object_handle: 0x4001
            memory_size: 300
            offset: 0
          }
        }
        packet {
          timestamp: 1550
          vulkan_memory_event {
            source: SOURCE_IMAGE
            operation: OP_DESTROY_BOUND
            timestamp: 1550
            pid: 42
            device_memory: 0x1000
            object_handle: 0x4001
            memory_size: 0
          }
        }
        packet {
          timestamp: 1600
          vulkan_memory_event {
            source: SOURCE_IMAGE
            operation: OP_CREATE
            timestamp: 1600
            pid: 42
            object_handle: 0x4001
            memory_size: 0
          }
        }
        packet {
          timestamp: 1650
          vulkan_memory_event {
            source: SOURCE_IMAGE
            operation: OP_BIND
            timestamp: 1650
            pid: 42
            device_memory: 0x1001
            object_handle: 0x4001
            memory_size: 100
            offset: 0
          }
        }
        """),
        query="""
        SELECT
          c.ts,
          t.name,
          CAST(c.value AS INTEGER) AS value,
          (SELECT cluster FROM vulkan_memory_allocations WHERE timestamp = c.ts LIMIT 1) AS row_cluster
        FROM counter c
        JOIN process_counter_track t ON c.track_id = t.id
        WHERE t.name GLOB 'vulkan.mem.app.usage.*'
        ORDER BY c.ts, c.id;
        """,
        out=Csv("""
          "ts","name","value","row_cluster"
          1000,"vulkan.mem.app.usage.unbound_memory",1000,"unbound_memory"
          1050,"vulkan.mem.app.usage.unbound_memory",2000,"unbound_memory"
          1150,"vulkan.mem.app.usage.compute_storage",400,"compute_storage"
          1150,"vulkan.mem.app.usage.unbound_memory",1600,"compute_storage"
          1200,"vulkan.mem.app.usage.compute_storage",0,"compute_storage"
          1200,"vulkan.mem.app.usage.unbound_memory",2000,"compute_storage"
          1350,"vulkan.mem.app.usage.color_render_target",300,"color_render_target"
          1350,"vulkan.mem.app.usage.unbound_memory",1700,"color_render_target"
          1400,"vulkan.mem.app.usage.color_render_target",500,"color_render_target"
          1400,"vulkan.mem.app.usage.unbound_memory",1500,"color_render_target"
          1450,"vulkan.mem.app.usage.color_render_target",750,"color_render_target"
          1450,"vulkan.mem.app.usage.unbound_memory",1250,"color_render_target"
          1500,"vulkan.mem.app.usage.color_render_target",450,"color_render_target"
          1500,"vulkan.mem.app.usage.unbound_memory",1550,"color_render_target"
          1550,"vulkan.mem.app.usage.color_render_target",250,"color_render_target"
          1550,"vulkan.mem.app.usage.unbound_memory",1750,"color_render_target"
          1600,"vulkan.mem.app.usage.color_render_target",0,"general_image"
          1600,"vulkan.mem.app.usage.unbound_memory",2000,"general_image"
          1650,"vulkan.mem.app.usage.general_image",100,"general_image"
          1650,"vulkan.mem.app.usage.unbound_memory",1900,"general_image"
        """))

  def test_vulkan_memory_multi_device_and_coverage_bounds(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          trusted_packet_sequence_id: 1
          sequence_flags: 1
          timestamp: 900
          interned_data {
            vulkan_memory_keys { iid: 1 str: "offset" }
          }
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 900
            pid: 42
            device: 1
            device_memory: 0x1000
            memory_size: 1000
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 1000
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 1000
            pid: 42
            device: 2
            device_memory: 0x1000
            object_handle: 0x1000
            memory_size: 500
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 1100
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1100
            pid: 42
            device: 1
            device_memory: 0x1000
            object_handle: 0x2001
            memory_size: 500
            offset: 800
            usage_flags: 0x80
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 1200
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1200
            pid: 42
            device: 2
            device_memory: 0x1000
            object_handle: 0x2001
            memory_size: 200
            usage_flags: 0x80
            annotations { key_iid: 1 int_value: -64 }
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 1300
          vulkan_memory_event {
            source: SOURCE_DRIVER
            operation: OP_CREATE
            timestamp: 1300
            pid: 42
            device: 1
            device_memory: 0x9001
            memory_size: 300
            allocation_scope: SCOPE_COMMAND
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 1400
          vulkan_memory_event {
            source: SOURCE_DRIVER
            operation: OP_CREATE
            timestamp: 1400
            pid: 42
            device: 2
            device_memory: 0x9001
            memory_size: 400
            allocation_scope: SCOPE_OBJECT
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 1500
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_DESTROY
            timestamp: 1500
            pid: 42
            device: 1
            device_memory: 0x1000
            memory_size: 0
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 1600
          vulkan_memory_event {
            source: SOURCE_DRIVER
            operation: OP_DESTROY
            timestamp: 1600
            pid: 42
            device: 1
            device_memory: 0x9001
            memory_size: 0
          }
        }
        """),
        query=_COUNTERS_QUERY,
        out=Csv("""
          "ts","name","value"
          900,"vulkan.mem.device.memory.type.0.allocation",1000
          900,"vulkan.mem.app.usage.unbound_memory",1000
          1000,"vulkan.mem.device.memory.type.0.allocation",1500
          1000,"vulkan.mem.app.usage.unbound_memory",1500
          1100,"vulkan.mem.device.memory.type.0.bind",500
          1100,"vulkan.mem.app.usage.geometry_mesh",500
          1100,"vulkan.mem.app.usage.unbound_memory",1300
          1200,"vulkan.mem.device.memory.type.0.bind",700
          1200,"vulkan.mem.app.usage.geometry_mesh",700
          1300,"vulkan.mem.driver.scope.COMMAND",300
          1300,"vulkan.mem.driver.usage.driver",300
          1400,"vulkan.mem.driver.scope.OBJECT",400
          1400,"vulkan.mem.driver.usage.driver",700
          1500,"vulkan.mem.device.memory.type.0.allocation",500
          1500,"vulkan.mem.device.memory.type.0.bind",200
          1500,"vulkan.mem.app.usage.unbound_memory",500
          1500,"vulkan.mem.app.usage.geometry_mesh",200
          1600,"vulkan.mem.driver.scope.COMMAND",0
          1600,"vulkan.mem.driver.usage.driver",400
        """))

  def test_vulkan_memory_annotation_edge_cases_and_driver_keys(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          trusted_packet_sequence_id: 1
          sequence_flags: 1
          timestamp: 900
          interned_data {
            vulkan_memory_keys { iid: 1 str: "object_type" }
            vulkan_memory_keys { iid: 2 str: "cluster" }
            vulkan_memory_keys { iid: 3 str: "" }
            vulkan_memory_keys { iid: 4 str: "custom_stage" }
          }
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 900
            pid: 42
            object_handle: 0x2001
            memory_size: 100
            annotations { key_iid: 2 string_iid: 3 }
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 1000
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1000
            pid: 42
            object_handle: 0x2002
            memory_size: 200
            usage_flags: 0
            annotations { key_iid: 2 string_iid: 4 }
            annotations { key_iid: 2 string_iid: 999 }
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 1100
          vulkan_memory_event {
            source: SOURCE_DRIVER
            operation: OP_CREATE
            timestamp: 1100
            pid: 42
            device_memory: 0x5000
            memory_size: 300
            usage_flags: 0x10
            annotations { key_iid: 1 int_value: 9 }
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 1200
          vulkan_memory_event {
            source: SOURCE_DRIVER
            operation: OP_CREATE
            timestamp: 1200
            pid: 42
            memory_size: 400
            memory_address: 0x5000
            usage_flags: 0x10
            annotations { key_iid: 1 int_value: 1 }
            annotations { key_iid: 2 string_iid: 4 }
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 1300
          vulkan_memory_event {
            source: SOURCE_DRIVER
            operation: OP_DESTROY
            timestamp: 1300
            pid: 42
            device_memory: 0x5000
            memory_size: 0
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 1400
          vulkan_memory_event {
            source: SOURCE_DRIVER
            operation: OP_DESTROY
            timestamp: 1400
            pid: 42
            memory_size: 0
            memory_address: 0x5000
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 1500
          vulkan_memory_event {
            source: SOURCE_UNSPECIFIED
            operation: OP_CREATE
            timestamp: 1500
            pid: 42
            memory_size: 128
            annotations { key_iid: 2 string_iid: 4 }
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 1600
          vulkan_memory_event {
            source: SOURCE_DEVICE
            operation: OP_CREATE
            timestamp: 1600
            pid: 42
            memory_size: 256
            annotations { key_iid: 2 string_iid: 4 }
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 1700
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_ANNOTATIONS
            timestamp: 1700
            pid: 42
            device_memory: 0x1000
            memory_size: 0
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 1800
          vulkan_memory_event {
            source: SOURCE_DRIVER
            operation: OP_UNSPECIFIED
            timestamp: 1800
            pid: 42
            memory_size: 0
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 1900
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_ANNOTATIONS
            timestamp: 1900
            pid: 42
            object_handle: 0x2001
            memory_size: 0
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 1950
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_CREATE
            timestamp: 1950
            pid: 42
            object_handle: 0x2003
            memory_size: 0
            usage_flags: 0x80
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 2000
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_ANNOTATIONS
            timestamp: 2000
            pid: 42
            object_handle: 0x2003
            memory_size: 0
          }
        }
        """),
        query="""
        SELECT
          a.id,
          a.timestamp,
          a.cluster,
          (
            SELECT GROUP_CONCAT(t.name || '=' || CAST(c.value AS INTEGER))
            FROM counter c
            JOIN process_counter_track t ON c.track_id = t.id
            WHERE c.ts = a.timestamp
              AND (t.name GLOB 'vulkan.mem.app.usage.*' OR t.name GLOB 'vulkan.mem.driver.usage.*')
          ) AS counter_update
        FROM vulkan_memory_allocations a
        ORDER BY a.id;
        """,
        out=Csv("""
          "id","timestamp","cluster","counter_update"
          0,900,"general_buffer","vulkan.mem.app.usage.general_buffer=100"
          1,1000,"custom_stage","vulkan.mem.app.usage.custom_stage=200"
          2,1100,"uniform_constants","vulkan.mem.driver.usage.uniform_constants=300"
          3,1200,"custom_stage","vulkan.mem.driver.usage.custom_stage=400"
          4,1300,"uniform_constants","vulkan.mem.driver.usage.uniform_constants=0"
          5,1400,"custom_stage","vulkan.mem.driver.usage.custom_stage=0"
          6,1500,"custom_stage","[NULL]"
          7,1600,"custom_stage","[NULL]"
          8,1700,"[NULL]","[NULL]"
          9,1800,"[NULL]","[NULL]"
          10,1900,"[NULL]","[NULL]"
          11,1950,"geometry_mesh","[NULL]"
          12,2000,"[NULL]","[NULL]"
        """))

  def test_vulkan_memory_handleless_block_bindings(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 1000
            pid: 42
            device_memory: 0x1000
            memory_size: 1000
          }
        }
        packet {
          timestamp: 1100
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1100
            pid: 42
            device_memory: 0x1000
            memory_size: 400
            offset: 100
            usage_flags: 0x80
          }
        }
        packet {
          timestamp: 1200
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1200
            pid: 42
            device_memory: 0x1000
            memory_size: 200
            offset: 600
            usage_flags: 0x20
          }
        }
        packet {
          timestamp: 1300
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_DESTROY_BOUND
            timestamp: 1300
            pid: 42
            device_memory: 0x1000
            memory_size: 0
            offset: 100
          }
        }
        packet {
          timestamp: 1400
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_DESTROY
            timestamp: 1400
            pid: 42
            device_memory: 0x1000
            memory_size: 0
          }
        }
        packet {
          timestamp: 1450
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_DESTROY_BOUND
            timestamp: 1450
            pid: 42
            device_memory: 0x1000
            memory_size: 200
            offset: 600
          }
        }
        packet {
          timestamp: 2000
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 2000
            pid: 42
            device_memory: 0x2000
            object_handle: 0x2000
            memory_size: 1024
          }
        }
        packet {
          timestamp: 2100
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 2100
            pid: 42
            device_memory: 0x2000
            memory_size: 256
            memory_type: 1
            usage_flags: 0x80
          }
        }
        packet {
          timestamp: 2200
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 2200
            pid: 42
            device_memory: 0x2000
            memory_size: 256
            memory_type: 2
            usage_flags: 0x20
          }
        }
        packet {
          timestamp: 2250
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_DESTROY_BOUND
            timestamp: 2250
            pid: 42
            device_memory: 0x2000
            memory_size: 256
            memory_type: 1
            usage_flags: 0x20
          }
        }
        packet {
          timestamp: 2260
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_DESTROY_BOUND
            timestamp: 2260
            pid: 42
            device_memory: 0x2000
            memory_size: 256
            memory_type: 9
          }
        }
        packet {
          timestamp: 2270
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_DESTROY_BOUND
            timestamp: 2270
            pid: 42
            device_memory: 0x2000
            memory_size: 999
          }
        }
        packet {
          timestamp: 2300
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_DESTROY_BOUND
            timestamp: 2300
            pid: 42
            device_memory: 0x2000
            memory_size: 256
            memory_type: 1
            usage_flags: 0x80
          }
        }
        """),
        query=_COUNTERS_QUERY,
        out=Csv("""
          "ts","name","value"
          1000,"vulkan.mem.device.memory.type.0.allocation",1000
          1000,"vulkan.mem.app.usage.unbound_memory",1000
          1100,"vulkan.mem.device.memory.type.0.bind",400
          1100,"vulkan.mem.app.usage.geometry_mesh",400
          1100,"vulkan.mem.app.usage.unbound_memory",600
          1200,"vulkan.mem.device.memory.type.0.bind",600
          1200,"vulkan.mem.app.usage.compute_storage",200
          1200,"vulkan.mem.app.usage.unbound_memory",400
          1300,"vulkan.mem.device.memory.type.0.bind",200
          1300,"vulkan.mem.app.usage.geometry_mesh",0
          1300,"vulkan.mem.app.usage.unbound_memory",800
          1400,"vulkan.mem.device.memory.type.0.allocation",0
          1400,"vulkan.mem.device.memory.type.0.bind",0
          1400,"vulkan.mem.app.usage.unbound_memory",0
          1400,"vulkan.mem.app.usage.compute_storage",0
          2000,"vulkan.mem.device.memory.type.0.allocation",1024
          2000,"vulkan.mem.app.usage.unbound_memory",1024
          2100,"vulkan.mem.device.memory.type.1.bind",256
          2100,"vulkan.mem.app.usage.geometry_mesh",256
          2100,"vulkan.mem.app.usage.unbound_memory",768
          2200,"vulkan.mem.device.memory.type.2.bind",256
          2200,"vulkan.mem.app.usage.compute_storage",256
          2200,"vulkan.mem.app.usage.unbound_memory",512
          2300,"vulkan.mem.device.memory.type.1.bind",0
          2300,"vulkan.mem.app.usage.geometry_mesh",0
          2300,"vulkan.mem.app.usage.unbound_memory",768
        """))

  def test_vulkan_memory_size_overflow_and_large_blocks(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 1000
            pid: 42
            device_memory: 0x1001
            memory_size: 9223372036854775936
          }
        }
        packet {
          timestamp: 1100
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 1100
            pid: 42
            memory_size: 9223372036854775936
          }
        }
        packet {
          timestamp: 1200
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_DESTROY
            timestamp: 1200
            pid: 42
            memory_size: 9223372036854775936
          }
        }
        packet {
          timestamp: 1300
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 1300
            pid: 42
            device_memory: 0x1002
            memory_size: 4611686018427387904
          }
        }
        packet {
          timestamp: 1400
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 1400
            pid: 42
            device_memory: 0x1003
            memory_size: 4611686018427387904
          }
        }
        packet {
          timestamp: 1500
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 1500
            pid: 42
            device_memory: 0x1004
            memory_size: 4611686018427387904
          }
        }
        packet {
          timestamp: 1600
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_DESTROY
            timestamp: 1600
            pid: 42
            device_memory: 0x1004
            memory_size: 9223372036854775936
          }
        }
        """),
        query="""
        SELECT
          c.ts,
          t.name,
          printf('%.0f', c.value) AS value
        FROM counter c
        JOIN process_counter_track t ON c.track_id = t.id
        WHERE t.name GLOB 'vulkan.mem.*'
        ORDER BY c.ts, c.id;
        """,
        out=Csv("""
          "ts","name","value"
          1300,"vulkan.mem.device.memory.type.0.allocation","4611686018427388000"
          1300,"vulkan.mem.app.usage.unbound_memory","4611686018427388000"
          1400,"vulkan.mem.device.memory.type.0.allocation","9223372036854776000"
          1400,"vulkan.mem.app.usage.unbound_memory","9223372036854776000"
          1500,"vulkan.mem.device.memory.type.0.allocation","13835058055282160000"
          1500,"vulkan.mem.app.usage.unbound_memory","13835058055282160000"
          1600,"vulkan.mem.device.memory.type.0.allocation","9223372036854776000"
          1600,"vulkan.mem.app.usage.unbound_memory","9223372036854776000"
        """))

  def test_vulkan_memory_offsetless_vs_explicit_zero_bindings(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 1000
            pid: 42
            device_memory: 0x1000
            object_handle: 0x1000
            memory_size: 16384
          }
        }
        packet {
          timestamp: 1100
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1100
            pid: 42
            device_memory: 0x1000
            object_handle: 0x2001
            memory_size: 4096
            usage_flags: 0x80
          }
        }
        packet {
          timestamp: 1200
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1200
            pid: 42
            device_memory: 0x1000
            object_handle: 0x2002
            memory_size: 8192
            usage_flags: 0x80
          }
        }
        packet {
          timestamp: 1300
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1300
            pid: 42
            device_memory: 0x1000
            object_handle: 0x2003
            memory_size: 1024
            offset: 0
            usage_flags: 0x20
          }
        }
        packet {
          timestamp: 1400
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1400
            pid: 42
            device_memory: 0x1000
            object_handle: 0x2004
            memory_size: 1024
            offset: 0
            usage_flags: 0x20
          }
        }
        packet {
          timestamp: 1500
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_DESTROY_BOUND
            timestamp: 1500
            pid: 42
            device_memory: 0x1000
            object_handle: 0x2001
            memory_size: 0
          }
        }
        packet {
          timestamp: 1600
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1600
            pid: 42
            device_memory: 0x1000
            object_handle: 0x2005
            memory_size: 512
            usage_flags: 0x10
          }
        }
        packet {
          timestamp: 1700
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1700
            pid: 42
            device_memory: 0x1000
            object_handle: 0x2005
            memory_size: 512
            offset: 0
            usage_flags: 0x10
          }
        }
        packet {
          timestamp: 1800
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_DESTROY_BOUND
            timestamp: 1800
            pid: 42
            device_memory: 0x1000
            object_handle: 0x2005
            memory_size: 0
            offset: 0
          }
        }
        packet {
          timestamp: 1900
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_DESTROY_BOUND
            timestamp: 1900
            pid: 42
            device_memory: 0x1000
            object_handle: 0x2005
            memory_size: 0
          }
        }
        packet {
          timestamp: 2000
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 2000
            pid: 42
            device_memory: 0x2000
            object_handle: 0x2000
            memory_size: 1024
          }
        }
        packet {
          timestamp: 2100
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 2100
            pid: 42
            device_memory: 0x2000
            memory_size: 256
            offset: 0
            usage_flags: 0x80
          }
        }
        packet {
          timestamp: 2200
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 2200
            pid: 42
            device_memory: 0x2000
            memory_size: 256
            usage_flags: 0x20
          }
        }
        packet {
          timestamp: 2300
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_DESTROY_BOUND
            timestamp: 2300
            pid: 42
            device_memory: 0x2000
            memory_size: 256
            offset: 0
          }
        }
        packet {
          timestamp: 2400
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_DESTROY_BOUND
            timestamp: 2400
            pid: 42
            device_memory: 0x2000
            memory_size: 256
            offset: 0
          }
        }
        """),
        query=_APP_USAGE_COUNTERS_QUERY,
        out=Csv("""
          "ts","name","value"
          1000,"vulkan.mem.app.usage.unbound_memory",16384
          1100,"vulkan.mem.app.usage.geometry_mesh",4096
          1100,"vulkan.mem.app.usage.unbound_memory",12288
          1200,"vulkan.mem.app.usage.geometry_mesh",12288
          1200,"vulkan.mem.app.usage.unbound_memory",4096
          1300,"vulkan.mem.app.usage.compute_storage",1024
          1300,"vulkan.mem.app.usage.unbound_memory",3072
          1400,"vulkan.mem.app.usage.compute_storage",2048
          1500,"vulkan.mem.app.usage.geometry_mesh",8192
          1500,"vulkan.mem.app.usage.unbound_memory",7168
          1600,"vulkan.mem.app.usage.uniform_constants",512
          1600,"vulkan.mem.app.usage.unbound_memory",6656
          1700,"vulkan.mem.app.usage.uniform_constants",1024
          1800,"vulkan.mem.app.usage.uniform_constants",512
          1900,"vulkan.mem.app.usage.uniform_constants",0
          1900,"vulkan.mem.app.usage.unbound_memory",7168
          2000,"vulkan.mem.app.usage.unbound_memory",8192
          2100,"vulkan.mem.app.usage.geometry_mesh",8448
          2100,"vulkan.mem.app.usage.unbound_memory",7936
          2200,"vulkan.mem.app.usage.compute_storage",2304
          2200,"vulkan.mem.app.usage.unbound_memory",7680
          2300,"vulkan.mem.app.usage.geometry_mesh",8192
          2300,"vulkan.mem.app.usage.unbound_memory",7936
        """))

  def test_vulkan_memory_unbound_annotation_rejected(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          trusted_packet_sequence_id: 1
          sequence_flags: 1
          timestamp: 900
          interned_data {
            vulkan_memory_keys { iid: 1 str: "cluster" }
            vulkan_memory_keys { iid: 2 str: "unbound_memory" }
          }
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 900
            pid: 42
            device_memory: 0x1000
            object_handle: 0x1000
            memory_size: 1000
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 1000
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1000
            pid: 42
            device_memory: 0x1000
            object_handle: 0x2001
            memory_size: 400
            annotations { key_iid: 1 string_iid: 2 }
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 1100
          vulkan_memory_event {
            source: SOURCE_IMAGE
            operation: OP_BIND
            timestamp: 1100
            pid: 42
            object_handle: 0x3001
            memory_size: 200
            annotations { key_iid: 1 string_iid: 2 }
          }
        }
        """),
        query="""
        SELECT
          c.ts,
          t.name,
          CAST(c.value AS INTEGER) AS value,
          (SELECT cluster FROM vulkan_memory_allocations WHERE timestamp = c.ts LIMIT 1) AS row_cluster
        FROM counter c
        JOIN process_counter_track t ON c.track_id = t.id
        WHERE t.name GLOB 'vulkan.mem.app.usage.*'
        ORDER BY c.ts, c.id;
        """,
        out=Csv("""
          "ts","name","value","row_cluster"
          900,"vulkan.mem.app.usage.unbound_memory",1000,"unbound_memory"
          1000,"vulkan.mem.app.usage.general_buffer",400,"general_buffer"
          1000,"vulkan.mem.app.usage.unbound_memory",600,"general_buffer"
          1100,"vulkan.mem.app.usage.general_image",200,"general_image"
        """))

  def test_vulkan_memory_unmatched_and_handle_zero_destroys(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 1000
            pid: 42
            device_memory: 0x1000
            object_handle: 0x1000
            memory_size: 1000
            memory_type: 1
          }
        }
        packet {
          timestamp: 1100
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 1100
            pid: 42
            memory_size: 500
            memory_type: 1
          }
        }
        packet {
          timestamp: 1200
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_DESTROY
            timestamp: 1200
            pid: 42
            device_memory: 0x9999
            object_handle: 0x9999
            memory_size: 500
            memory_type: 1
          }
        }
        packet {
          timestamp: 1300
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_DESTROY
            timestamp: 1300
            pid: 42
            memory_size: 500
            memory_type: 1
          }
        }
        packet {
          timestamp: 1400
          vulkan_memory_event {
            source: SOURCE_DRIVER
            operation: OP_CREATE
            timestamp: 1400
            pid: 42
            device_memory: 0x5000
            memory_size: 300
            allocation_scope: SCOPE_COMMAND
          }
        }
        packet {
          timestamp: 1500
          vulkan_memory_event {
            source: SOURCE_DRIVER
            operation: OP_DESTROY
            timestamp: 1500
            pid: 42
            device_memory: 0x8888
            memory_size: 300
            allocation_scope: SCOPE_COMMAND
          }
        }
        packet {
          timestamp: 1600
          vulkan_memory_event {
            source: SOURCE_DRIVER
            operation: OP_DESTROY
            timestamp: 1600
            pid: 42
            memory_size: 300
            memory_address: 0x8888
            allocation_scope: SCOPE_COMMAND
          }
        }
        packet {
          timestamp: 1700
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1700
            pid: 42
            memory_size: 200
            memory_type: 1
          }
        }
        packet {
          timestamp: 1800
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_DESTROY_BOUND
            timestamp: 1800
            pid: 42
            memory_size: 200
            memory_type: 1
          }
        }
        """),
        query=_COUNTERS_QUERY,
        out=Csv("""
          "ts","name","value"
          1000,"vulkan.mem.device.memory.type.1.allocation",1000
          1000,"vulkan.mem.app.usage.unbound_memory",1000
          1100,"vulkan.mem.device.memory.type.1.allocation",1500
          1100,"vulkan.mem.app.usage.unbound_memory",1500
          1300,"vulkan.mem.device.memory.type.1.allocation",1000
          1300,"vulkan.mem.app.usage.unbound_memory",1000
          1400,"vulkan.mem.driver.scope.COMMAND",300
          1400,"vulkan.mem.driver.usage.driver",300
          1700,"vulkan.mem.device.memory.type.1.bind",200
          1700,"vulkan.mem.app.usage.general_buffer",200
          1800,"vulkan.mem.device.memory.type.1.bind",0
          1800,"vulkan.mem.app.usage.general_buffer",0
        """))

  def test_vulkan_memory_events_without_counters_extend_trace_bounds(self):
    # The block is created at 2000 and destroyed at 3000, which updates the
    # vulkan.mem.* counters. The buffer metadata at 1000 and the unmatched
    # destroy at 4000 change no counter, so only vulkan_memory_allocations
    # holds their timestamps.
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_CREATE
            timestamp: 1000
            pid: 42
            object_handle: 0x2000
            memory_size: 256
            usage_flags: 0x80
          }
        }
        packet {
          timestamp: 2000
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 2000
            pid: 42
            device_memory: 0x1000
            object_handle: 0x1000
            memory_size: 1000
            memory_type: 1
          }
        }
        packet {
          timestamp: 3000
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_DESTROY
            timestamp: 3000
            pid: 42
            device_memory: 0x1000
            object_handle: 0x1000
            memory_size: 1000
            memory_type: 1
          }
        }
        packet {
          timestamp: 4000
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_DESTROY
            timestamp: 4000
            pid: 42
            device_memory: 0x9999
            object_handle: 0x9999
            memory_size: 500
            memory_type: 1
          }
        }
        """),
        query="""
        SELECT
          (SELECT MIN(ts) FROM counter) AS counter_start_ts,
          (SELECT MAX(ts) FROM counter) AS counter_end_ts,
          start_ts,
          end_ts
        FROM trace_bounds;
        """,
        out=Csv("""
          "counter_start_ts","counter_end_ts","start_ts","end_ts"
          2000,3000,1000,4000
        """))

  def test_vulkan_memory_events_only_without_counters_set_trace_bounds(self):
    # The trace holds a single event that changes no counter, so only the
    # vulkan_memory_allocations mutation count tells trace_bounds to update.
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_CREATE
            timestamp: 1000
            pid: 42
            object_handle: 0x2000
            memory_size: 256
            usage_flags: 0x80
          }
        }
        """),
        query="""
        SELECT
          (SELECT COUNT(*) FROM counter) AS counters,
          start_ts,
          end_ts
        FROM trace_bounds;
        """,
        out=Csv("""
          "counters","start_ts","end_ts"
          0,1000,1001
        """))

  def test_vulkan_memory_invalid_enums_fallback_to_unspecified(self):
    pkt1 = _make_vulkan_packet(
        1000,
        source=99,
        op=-1,
        dm=0,
        obj=0,
        size=0,
        allocation_scope=42,
    )
    pkt2 = _make_vulkan_packet(
        1100,
        source=99,
        op=1,
        dm=0,
        obj=0,
        size=128,
        interned_keys=[(1, 'cluster'), (2, 'unknown_source_cluster')],
        cluster_ann=(1, 2),
    )
    return DiffTestBlueprint(
        trace=Zip({'trace.pftrace': pkt1 + pkt2}),
        query="""
        SELECT
          timestamp,
          source,
          operation,
          scope,
          cluster
        FROM vulkan_memory_allocations
        ORDER BY id;
        """,
        out=Csv("""
          "timestamp","source","operation","scope","cluster"
          1000,"UNSPECIFIED","UNSPECIFIED","UNSPECIFIED","[NULL]"
          1100,"UNSPECIFIED","CREATE","[NULL]","unknown_source_cluster"
        """))

  def test_vulkan_memory_zero_floor_and_driver_dual_handles(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_DESTROY
            timestamp: 1000
            pid: 42
            memory_size: 500
            memory_type: 1
          }
        }
        packet {
          timestamp: 1100
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1100
            pid: 42
            memory_size: 400
            usage_flags: 0x80
          }
        }
        packet {
          timestamp: 1200
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_DESTROY_BOUND
            timestamp: 1200
            pid: 42
            memory_size: 400
          }
        }
        packet {
          timestamp: 1250
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_DESTROY_BOUND
            timestamp: 1250
            pid: 42
            memory_size: 400
          }
        }
        packet {
          timestamp: 1300
          vulkan_memory_event {
            source: SOURCE_DRIVER
            operation: OP_DESTROY
            timestamp: 1300
            pid: 42
            memory_size: 300
            allocation_scope: SCOPE_COMMAND
          }
        }
        packet {
          timestamp: 1400
          vulkan_memory_event {
            source: SOURCE_DRIVER
            operation: OP_CREATE
            timestamp: 1400
            pid: 42
            device_memory: 0xD000
            memory_size: 500
            memory_address: 0xA000
            allocation_scope: SCOPE_COMMAND
          }
        }
        packet {
          timestamp: 1500
          vulkan_memory_event {
            source: SOURCE_DRIVER
            operation: OP_DESTROY
            timestamp: 1500
            pid: 42
            device_memory: 0xD000
            memory_size: 0
          }
        }
        packet {
          timestamp: 1600
          vulkan_memory_event {
            source: SOURCE_DRIVER
            operation: OP_CREATE
            timestamp: 1600
            pid: 42
            device_memory: 0xD001
            memory_size: 250
            allocation_scope: SCOPE_OBJECT
          }
        }
        packet {
          timestamp: 1700
          vulkan_memory_event {
            source: SOURCE_DRIVER
            operation: OP_DESTROY
            timestamp: 1700
            pid: 42
            device_memory: 0xD001
            memory_size: 0
            memory_address: 0xA001
          }
        }
        packet {
          timestamp: 1800
          vulkan_memory_event {
            source: SOURCE_DRIVER
            operation: OP_CREATE
            timestamp: 1800
            pid: 42
            device_memory: 0xD002
            memory_size: 125
            memory_address: 0xA002
            allocation_scope: SCOPE_OBJECT
          }
        }
        packet {
          timestamp: 1900
          vulkan_memory_event {
            source: SOURCE_DRIVER
            operation: OP_DESTROY
            timestamp: 1900
            pid: 42
            memory_size: 0
            memory_address: 0xA002
          }
        }
        packet {
          timestamp: 2000
          vulkan_memory_event {
            source: SOURCE_DRIVER
            operation: OP_CREATE
            timestamp: 2000
            pid: 42
            memory_size: 60
            memory_address: 0xA002
            allocation_scope: SCOPE_OBJECT
          }
        }
        packet {
          timestamp: 2100
          vulkan_memory_event {
            source: SOURCE_DRIVER
            operation: OP_DESTROY
            timestamp: 2100
            pid: 42
            device_memory: 0xD002
            memory_size: 0
          }
        }
        """),
        query=_COUNTERS_QUERY,
        out=Csv("""
          "ts","name","value"
          1100,"vulkan.mem.device.memory.type.0.bind",400
          1100,"vulkan.mem.app.usage.geometry_mesh",400
          1200,"vulkan.mem.device.memory.type.0.bind",0
          1400,"vulkan.mem.driver.scope.COMMAND",500
          1400,"vulkan.mem.driver.usage.driver",500
          1500,"vulkan.mem.driver.scope.COMMAND",0
          1500,"vulkan.mem.driver.usage.driver",0
          1600,"vulkan.mem.driver.scope.OBJECT",250
          1600,"vulkan.mem.driver.usage.driver",250
          1700,"vulkan.mem.driver.scope.OBJECT",0
          1700,"vulkan.mem.driver.usage.driver",0
          1800,"vulkan.mem.driver.scope.OBJECT",125
          1800,"vulkan.mem.driver.usage.driver",125
          1900,"vulkan.mem.driver.scope.OBJECT",0
          1900,"vulkan.mem.driver.usage.driver",0
          2000,"vulkan.mem.driver.scope.OBJECT",60
          2000,"vulkan.mem.driver.usage.driver",60
        """))

  def test_vulkan_memory_keyed_zero_device_memory_offset_destroy(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_CREATE
            timestamp: 1000
            pid: 42
            object_handle: 0x2001
            memory_size: 0
            usage_flags: 0x80
          }
        }
        packet {
          timestamp: 1100
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1100
            pid: 42
            object_handle: 0x2001
            memory_size: 300
            offset: 0
          }
        }
        packet {
          timestamp: 1200
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1200
            pid: 42
            object_handle: 0x2001
            memory_size: 200
            offset: 400
          }
        }
        packet {
          timestamp: 1300
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1300
            pid: 42
            object_handle: 0x2001
            memory_size: 100
          }
        }
        packet {
          timestamp: 1350
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_DESTROY_BOUND
            timestamp: 1350
            pid: 42
            object_handle: 0x2001
            memory_size: 0
            offset: 999
          }
        }
        packet {
          timestamp: 1400
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_DESTROY_BOUND
            timestamp: 1400
            pid: 42
            object_handle: 0x2001
            memory_size: 0
            offset: 0
          }
        }
        packet {
          timestamp: 1500
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_DESTROY_BOUND
            timestamp: 1500
            pid: 42
            object_handle: 0x2001
            memory_size: 0
            offset: 400
          }
        }
        packet {
          timestamp: 1600
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_DESTROY_BOUND
            timestamp: 1600
            pid: 42
            object_handle: 0x2001
            memory_size: 0
          }
        }
        """),
        query=_APP_USAGE_COUNTERS_QUERY,
        out=Csv("""
          "ts","name","value"
          1100,"vulkan.mem.app.usage.geometry_mesh",300
          1200,"vulkan.mem.app.usage.geometry_mesh",500
          1300,"vulkan.mem.app.usage.geometry_mesh",600
          1400,"vulkan.mem.app.usage.geometry_mesh",300
          1500,"vulkan.mem.app.usage.geometry_mesh",100
          1600,"vulkan.mem.app.usage.geometry_mesh",0
        """))

  def test_vulkan_memory_handleless_presence_scoring_and_lifo_order(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          trusted_packet_sequence_id: 1
          sequence_flags: 1
          timestamp: 1000
          interned_data {
            vulkan_memory_keys { iid: 1 str: "cluster" }
            vulkan_memory_keys { iid: 2 str: "general_buffer" }
          }
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 1000
            pid: 42
            device_memory: 0x1000
            memory_size: 1024
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 1100
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1100
            pid: 42
            device_memory: 0x1000
            memory_size: 256
            offset: 0
            memory_type: 0
            annotations { key_iid: 1 string_iid: 2 }
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 1200
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1200
            pid: 42
            device_memory: 0x1000
            memory_size: 256
            offset: 256
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 1300
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_DESTROY_BOUND
            timestamp: 1300
            pid: 42
            device_memory: 0x1000
            memory_size: 256
            memory_type: 0
            annotations { key_iid: 1 string_iid: 2 }
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 1400
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_DESTROY_BOUND
            timestamp: 1400
            pid: 42
            device_memory: 0x1000
            memory_size: 256
            offset: 256
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 2000
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 2000
            pid: 42
            device_memory: 0x2000
            memory_size: 1000
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 2100
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 2100
            pid: 42
            device_memory: 0x2000
            memory_size: 100
            offset: 0
            usage_flags: 0x10
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 2200
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 2200
            pid: 42
            device_memory: 0x2000
            memory_size: 200
            offset: 100
            usage_flags: 0x20
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 2300
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 2300
            pid: 42
            device_memory: 0x2000
            memory_size: 200
            offset: 300
            usage_flags: 0x80
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 2400
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_DESTROY_BOUND
            timestamp: 2400
            pid: 42
            device_memory: 0x2000
            memory_size: 100
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 2500
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_DESTROY_BOUND
            timestamp: 2500
            pid: 42
            device_memory: 0x2000
            memory_size: 200
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 3000
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 3000
            pid: 42
            device_memory: 0x3000
            memory_size: 1000
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 3100
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 3100
            pid: 42
            device_memory: 0x3000
            memory_size: 150
            usage_flags: 0x10
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 3200
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 3200
            pid: 42
            device_memory: 0x3000
            memory_size: 150
            offset: 0
            usage_flags: 0x20
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 3300
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_DESTROY_BOUND
            timestamp: 3300
            pid: 42
            device_memory: 0x3000
            memory_size: 150
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 3400
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_DESTROY_BOUND
            timestamp: 3400
            pid: 42
            device_memory: 0x3000
            memory_size: 150
            offset: 0
          }
        }
        """),
        query=_APP_USAGE_COUNTERS_QUERY,
        out=Csv("""
          "ts","name","value"
          1000,"vulkan.mem.app.usage.unbound_memory",1024
          1100,"vulkan.mem.app.usage.general_buffer",256
          1100,"vulkan.mem.app.usage.unbound_memory",768
          1200,"vulkan.mem.app.usage.general_buffer",512
          1200,"vulkan.mem.app.usage.unbound_memory",512
          1300,"vulkan.mem.app.usage.general_buffer",256
          1300,"vulkan.mem.app.usage.unbound_memory",768
          1400,"vulkan.mem.app.usage.general_buffer",0
          1400,"vulkan.mem.app.usage.unbound_memory",1024
          2000,"vulkan.mem.app.usage.unbound_memory",2024
          2100,"vulkan.mem.app.usage.uniform_constants",100
          2100,"vulkan.mem.app.usage.unbound_memory",1924
          2200,"vulkan.mem.app.usage.compute_storage",200
          2200,"vulkan.mem.app.usage.unbound_memory",1724
          2300,"vulkan.mem.app.usage.geometry_mesh",200
          2300,"vulkan.mem.app.usage.unbound_memory",1524
          2400,"vulkan.mem.app.usage.uniform_constants",0
          2400,"vulkan.mem.app.usage.unbound_memory",1624
          2500,"vulkan.mem.app.usage.geometry_mesh",0
          2500,"vulkan.mem.app.usage.unbound_memory",1824
          3000,"vulkan.mem.app.usage.unbound_memory",2824
          3100,"vulkan.mem.app.usage.uniform_constants",150
          3100,"vulkan.mem.app.usage.unbound_memory",2674
          3200,"vulkan.mem.app.usage.compute_storage",350
          3200,"vulkan.mem.app.usage.unbound_memory",2524
          3300,"vulkan.mem.app.usage.uniform_constants",0
          3300,"vulkan.mem.app.usage.unbound_memory",2674
          3400,"vulkan.mem.app.usage.compute_storage",200
          3400,"vulkan.mem.app.usage.unbound_memory",2824
        """))

  def test_vulkan_memory_large_sum_128_bit_accumulation(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          timestamp: 1000
          vulkan_memory_event {
            source: SOURCE_DEVICE_MEMORY
            operation: OP_CREATE
            timestamp: 1000
            pid: 42
            device_memory: 0x1000
            object_handle: 0x1000
            memory_size: 1000
          }
        }
        packet {
          timestamp: 1100
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1100
            pid: 42
            device_memory: 0x1000
            memory_size: 9223372036854775807
            usage_flags: 0x80
          }
        }
        packet {
          timestamp: 1200
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1200
            pid: 42
            device_memory: 0x1000
            memory_size: 9223372036854775807
            usage_flags: 0x80
          }
        }
        packet {
          timestamp: 1300
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_BIND
            timestamp: 1300
            pid: 42
            device_memory: 0x1000
            memory_size: 2
            usage_flags: 0x80
          }
        }
        packet {
          timestamp: 1400
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_DESTROY_BOUND
            timestamp: 1400
            pid: 42
            device_memory: 0x1000
            memory_size: 2
          }
        }
        packet {
          timestamp: 1500
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_DESTROY_BOUND
            timestamp: 1500
            pid: 42
            device_memory: 0x1000
            memory_size: 9223372036854775807
          }
        }
        packet {
          timestamp: 1600
          vulkan_memory_event {
            source: SOURCE_BUFFER
            operation: OP_DESTROY_BOUND
            timestamp: 1600
            pid: 42
            device_memory: 0x1000
            memory_size: 9223372036854775807
          }
        }
        """),
        query="""
        SELECT
          c.ts,
          t.name,
          printf('%.0f', c.value) AS value
        FROM counter c
        JOIN process_counter_track t ON c.track_id = t.id
        WHERE t.name GLOB 'vulkan.mem.app.usage.*'
        ORDER BY c.ts, c.id;
        """,
        out=Csv("""
          "ts","name","value"
          1000,"vulkan.mem.app.usage.unbound_memory","1000"
          1100,"vulkan.mem.app.usage.geometry_mesh","9223372036854776000"
          1100,"vulkan.mem.app.usage.unbound_memory","0"
          1200,"vulkan.mem.app.usage.geometry_mesh","18446744073709550000"
          1300,"vulkan.mem.app.usage.geometry_mesh","18446744073709550000"
          1400,"vulkan.mem.app.usage.geometry_mesh","18446744073709550000"
          1500,"vulkan.mem.app.usage.geometry_mesh","9223372036854776000"
          1600,"vulkan.mem.app.usage.geometry_mesh","0"
          1600,"vulkan.mem.app.usage.unbound_memory","1000"
        """))

  def test_vulkan_memory_nested_aliases_scaling(self):
    count = 10000
    stride = 64
    center = count * stride
    max_span = count * 2 * stride
    tail_bytes = 4096
    block_size = max_span + tail_bytes

    packets = [
        _make_vulkan_packet(
            1000, source=3, op=1, dm=0x1000, obj=0x1000, size=block_size)
    ]
    ts = 2000
    for i in range(count):
      half = (i + 1) * stride
      size = 2 * half
      packets.append(
          _make_vulkan_packet(
              ts,
              source=4,
              op=3,
              dm=0x1000,
              obj=0x10000 + i,
              size=size,
              offset=center - half,
              usage_flags=0x80))
      ts += 1

    # Destroy outer-to-inner so every unbind encloses all remaining bindings.
    for idx in range(count - 1, -1, -1):
      half = (idx + 1) * stride
      size = 2 * half
      packets.append(
          _make_vulkan_packet(
              ts,
              source=4,
              op=4,
              dm=0x1000,
              obj=0x10000 + idx,
              size=size,
              offset=center - half))
      ts += 1

    # Reuse recycled coverage nodes with a follow-up bind/unbind cycle.
    packets.append(
        _make_vulkan_packet(
            ts,
            source=4,
            op=3,
            dm=0x1000,
            obj=0x20000,
            size=512,
            offset=center - 256,
            usage_flags=0x80))
    ts += 1
    packets.append(
        _make_vulkan_packet(
            ts,
            source=4,
            op=4,
            dm=0x1000,
            obj=0x20000,
            size=512,
            offset=center - 256))

    return DiffTestBlueprint(
        trace=Zip({'trace.pftrace': b''.join(packets)}),
        query="""
        SELECT
          c.ts,
          t.name,
          CAST(c.value AS INTEGER) AS value
        FROM counter c
        JOIN process_counter_track t ON c.track_id = t.id
        WHERE t.name GLOB 'vulkan.mem.app.usage.*'
          AND c.ts IN (11999, 16999, 21999, 22000, 22001)
        ORDER BY c.ts, t.name;
        """,
        out=Csv("""
          "ts","name","value"
          11999,"vulkan.mem.app.usage.geometry_mesh",6400640000
          11999,"vulkan.mem.app.usage.unbound_memory",4096
          16999,"vulkan.mem.app.usage.geometry_mesh",1600320000
          16999,"vulkan.mem.app.usage.unbound_memory",644096
          21999,"vulkan.mem.app.usage.geometry_mesh",0
          21999,"vulkan.mem.app.usage.unbound_memory",1284096
          22000,"vulkan.mem.app.usage.geometry_mesh",512
          22000,"vulkan.mem.app.usage.unbound_memory",1283584
          22001,"vulkan.mem.app.usage.geometry_mesh",0
          22001,"vulkan.mem.app.usage.unbound_memory",1284096
        """))
