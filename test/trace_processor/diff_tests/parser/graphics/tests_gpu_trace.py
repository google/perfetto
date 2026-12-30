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

import struct

from python.generators.diff_tests.testing import Path, DataPath, Metric
from python.generators.diff_tests.testing import Csv, TextProto, Zip
from python.generators.diff_tests.testing import DiffTestBlueprint, TraceInjector
from python.generators.diff_tests.testing import TestSuite


def _encode_varint(value: int) -> bytes:
  encoded = bytearray()
  while value >= 0x80:
    encoded.append((value & 0x7F) | 0x80)
    value >>= 7
  encoded.append(value)
  return bytes(encoded)


def _varint_field(field_number: int, value: int) -> bytes:
  return _encode_varint(field_number << 3) + _encode_varint(value)


def _fixed64_double_field(field_number: int, value: float) -> bytes:
  return _encode_varint((field_number << 3) | 1) + struct.pack('<d', value)


def _bytes_field(field_number: int, payload: bytes) -> bytes:
  return (_encode_varint((field_number << 3) | 2) +
          _encode_varint(len(payload)) + payload)


# vkSetDebugUtilsObjectNameEXT history of framebuffer handle 4096 on two
# devices: named, renamed twice at the same timestamp, cleared with an empty
# name without affecting a render pass with the same handle value (4096), and
# then named again when the handle is reused on device 100, plus a render pass
# with zero pid/vk_device whose omitted name is a tombstone and VK_NULL_HANDLE /
# omitted-object events that are dropped.
_VULKAN_DEBUG_NAMES_TRACE = r"""
packet {
  trusted_packet_sequence_id: 1
  timestamp: 10
  vulkan_api_event {
    vk_debug_utils_object_name {
      pid: 42
      vk_device: 100
      object_type: 24
      object: 4096
      object_name: "swapchain_framebuffer"
    }
  }
}
packet {
  trusted_packet_sequence_id: 1
  timestamp: 20
  vulkan_api_event {
    vk_debug_utils_object_name {
      pid: 42
      vk_device: 100
      object_type: 24
      object: 4096
      object_name: "shadow_framebuffer"
    }
  }
}
packet {
  trusted_packet_sequence_id: 1
  timestamp: 20
  vulkan_api_event {
    vk_debug_utils_object_name {
      pid: 42
      vk_device: 100
      object_type: 24
      object: 4096
      object_name: "shadow_framebuffer_v2"
    }
  }
}
packet {
  trusted_packet_sequence_id: 1
  timestamp: 25
  vulkan_api_event {
    vk_debug_utils_object_name {
      pid: 42
      vk_device: 100
      object_type: 18
      object: 4096
      object_name: "main_render_pass"
    }
  }
}
packet {
  trusted_packet_sequence_id: 1
  timestamp: 30
  vulkan_api_event {
    vk_debug_utils_object_name {
      pid: 42
      vk_device: 200
      object_type: 24
      object: 4096
      object_name: "offscreen_framebuffer"
    }
  }
}
packet {
  trusted_packet_sequence_id: 1
  timestamp: 40
  vulkan_api_event {
    vk_debug_utils_object_name {
      pid: 42
      vk_device: 100
      object_type: 24
      object: 4096
      object_name: ""
    }
  }
}
packet {
  trusted_packet_sequence_id: 1
  timestamp: 50
  vulkan_api_event {
    vk_debug_utils_object_name {
      pid: 0
      vk_device: 0
      object_type: 18
      object: 8192
    }
  }
}
packet {
  trusted_packet_sequence_id: 1
  timestamp: 60
  vulkan_api_event {
    vk_debug_utils_object_name {
      pid: 42
      vk_device: 100
      object_type: 18
      object: 0
      object_name: "null_handle_is_dropped"
    }
  }
}
packet {
  trusted_packet_sequence_id: 1
  timestamp: 65
  vulkan_api_event {
    vk_debug_utils_object_name {
      pid: 42
      vk_device: 100
      object_type: 24
      object_name: "omitted_handle_is_dropped"
    }
  }
}
packet {
  trusted_packet_sequence_id: 1
  timestamp: 70
  vulkan_api_event {
    vk_debug_utils_object_name {
      pid: 42
      vk_device: 100
      object_type: 24
      object: 4096
      object_name: "swapchain_framebuffer_reused"
    }
  }
}
"""


class GraphicsGpuTrace(TestSuite):

  def test_gpu_counters(self):
    return DiffTestBlueprint(
        trace=Path('gpu_counters.py'),
        query="""
        SELECT "ts", "value", "name", "gpu_id", "description", "unit"
        FROM counter
        JOIN gpu_counter_track
          ON counter.track_id = gpu_counter_track.id
        ORDER BY "ts";
        """,
        out=Csv("""
        "ts","value","name","gpu_id","description","unit"
        11,10.000000,"Vertex / Second",0,"Number of vertices per second","Vertex/s"
        12,14.000000,"Fragment / Second",0,"Number of fragments per second","Pixel/s"
        14,9.000000,"Triangle Acceleration",1,"Number of triangles per ms-ms","Triangle/ms:ms"
        15,0.000000,"Bytes Only",0,"Counter with NONE denominator","B"
        16,0.000000,"Frequency",0,"Counter with numerator only","Hz"
        21,15.500000,"Vertex / Second",0,"Number of vertices per second","Vertex/s"
        22,21.000000,"Fragment / Second",0,"Number of fragments per second","Pixel/s"
        24,7.000000,"Triangle Acceleration",1,"Number of triangles per ms-ms","Triangle/ms:ms"
        25,0.000000,"Bytes Only",0,"Counter with NONE denominator","B"
        26,0.000000,"Frequency",0,"Counter with numerator only","Hz"
        31,0.000000,"Vertex / Second",0,"Number of vertices per second","Vertex/s"
        32,0.000000,"Fragment / Second",0,"Number of fragments per second","Pixel/s"
        34,0.000000,"Triangle Acceleration",1,"Number of triangles per ms-ms","Triangle/ms:ms"
        """))

  def test_gpu_counters_forwards_looking(self):
    return DiffTestBlueprint(
        trace=Path('gpu_counters_forwards_looking.py'),
        query="""
        SELECT ts, value
        FROM counter
        JOIN gpu_counter_track ON counter.track_id = gpu_counter_track.id
        WHERE gpu_counter_track.name = 'forward_counter'
        ORDER BY ts;
        """,
        out=Csv("""
        "ts","value"
        10,100.000000
        20,0.000000
        30,0.000000
        40,50.000000
        """))

  def test_gpu_table(self):
    return DiffTestBlueprint(
        trace=Path('gpu_counters.py'),
        query="""
        SELECT gpu, name, vendor, model, architecture, uuid, machine_id
        FROM gpu
        ORDER BY gpu;
        """,
        out=Csv("""
        "gpu","name","vendor","model","architecture","uuid","machine_id"
        0,"[NULL]","[NULL]","[NULL]","[NULL]","[NULL]",0
        1,"[NULL]","[NULL]","[NULL]","[NULL]","[NULL]",0
        """))

  def test_gpu_info(self):
    return DiffTestBlueprint(
        trace=Path('gpu_info.textproto'),
        query="""
        SELECT gpu, name, vendor, model, architecture, uuid, pci_bdf
        FROM gpu
        ORDER BY gpu;
        """,
        out=Csv("""
        "gpu","name","vendor","model","architecture","uuid","pci_bdf"
        0,"NVIDIA A100-SXM4-80GB","NVIDIA","A100","Ampere","0123456789abcdef0123456789abcdef","0000:01:00.0"
        1,"NVIDIA A100-SXM4-80GB","NVIDIA","A100","Ampere","abcdefabcdefabcdabcdefabcdefabcd","0000:02:00.0"
        """))

  def test_gpu_info_extra_args(self):
    return DiffTestBlueprint(
        trace=Path('gpu_info.textproto'),
        query="""
        SELECT
          g.gpu,
          args.key,
          args.string_value
        FROM gpu g
        JOIN args USING (arg_set_id)
        ORDER BY g.gpu, args.key;
        """,
        out=Csv("""
        "gpu","key","string_value"
        0,"driver_version","535.129.03"
        0,"memory_total_mb","81920"
        """))

  def test_gpu_table_machine_id(self):
    return DiffTestBlueprint(
        trace=Path('gpu_counters.py'),
        trace_modifier=TraceInjector(['gpu_counter_event'],
                                     {'machine_id': 1001}),
        query="""
        SELECT gpu, machine_id
        FROM gpu
        ORDER BY gpu;
        """,
        out=Csv("""
        "gpu","machine_id"
        0,0
        1,0
        """))

  def test_gpu_counter_specs(self):
    return DiffTestBlueprint(
        trace=Path('gpu_counter_specs.textproto'),
        query="""
        SELECT group_id, c.name, c.description, unit
        FROM gpu_counter_group AS g
        JOIN gpu_counter_track AS c
          ON g.track_id = c.id;
        """,
        out=Csv("""
        "group_id","name","description","unit"
        0,"GPU Frequency","clock speed","/s"
        3,"Fragments / vertex","Number of fragments per vertex","Fragment/Vertex"
        2,"Fragments / vertex","Number of fragments per vertex","Fragment/Vertex"
        3,"Fragment / Second","Number of fragments per second","Pixel/s"
        4,"Triangle Acceleration","Number of triangles per ms-ms","Triangle/ms:ms"
        """))

  def test_gpu_counter_groups_custom(self):
    return DiffTestBlueprint(
        trace=Path('gpu_counter_groups_custom.textproto'),
        query="""
        SELECT g.group_id, g.name, g.description,
               t.name as track_name
        FROM gpu_counter_group AS g
        JOIN gpu_counter_track AS t
          ON g.track_id = t.id
        ORDER BY g.group_id, g.name, t.name;
        """,
        out=Csv("""
        "group_id","name","description","track_name"
        0,"[NULL]","[NULL]","Counter D"
        5,"Memory","Memory counters","Counter C"
        5,"Memory","Memory counters","Counter D"
        6,"Compute Core","Compute core counters","Counter A"
        6,"Compute Core","Compute core counters","Counter B"
        100,"L2 Cache","L2 cache counters","Counter C"
        """))

  def test_gpu_context(self):
    return DiffTestBlueprint(
        trace=Path('gpu_context.textproto'),
        query="""
        INCLUDE PERFETTO MODULE std.gpu.context;
        SELECT context_id, pid, api
        FROM gpu_context
        ORDER BY context_id;
        """,
        out=Csv("""
        "context_id","pid","api"
        1,100,"VULKAN"
        2,200,"CUDA"
        """))

  def test_gpu_render_stages(self):
    return DiffTestBlueprint(
        trace=Path('gpu_render_stages.py'),
        query='''
          SELECT
            g.name AS track_name,
            g.description AS track_desc,
            ts,
            dur,
            s.name AS slice_name,
            depth,
            args.flat_key,
            args.string_value,
            s.context_id,
            render_target,
            render_target_name,
            render_pass,
            render_pass_name,
            command_buffer,
            command_buffer_name,
            submission_id,
            hw_queue_id,
            render_subpasses
          FROM gpu_track g
          JOIN gpu_slice s ON g.id = s.track_id
          LEFT JOIN (
            SELECT arg_set_id, flat_key, string_value
            FROM args
            WHERE args.key IS NULL OR args.key NOT IN (
              'context_id',
              'render_target',
              'render_target_name',
              'render_pass',
              'render_pass_name',
              'command_buffer',
              'command_buffer_name',
              'submission_id',
              'hw_queue_id',
              'render_subpasses',
              'render_stage_category',
              'render_stage_name',
              'upid',
              'standard_stage',
              'parent_stage_id',
              'render_pass_instance_id'
            )
          ) args USING (arg_set_id)
          ORDER BY ts;
        ''',
        out=Csv('''
          "track_name","track_desc","ts","dur","slice_name","depth","flat_key","string_value","context_id","render_target","render_target_name","render_pass","render_pass_name","command_buffer","command_buffer_name","submission_id","hw_queue_id","render_subpasses"
          "queue 1","queue desc 1",0,5,"render stage(1)",0,"[NULL]","[NULL]",0,0,"[NULL]",0,"[NULL]",0,"[NULL]",0,1,"[NULL]"
          "queue 0","queue desc 0",0,5,"stage 0",0,"[NULL]","[NULL]",42,0,"[NULL]",0,"[NULL]",0,"[NULL]",0,0,"[NULL]"
          "queue 1","queue desc 1",10,5,"stage 1",0,"description","stage desc 1",42,0,"[NULL]",0,"[NULL]",0,"[NULL]",0,1,"[NULL]"
          "queue 2","[NULL]",20,5,"stage 2",0,"[NULL]","[NULL]",42,0,"[NULL]",0,"[NULL]",0,"[NULL]",0,2,"[NULL]"
          "queue 0","queue desc 0",30,5,"stage 3",0,"[NULL]","[NULL]",42,0,"[NULL]",0,"[NULL]",0,"[NULL]",0,0,"[NULL]"
          "Unknown GPU Queue 3","[NULL]",40,5,"render stage(4)",0,"[NULL]","[NULL]",42,0,"[NULL]",0,"[NULL]",0,"[NULL]",0,3,"[NULL]"
          "queue 0","queue desc 0",50,5,"stage 0",0,"key1","value1",42,0,"[NULL]",0,"[NULL]",0,"[NULL]",0,0,"[NULL]"
          "queue 0","queue desc 0",60,5,"stage 0",0,"key1","value1",42,0,"[NULL]",0,"[NULL]",0,"[NULL]",0,0,"[NULL]"
          "queue 0","queue desc 0",60,5,"stage 0",0,"key2","value2",42,0,"[NULL]",0,"[NULL]",0,"[NULL]",0,0,"[NULL]"
          "queue 0","queue desc 0",70,5,"stage 0",0,"key1","[NULL]",42,0,"[NULL]",0,"[NULL]",0,"[NULL]",0,0,"[NULL]"
          "queue 0","queue desc 0",80,5,"stage 2",0,"[NULL]","[NULL]",42,0,"[NULL]",0,"[NULL]",0,"[NULL]",0,0,"[NULL]"
          "queue 0","queue desc 0",90,5,"stage 0",0,"[NULL]","[NULL]",42,16,"[NULL]",32,"[NULL]",48,"[NULL]",0,0,"[NULL]"
          "queue 0","queue desc 0",100,5,"stage 0",0,"[NULL]","[NULL]",42,16,"[NULL]",16,"[NULL]",16,"command_buffer",0,0,"[NULL]"
          "queue 0","queue desc 0",110,5,"stage 0",0,"[NULL]","[NULL]",42,16,"[NULL]",16,"render_pass",16,"command_buffer",0,0,"[NULL]"
          "queue 0","queue desc 0",120,5,"stage 0",0,"correlation_id","rp:#42",42,16,"framebuffer",16,"render_pass",16,"command_buffer",0,0,"[NULL]"
          "queue 0","queue desc 0",130,5,"stage 0",0,"[NULL]","[NULL]",42,16,"renamed_buffer",0,"[NULL]",0,"[NULL]",0,0,"[NULL]"
          "Unknown GPU Queue 4294967295","[NULL]",140,5,"render stage(18446744073709551615)",0,"[NULL]","[NULL]",42,0,"[NULL]",0,"[NULL]",0,"[NULL]",0,4294967295,"[NULL]"
          "queue 0","queue desc 0",150,5,"stage 0",0,"[NULL]","[NULL]",42,0,"[NULL]",0,"[NULL]",0,"[NULL]",0,0,"0"
          "queue 0","queue desc 0",160,5,"stage 0",0,"[NULL]","[NULL]",42,0,"[NULL]",0,"[NULL]",0,"[NULL]",0,0,"63,64"
          "queue 0","queue desc 0",170,5,"stage 0",0,"[NULL]","[NULL]",42,0,"[NULL]",0,"[NULL]",0,"[NULL]",0,0,"64"
          "queue 0","queue desc 0",180,5,"stage 0",0,"[NULL]","[NULL]",42,0,"[NULL]",0,"[NULL]",0,"[NULL]",0,0,"3,68,69,70,71"
      '''))

  def test_gpu_render_stages_interned_spec(self):
    return DiffTestBlueprint(
        trace=Path('gpu_render_stages_interned_spec.textproto'),
        query='''
          SELECT
            g.name AS track_name,
            g.description AS track_desc,
            ts,
            dur,
            s.name AS slice_name,
            depth,
            args.flat_key,
            args.string_value,
            s.context_id,
            render_target,
            render_target_name,
            render_pass,
            render_pass_name,
            command_buffer,
            command_buffer_name,
            submission_id,
            hw_queue_id,
            render_subpasses
          FROM gpu_track g
          JOIN gpu_slice s ON g.id = s.track_id
          LEFT JOIN (
            SELECT arg_set_id, flat_key, string_value
            FROM args
            WHERE args.key IS NULL OR args.key NOT IN (
              'context_id',
              'render_target',
              'render_target_name',
              'render_pass',
              'render_pass_name',
              'command_buffer',
              'command_buffer_name',
              'submission_id',
              'hw_queue_id',
              'render_subpasses',
              'render_stage_category',
              'render_stage_name',
              'upid'
            )
          ) args USING (arg_set_id)
          ORDER BY ts;
        ''',
        out=Csv('''
          "track_name","track_desc","ts","dur","slice_name","depth","flat_key","string_value","context_id","render_target","render_target_name","render_pass","render_pass_name","command_buffer","command_buffer_name","submission_id","hw_queue_id","render_subpasses"
          "vertex","vertex queue",100,10,"binning",0,"description","binning graphics",0,0,"[NULL]",0,"[NULL]",0,"[NULL]",0,1,"[NULL]"
          "fragment","fragment queue",200,10,"render",0,"description","render graphics",0,0,"[NULL]",0,"[NULL]",0,"[NULL]",0,2,"[NULL]"
          "queue2","queue2 description",300,10,"render",0,"description","render graphics",0,0,"[NULL]",0,"[NULL]",0,"[NULL]",0,1,"[NULL]"
        '''))

  def test_vulkan_api_events(self):
    return DiffTestBlueprint(
        trace=Path('vulkan_api_events.py'),
        query="""
        SELECT
          g.name AS track_name,
          g.description AS track_desc,
          ts,
          dur,
          s.name AS slice_name,
          depth,
          s.context_id,
          command_buffer,
          extract_arg(s.arg_set_id, 'command_buffers[0]') as cb0,
          extract_arg(s.arg_set_id, 'command_buffers[1]') as cb1,
          extract_arg(s.arg_set_id, 'command_buffers[2]') as cb2,
          submission_id,
          extract_arg(s.arg_set_id, 'tid') as tid,
          extract_arg(s.arg_set_id, 'pid') as pid
        FROM gpu_track g
        JOIN gpu_slice s ON g.id = s.track_id
        ORDER BY ts;
        """,
        out=Csv('''
          "track_name","track_desc","ts","dur","slice_name","depth","context_id","command_buffer","cb0","cb1","cb2","submission_id","tid","pid"
          "Vulkan Events","[NULL]",10,2,"vkQueueSubmit",0,"[NULL]",100,100,"[NULL]","[NULL]",1,43,42
          "Vulkan Events","[NULL]",20,2,"vkQueueSubmit",0,"[NULL]",200,200,300,400,2,45,44
        '''))

  def test_vulkan_debug_names(self):
    return DiffTestBlueprint(
        trace=TextProto(_VULKAN_DEBUG_NAMES_TRACE),
        query="""
        INCLUDE PERFETTO MODULE std.gpu.vulkan_debug_names;
        SELECT
          d.ts,
          p.pid,
          d.vk_device,
          d.object_type,
          d.object,
          d.name
        FROM gpu_vulkan_debug_names d
        LEFT JOIN process p USING (upid)
        ORDER BY d.ts, d.id;
        """,
        out=Csv('''
          "ts","pid","vk_device","object_type","object","name"
          10,42,100,24,4096,"swapchain_framebuffer"
          20,42,100,24,4096,"shadow_framebuffer"
          20,42,100,24,4096,"shadow_framebuffer_v2"
          25,42,100,18,4096,"main_render_pass"
          30,42,200,24,4096,"offscreen_framebuffer"
          40,42,100,24,4096,"[NULL]"
          50,"[NULL]","[NULL]",18,8192,"[NULL]"
          70,42,100,24,4096,"swapchain_framebuffer_reused"
        '''))

  def test_vulkan_debug_names_point_in_time_lookup(self):
    # The name in effect at a timestamp is the newest row at or before it,
    # breaking ties on id. The NULL tombstone hides the cleared name without
    # affecting the same handle value on another device or another object_type,
    # and a name set after the tombstone resolves again.
    return DiffTestBlueprint(
        trace=TextProto(_VULKAN_DEBUG_NAMES_TRACE),
        query="""
        INCLUDE PERFETTO MODULE std.gpu.vulkan_debug_names;
        WITH snapshot(ts, vk_device, object_type) AS (
          VALUES
            (5, 100, 24), (15, 100, 24), (25, 100, 24), (35, 100, 24),
            (45, 100, 18), (45, 100, 24), (45, 200, 24), (75, 100, 24)
        )
        SELECT
          snapshot.ts AS snapshot_ts,
          snapshot.vk_device,
          snapshot.object_type,
          (
            SELECT name
            FROM gpu_vulkan_debug_names
            WHERE vk_device = snapshot.vk_device
              AND object_type = snapshot.object_type
              AND object = 4096
              AND ts <= snapshot.ts
            ORDER BY ts DESC, id DESC
            LIMIT 1
          ) AS name
        FROM snapshot
        ORDER BY snapshot.ts, snapshot.vk_device, snapshot.object_type;
        """,
        out=Csv('''
          "snapshot_ts","vk_device","object_type","name"
          5,100,24,"[NULL]"
          15,100,24,"swapchain_framebuffer"
          25,100,24,"shadow_framebuffer_v2"
          35,100,24,"shadow_framebuffer_v2"
          45,100,18,"main_render_pass"
          45,100,24,"[NULL]"
          45,200,24,"offscreen_framebuffer"
          75,100,24,"swapchain_framebuffer_reused"
        '''))

  def test_vulkan_debug_names_render_stage_tombstones(self):
    # Clearing a high-bit uint64 framebuffer name with "" and destroying the
    # render pass (object_name omitted) remove their names from later render
    # stage slices instead of leaving an empty or stale name; the renamed
    # command buffer resolves to its new name, and so does the framebuffer
    # handle once it is named again after the tombstone.
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 0
          interned_data {
            graphics_contexts {
              iid: 1
              pid: 42
              api: VULKAN
            }
            gpu_specifications {
              iid: 1
              name: "queue 0"
              description: "queue desc 0"
            }
            gpu_specifications {
              iid: 2
              name: "stage 0"
              description: "stage desc 0"
            }
          }
          sequence_flags: 1
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 1
          vulkan_api_event {
            vk_debug_utils_object_name {
              pid: 42
              vk_device: 9223372036854775809
              object_type: 24
              object: 18446744073709551614
              object_name: "framebuffer"
            }
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 2
          vulkan_api_event {
            vk_debug_utils_object_name {
              pid: 42
              vk_device: 9223372036854775809
              object_type: 18
              object: 32
              object_name: "render_pass"
            }
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 3
          vulkan_api_event {
            vk_debug_utils_object_name {
              pid: 42
              vk_device: 9223372036854775809
              object_type: 6
              object: 48
              object_name: "command_buffer"
            }
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 10
          gpu_render_stage_event {
            event_id: 1
            duration: 5
            hw_queue_iid: 1
            stage_iid: 2
            context: 1
            render_target_handle: 18446744073709551614
            render_pass_handle: 32
            command_buffer_handle: 48
          }
          sequence_flags: 2
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 20
          vulkan_api_event {
            vk_debug_utils_object_name {
              pid: 42
              vk_device: 9223372036854775809
              object_type: 24
              object: 18446744073709551614
              object_name: ""
            }
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 21
          vulkan_api_event {
            vk_debug_utils_object_name {
              pid: 42
              vk_device: 9223372036854775809
              object_type: 18
              object: 32
            }
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 22
          vulkan_api_event {
            vk_debug_utils_object_name {
              pid: 42
              vk_device: 9223372036854775809
              object_type: 6
              object: 48
              object_name: "command_buffer_renamed"
            }
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 30
          gpu_render_stage_event {
            event_id: 2
            duration: 5
            hw_queue_iid: 1
            stage_iid: 2
            context: 1
            render_target_handle: 18446744073709551614
            render_pass_handle: 32
            command_buffer_handle: 48
          }
          sequence_flags: 2
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 40
          vulkan_api_event {
            vk_debug_utils_object_name {
              pid: 42
              vk_device: 9223372036854775809
              object_type: 24
              object: 18446744073709551614
              object_name: "framebuffer_reused"
            }
          }
        }
        packet {
          trusted_packet_sequence_id: 1
          timestamp: 50
          gpu_render_stage_event {
            event_id: 3
            duration: 5
            hw_queue_iid: 1
            stage_iid: 2
            context: 1
            render_target_handle: 18446744073709551614
            render_pass_handle: 32
            command_buffer_handle: 48
          }
          sequence_flags: 2
        }
        """),
        query="""
        INCLUDE PERFETTO MODULE std.gpu.vulkan_debug_names;
        SELECT
          s.ts,
          s.render_target,
          s.render_target_name,
          (
            SELECT v.vk_device
            FROM gpu_vulkan_debug_names v
            WHERE v.object = s.render_target
            LIMIT 1
          ) AS vk_device,
          s.render_pass,
          s.render_pass_name,
          s.command_buffer,
          s.command_buffer_name
        FROM gpu_slice s
        ORDER BY s.ts;
        """,
        out=Csv('''
          "ts","render_target","render_target_name","vk_device","render_pass","render_pass_name","command_buffer","command_buffer_name"
          10,-2,"framebuffer",-9223372036854775807,32,"render_pass",48,"command_buffer"
          30,-2,"[NULL]",-9223372036854775807,32,"[NULL]",48,"command_buffer_renamed"
          50,-2,"framebuffer_reused",-9223372036854775807,32,"[NULL]",48,"command_buffer_renamed"
        '''))

  def test_gpu_render_stages_vulkan_debug_names(self):
    # Every add_vk_debug_marker call of the synthetic gpu_render_stages trace
    # is recorded as one row with its pid resolved to a process, so the table
    # also covers traces that were written for render stage naming only.
    return DiffTestBlueprint(
        trace=Path('gpu_render_stages.py'),
        query="""
        INCLUDE PERFETTO MODULE std.gpu.vulkan_debug_names;
        SELECT
          d.ts,
          p.pid,
          d.vk_device,
          d.object_type,
          d.object,
          d.name
        FROM gpu_vulkan_debug_names d
        LEFT JOIN process p USING (upid)
        ORDER BY d.ts, d.id;
        """,
        out=Csv('''
          "ts","pid","vk_device","object_type","object","name"
          91,100,1,6,16,"command_buffer"
          101,100,1,18,16,"render_pass"
          111,100,1,24,16,"framebuffer"
          121,100,1,24,16,"renamed_buffer"
        '''))

  def test_gpu_log(self):
    return DiffTestBlueprint(
        trace=Path('gpu_log.py'),
        query="""
        SELECT scope, track.name AS track_name, ts, dur, gpu_slice.name AS slice_name,
          key, string_value AS value
        FROM gpu_track
        LEFT JOIN track USING (id)
        LEFT JOIN gpu_slice ON gpu_track.id = gpu_slice.track_id
        LEFT JOIN args USING (arg_set_id)
        ORDER BY ts, slice_name, key;
        """,
        out=Csv("""
        "scope","track_name","ts","dur","slice_name","key","value"
        "gpu_log","GPU Log",1,0,"VERBOSE","message","message0"
        "gpu_log","GPU Log",1,0,"VERBOSE","tag","tag0"
        "gpu_log","GPU Log",2,0,"DEBUG","message","message1"
        "gpu_log","GPU Log",2,0,"DEBUG","tag","tag0"
        "gpu_log","GPU Log",3,0,"INFO","message","message2"
        "gpu_log","GPU Log",3,0,"INFO","tag","tag0"
        "gpu_log","GPU Log",4,0,"ERROR","message","message4"
        "gpu_log","GPU Log",4,0,"ERROR","tag","tag0"
        "gpu_log","GPU Log",4,0,"WARNING","message","message3"
        "gpu_log","GPU Log",4,0,"WARNING","tag","tag0"
        "gpu_log","GPU Log",5,0,"VERBOSE","message","message5"
        "gpu_log","GPU Log",5,0,"VERBOSE","tag","tag1"
        """))

  def test_gpu_render_stages_overlapping(self):
    return DiffTestBlueprint(
        trace=Path('gpu_render_stages_overlapping.py'),
        query='''
          SELECT
            g.name AS track_name,
            ts,
            dur,
            s.name AS slice_name,
            depth
          FROM gpu_track g
          JOIN gpu_slice s ON g.id = s.track_id
          ORDER BY ts;
        ''',
        out=Csv('''
          "track_name","ts","dur","slice_name","depth"
          "queue 1",100,10,"stage 1",0
          "queue 1",105,10,"stage 1",0
        '''))

  def test_gpu_render_stages_per_process(self):
    return DiffTestBlueprint(
        trace=DataPath('gpu_render_stages.pftrace'),
        query='''
          SELECT
            CASE
              WHEN g.name LIKE 'vkcube%' THEN 'vkcube_process'
              WHEN g.name LIKE 'vulkan_sam%' THEN 'vulkan_sam_process'
              ELSE 'other'
            END AS process_indicator,
            COUNT(DISTINCT g.id) AS distinct_track_count,
            COUNT(*) AS total_slices
          FROM gpu_track g
          JOIN gpu_slice s ON g.id = s.track_id
          WHERE g.name LIKE 'vkcube%' OR g.name LIKE 'vulkan_sam%'
          GROUP BY process_indicator
          ORDER BY process_indicator;
        ''',
        out=Csv('''
          "process_indicator","distinct_track_count","total_slices"
          "vkcube_process",6,3220
          "vulkan_sam_process",22,111019
        '''))

  def test_gpu_counter_duplicate_ids_different_sequences(self):
    # With the legacy inline counter_descriptor path, counter specs are
    # globally keyed by counter_id. The second sequence's spec is rejected
    # as a duplicate, so only the first sequence's data is recorded.
    return DiffTestBlueprint(
        trace=TextProto(r"""
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 0
            gpu_counter_event {
              gpu_id: 0
              counter_descriptor {
                specs {
                  counter_id: 1
                  name: "CounterA"
                  description: "desc A"
                }
              }
            }
          }
          packet {
            trusted_packet_sequence_id: 2
            timestamp: 0
            gpu_counter_event {
              gpu_id: 1
              counter_descriptor {
                specs {
                  counter_id: 1
                  name: "CounterA"
                  description: "desc A"
                }
              }
            }
          }
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 10
            gpu_counter_event {
              gpu_id: 0
              counters { counter_id: 1 int_value: 100 }
            }
          }
          packet {
            trusted_packet_sequence_id: 2
            timestamp: 10
            gpu_counter_event {
              gpu_id: 1
              counters { counter_id: 1 int_value: 200 }
            }
          }
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 20
            gpu_counter_event {
              gpu_id: 0
              counters { counter_id: 1 int_value: 150 }
            }
          }
          packet {
            trusted_packet_sequence_id: 2
            timestamp: 20
            gpu_counter_event {
              gpu_id: 1
              counters { counter_id: 1 int_value: 250 }
            }
          }
        """),
        query="""
          SELECT ts, value, name, gpu_id
          FROM counter
          JOIN gpu_counter_track ON counter.track_id = gpu_counter_track.id
          ORDER BY gpu_id, ts;
        """,
        out=Csv("""
          "ts","value","name","gpu_id"
          10,200.000000,"CounterA",0
          10,150.000000,"CounterA",0
          20,250.000000,"CounterA",0
          20,0.000000,"CounterA",0
        """))

  def test_gpu_counter_interned_descriptor(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
          # Data source 1: register counter descriptor via interning
          packet {
            trusted_packet_sequence_id: 1
            sequence_flags: 1
            interned_data {
              gpu_counter_descriptors {
                iid: 1
                gpu_id: 0
                counter_descriptor {
                  specs {
                    counter_id: 1
                    name: "CounterA"
                    description: "desc A"
                  }
                }
              }
            }
          }
          # Data source 2: same counter_id, different sequence
          packet {
            trusted_packet_sequence_id: 2
            sequence_flags: 1
            interned_data {
              gpu_counter_descriptors {
                iid: 1
                gpu_id: 1
                counter_descriptor {
                  specs {
                    counter_id: 1
                    name: "CounterB"
                    description: "desc B"
                  }
                }
              }
            }
          }
          # Data source 1: reference interned descriptor + emit data
          packet {
            trusted_packet_sequence_id: 1
            sequence_flags: 2
            timestamp: 10
            gpu_counter_event {
              counter_descriptor_iid: 1
              counters { counter_id: 1 int_value: 100 }
            }
          }
          # Data source 2: reference interned descriptor + emit data
          packet {
            trusted_packet_sequence_id: 2
            sequence_flags: 2
            timestamp: 10
            gpu_counter_event {
              counter_descriptor_iid: 1
              counters { counter_id: 1 int_value: 200 }
            }
          }
          # Second batch of data
          packet {
            trusted_packet_sequence_id: 1
            sequence_flags: 2
            timestamp: 20
            gpu_counter_event {
              counter_descriptor_iid: 1
              counters { counter_id: 1 int_value: 150 }
            }
          }
          packet {
            trusted_packet_sequence_id: 2
            sequence_flags: 2
            timestamp: 20
            gpu_counter_event {
              counter_descriptor_iid: 1
              counters { counter_id: 1 int_value: 250 }
            }
          }
        """),
        query="""
          SELECT ts, value, name, gpu_id
          FROM counter
          JOIN gpu_counter_track ON counter.track_id = gpu_counter_track.id
          ORDER BY gpu_id, ts;
        """,
        out=Csv("""
          "ts","value","name","gpu_id"
          10,150.000000,"CounterA",0
          20,0.000000,"CounterA",0
          10,250.000000,"CounterB",1
          20,0.000000,"CounterB",1
        """))

  def test_gpu_counter_interned_descriptor_domains(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
          packet {
            trusted_packet_sequence_id: 1
            sequence_flags: 1
            interned_data {
              gpu_counter_descriptors {
                iid: 1 gpu_id: 2 gpu_domain_id: 0
                counter_descriptor { specs { counter_id: 1 name: "Power" } }
              }
              gpu_counter_descriptors {
                iid: 2 gpu_id: 2 gpu_domain_id: 7
                counter_descriptor { specs { counter_id: 1 name: "Power" } }
              }
              gpu_counter_descriptors {
                iid: 3 gpu_id: 2
                counter_descriptor { specs { counter_id: 1 name: "Power" } }
              }
            }
          }
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 10
            gpu_counter_event { counter_descriptor_iid: 1
              counters { counter_id: 1 int_value: 10 } }
          }
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 20
            gpu_counter_event { counter_descriptor_iid: 2
              counters { counter_id: 1 int_value: 20 } }
          }
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 30
            gpu_counter_event { counter_descriptor_iid: 3
              counters { counter_id: 1 int_value: 30 } }
          }
        """),
        query="""
          SELECT c.ts, g.name, g.gpu_id,
                 extract_arg(t.dimension_arg_set_id, 'gpu_domain') AS domain
          FROM counter c
          JOIN gpu_counter_track g ON g.id = c.track_id
          JOIN track t ON t.id = c.track_id
          ORDER BY c.ts;
        """,
        out=Csv("""
          "ts","name","gpu_id","domain"
          10,"Power",2,0
          20,"Power",2,7
          30,"Power",2,"[NULL]"
        """))

  def test_gpu_counter_missing_timestamp_dropped(self):
    # A GpuCounterEvent packet without a timestamp on the containing TracePacket
    # cannot be placed on the timeline, so it is dropped at tokenization time
    # and counted in the gpu_counters_missing_timestamp stat.
    return DiffTestBlueprint(
        trace=TextProto(r"""
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 10
            gpu_counter_event {
              gpu_id: 0
              counter_descriptor {
                specs {
                  counter_id: 1
                  name: "CounterA"
                  description: "desc A"
                }
              }
              counters { counter_id: 1 int_value: 100 }
            }
          }
          packet {
            trusted_packet_sequence_id: 1
            gpu_counter_event {
              gpu_id: 0
              counters { counter_id: 1 int_value: 200 }
            }
          }
        """),
        query="""
          SELECT
            (SELECT count(*) FROM counter
             JOIN gpu_counter_track ON counter.track_id = gpu_counter_track.id)
              AS sample_count,
            (SELECT value FROM stats
             WHERE name = 'gpu_counters_missing_timestamp') AS dropped;
        """,
        out=Csv("""
          "sample_count","dropped"
          1,1
        """))

  def test_gpu_counter_descriptor_parsed_without_timestamp(self):
    # The descriptor section of a GpuCounterEvent is handled at tokenization
    # time independently of the event section. Even though the descriptor packet
    # has no timestamp (so it is dropped as a sample-bearing event), the track is
    # still set up, so a later timestamped sample resolves to it.
    return DiffTestBlueprint(
        trace=TextProto(r"""
          packet {
            trusted_packet_sequence_id: 1
            gpu_counter_event {
              gpu_id: 0
              counter_descriptor {
                specs {
                  counter_id: 1
                  name: "CounterA"
                  description: "desc A"
                  # VALUE_DIRECTION_FORWARDS_LOOKING, so the sample value lands on
                  # its own timestamp (avoids the backwards-looking placeholder).
                  value_direction: 2
                }
              }
            }
          }
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 10
            gpu_counter_event {
              gpu_id: 0
              counters { counter_id: 1 int_value: 100 }
            }
          }
        """),
        query="""
          SELECT
            (SELECT value FROM stats
             WHERE name = 'gpu_counters_missing_timestamp') AS dropped,
            ts, value, name, gpu_id
          FROM counter
          JOIN gpu_counter_track ON counter.track_id = gpu_counter_track.id
          ORDER BY ts;
        """,
        out=Csv("""
          "dropped","ts","value","name","gpu_id"
          0,10,100.000000,"CounterA",0
        """))

  def test_gpu_render_stages_flow(self):
    return DiffTestBlueprint(
        trace=Path('gpu_render_stages_flow.textproto'),
        query='''
          SELECT
            slice_out.name AS source_slice,
            slice_in.name AS dest_slice
          FROM flow
          JOIN slice AS slice_out ON flow.slice_out = slice_out.id
          JOIN slice AS slice_in ON flow.slice_in = slice_in.id
          ORDER BY slice_out.ts, slice_in.ts;
        ''',
        out=Csv('''
          "source_slice","dest_slice"
          "HostSubmit","softmax"
          "softmax","cudaEventWait"
          "softmax","matmul"
        '''))

  def test_gpu_api_arg(self):
    return DiffTestBlueprint(
        trace=Path('gpu_api_slice.textproto'),
        query='''
          SELECT
            s.name AS slice_name,
            extract_arg(s.arg_set_id, 'gpu_api') AS gpu_api
          FROM slice s
          WHERE extract_arg(s.arg_set_id, 'gpu_api') IS NOT NULL
          ORDER BY s.ts;
        ''',
        out=Csv('''
          "slice_name","gpu_api"
          "cuLaunchKernel","GPU_API_CUDA"
          "vkCmdDispatch","GPU_API_VULKAN"
        '''))

  def test_gpu_compute_kernel(self):
    return DiffTestBlueprint(
        trace=Path('gpu_compute_kernel.textproto'),
        query='''
          SELECT
            s.name AS slice_name,
            extract_arg(s.arg_set_id, 'kernel_name') AS kernel_name,
            extract_arg(s.arg_set_id, 'kernel_demangled_name')
              AS kernel_demangled_name,
            extract_arg(s.arg_set_id, 'arch') AS arch
          FROM gpu_slice s
          WHERE extract_arg(s.arg_set_id, 'kernel_name') IS NOT NULL
          ORDER BY s.ts;
        ''',
        out=Csv('''
          "slice_name","kernel_name","kernel_demangled_name","arch"
          "Kernel","_Z9vectorAddPfS_S_i","vectorAdd(float*, float*, float*, int)","sm_80"
          "Kernel","_Z6matMulPfS_S_ii","matMul(float*, float*, float*, int, int)","sm_80"
          "Kernel","_Z9vectorAddPfS_S_i","vectorAdd(float*, float*, float*, int)","sm_80"
        '''))

  def test_gpu_compute_launch(self):
    return DiffTestBlueprint(
        trace=Path('gpu_compute_launch.textproto'),
        query='''
          SELECT
            s.name AS slice_name,
            extract_arg(s.arg_set_id, 'kernel_name') AS kernel_name,
            extract_arg(s.arg_set_id, 'launch.grid_size.x') AS grid_x,
            extract_arg(s.arg_set_id, 'launch.grid_size.y') AS grid_y,
            extract_arg(s.arg_set_id, 'launch.grid_size.z') AS grid_z,
            extract_arg(s.arg_set_id, 'launch.workgroup_size.x') AS wg_x,
            extract_arg(s.arg_set_id, 'launch.workgroup_size.y') AS wg_y,
            extract_arg(s.arg_set_id, 'launch.workgroup_size.z') AS wg_z,
            extract_arg(s.arg_set_id, 'registers_per_thread') AS regs,
            extract_arg(s.arg_set_id, 'shared_mem_dynamic') AS shmem
          FROM gpu_slice s
          ORDER BY s.ts;
        ''',
        out=Csv('''
          "slice_name","kernel_name","grid_x","grid_y","grid_z","wg_x","wg_y","wg_z","regs","shmem"
          "vectorAdd","_Z9vectorAddPfS_S_i",256,1,1,128,1,1,32,4096
        '''))

  # A named render stage event's slice takes the event's name, so the stage
  # name must survive as an arg.
  def test_gpu_render_stage_name(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 0
            interned_data {
              gpu_specifications {
                iid: 1
                name: "Compute Queue"
                category: COMPUTE
              }
              gpu_specifications {
                iid: 2
                name: "Kernel"
                category: COMPUTE
              }
              gpu_specifications {
                iid: 3
                name: "MemoryTransfer"
                category: OTHER
              }
            }
            sequence_flags: 1
          }
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 100
            gpu_render_stage_event {
              event_id: 0
              duration: 10
              hw_queue_iid: 1
              stage_iid: 2
              name: "vectorAdd"
            }
            sequence_flags: 2
          }
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 200
            gpu_render_stage_event {
              event_id: 1
              duration: 10
              hw_queue_iid: 1
              stage_iid: 3
              name: "Memcpy HtoD"
            }
            sequence_flags: 2
          }
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 300
            gpu_render_stage_event {
              event_id: 2
              duration: 10
              hw_queue_iid: 1
              stage_iid: 2
            }
            sequence_flags: 2
          }
          packet {
            trusted_packet_sequence_id: 2
            timestamp: 0
            gpu_render_stage_event {
              specifications {
                hw_queue { name: "queue 0" }
                stage { name: "MemorySet" }
              }
            }
          }
          packet {
            trusted_packet_sequence_id: 2
            timestamp: 400
            gpu_render_stage_event {
              event_id: 3
              duration: 10
              hw_queue_id: 0
              stage_id: 0
              name: "Memset"
            }
          }
        """),
        query='''
          SELECT
            s.ts,
            s.name AS slice_name,
            extract_arg(s.arg_set_id, 'render_stage_name') AS render_stage_name
          FROM gpu_slice s
          ORDER BY s.ts;
        ''',
        out=Csv('''
          "ts","slice_name","render_stage_name"
          100,"vectorAdd","Kernel"
          200,"Memcpy HtoD","MemoryTransfer"
          300,"Kernel","Kernel"
          400,"Memset","MemorySet"
        '''))

  def test_gpu_frequency_event(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
          packet {
            timestamp: 1000
            generic_gpu_frequency_event {
              gpu_id: 0
              frequency_khz: 1500000
            }
          }
          packet {
            timestamp: 2000
            generic_gpu_frequency_event {
              gpu_id: 0
              frequency_khz: 2100000
            }
          }
        """),
        query='''
          SELECT
            t.name AS track_name,
            t.type AS track_type,
            c.ts,
            c.value
          FROM counter c
          JOIN counter_track t ON c.track_id = t.id
          WHERE t.type = 'gpu_frequency'
          ORDER BY c.ts;
        ''',
        out=Csv('''
          "track_name","track_type","ts","value"
          "gpufreq","gpu_frequency",1000,1500000.000000
          "gpufreq","gpu_frequency",2000,2100000.000000
        '''))

  # VALUE_TYPE_UNSPECIFIED, STANDARD_COUNTER_UNSPECIFIED, and unset fields map
  # to NULL.
  def test_gpu_counter_spec_metadata(self):
    return DiffTestBlueprint(
        trace=Path('gpu_counter_spec_metadata.textproto'),
        query='''
          SELECT
            counter_id,
            name,
            unit,
            short_description,
            value_type,
            standard_counter
          FROM gpu_counter_track
          ORDER BY counter_id;
        ''',
        out=Csv('''
          "counter_id","name","unit","short_description","value_type","standard_counter"
          1,"GPU Active Cycles","Cycle","Active cycles","VALUE_TYPE_INCREMENTAL_SUM","STANDARD_COUNTER_ACTIVE_CYCLES"
          2,"ALU Active Cycles","Cycle","ALU cycles","VALUE_TYPE_INCREMENTAL_SUM","[NULL]"
          3,"ALU Utilization","%","ALU util","VALUE_TYPE_PERCENT","STANDARD_COUNTER_SHADER_ALU_UTILIZATION"
          4,"Memory Read Bandwidth","B/s","Read bandwidth","VALUE_TYPE_PER_TIME_RATE","STANDARD_COUNTER_MEMORY_READ_BANDWIDTH"
          5,"Shader Core Active Cycles","Cycle","Shader core cycles","VALUE_TYPE_INCREMENTAL_SUM","[NULL]"
          6,"Unspecified Counter Enums","[NULL]","[NULL]","[NULL]","[NULL]"
          7,"Cycles per Fragment","Cycle/Fragment","Cycles/fragment","VALUE_TYPE_RATIO","[NULL]"
          8,"GPU Temperature","C","GPU temp","VALUE_TYPE_INSTANTANEOUS","[NULL]"
        '''))

  # A trace whose counter specs set none of the new fields. Only counter_id,
  # which every spec has, is filled.
  def test_gpu_counter_spec_legacy(self):
    return DiffTestBlueprint(
        trace=Path('gpu_counter_specs.textproto'),
        query='''
          SELECT
            counter_id,
            name,
            unit,
            short_description,
            value_type,
            standard_counter
          FROM gpu_counter_track
          ORDER BY counter_id;
        ''',
        out=Csv('''
          "counter_id","name","unit","short_description","value_type","standard_counter"
          1,"GPU Frequency","/s","[NULL]","[NULL]","[NULL]"
          2,"Fragments / vertex","Fragment/Vertex","[NULL]","[NULL]","[NULL]"
          3,"Fragment / Second","Pixel/s","[NULL]","[NULL]","[NULL]"
          4,"Triangle Acceleration","Triangle/ms:ms","[NULL]","[NULL]","[NULL]"
        '''))

  # Backwards-looking (default) GPU counter weights shift onto the previous
  # timestamp's counter row alongside the value. The first sample's value and
  # weight are discarded, explicit weight 0.0 is kept, unset weight creates no
  # row, and the trailing placeholder has no weight row.
  def test_gpu_counter_weight_backwards_looking(self):
    return DiffTestBlueprint(
        trace=TextProto(r'''
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 100
            gpu_counter_event {
              counter_descriptor {
                specs {
                  counter_id: 1
                  name: "Cycles per Fragment"
                  value_type: VALUE_TYPE_RATIO
                }
              }
              counters { counter_id: 1 double_value: 99.0 weight: 500.0 }
            }
          }
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 200
            gpu_counter_event {
              counters { counter_id: 1 double_value: 20.0 weight: 100.0 }
            }
          }
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 300
            gpu_counter_event {
              counters { counter_id: 1 double_value: 0.0 weight: 0.0 }
            }
          }
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 400
            gpu_counter_event {
              counters { counter_id: 1 double_value: 50.0 }
            }
          }
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 500
            gpu_counter_event {
              counters { counter_id: 1 double_value: 40.0 weight: 300.0 }
            }
          }
        '''),
        query='''
          INCLUDE PERFETTO MODULE std.gpu.counters;
          SELECT
            c.ts,
            c.value,
            w.weight,
            (SELECT COUNT(*) FROM gpu_counter_weight) AS total_weight_rows
          FROM counter AS c
          JOIN gpu_counter_track AS t ON c.track_id = t.id
          LEFT JOIN gpu_counter_weight AS w ON w.counter_id = c.id
          ORDER BY c.ts;
        ''',
        out=Csv('''
          "ts","value","weight","total_weight_rows"
          100,20.000000,100.000000,3
          200,0.000000,0.000000,3
          300,50.000000,"[NULL]",3
          400,40.000000,300.000000,3
          500,0.000000,"[NULL]",3
        '''))

  # Forwards-looking GPU counter weights attach directly to the current
  # timestamp's counter row, keeping explicit 0.0 weights and omitting unset
  # weights.
  def test_gpu_counter_weight_forwards_looking(self):
    return DiffTestBlueprint(
        trace=TextProto(r'''
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 100
            gpu_counter_event {
              counter_descriptor {
                specs {
                  counter_id: 1
                  name: "ALU Utilization"
                  value_type: VALUE_TYPE_PERCENT
                  value_direction: VALUE_DIRECTION_FORWARDS_LOOKING
                }
              }
              counters { counter_id: 1 double_value: 25.0 weight: 200.0 }
            }
          }
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 200
            gpu_counter_event {
              counters { counter_id: 1 double_value: 0.0 weight: 0.0 }
            }
          }
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 300
            gpu_counter_event {
              counters { counter_id: 1 double_value: 50.0 }
            }
          }
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 400
            gpu_counter_event {
              counters { counter_id: 1 double_value: 75.0 weight: 600.0 }
            }
          }
        '''),
        query='''
          INCLUDE PERFETTO MODULE std.gpu.counters;
          SELECT
            c.ts,
            c.value,
            w.weight
          FROM counter AS c
          JOIN gpu_counter_track AS t ON c.track_id = t.id
          LEFT JOIN gpu_counter_weight AS w ON w.counter_id = c.id
          ORDER BY c.ts;
        ''',
        out=Csv('''
          "ts","value","weight"
          100,25.000000,200.000000
          200,0.000000,0.000000
          300,50.000000,"[NULL]"
          400,75.000000,600.000000
        '''))

  # Negative, NaN, and +Inf weights are omitted from gpu_counter_weight while
  # keeping the counter sample values and incrementing
  # gpu_counters_invalid_weight once per invalid weight.
  def test_gpu_counter_weight_invalid(self):
    spec = (
        _varint_field(1, 1) + _bytes_field(2, b'Weighted Counter') +
        _varint_field(11, 2))
    descriptor = _bytes_field(1, spec)

    def _event_packet(timestamp: int,
                      value: float,
                      weight: float,
                      with_descriptor: bool = False) -> bytes:
      sample = (
          _varint_field(1, 1) + _fixed64_double_field(3, value) +
          _fixed64_double_field(4, weight))
      event = (_bytes_field(1, descriptor) if with_descriptor else b'') + (
          _bytes_field(2, sample))
      return (_varint_field(8, timestamp) + _varint_field(10, 1) +
              _bytes_field(52, event))

    trace_bytes = (
        _bytes_field(1, _event_packet(100, 10.0, -1.0, with_descriptor=True)) +
        _bytes_field(1, _event_packet(200, 20.0, float('nan'))) +
        _bytes_field(1, _event_packet(300, 30.0, float('inf'))) +
        _bytes_field(1, _event_packet(400, 40.0, 0.0)) +
        _bytes_field(1, _event_packet(500, 50.0, 5.0)))
    return DiffTestBlueprint(
        trace=Zip({'trace.pftrace': trace_bytes}),
        query='''
          INCLUDE PERFETTO MODULE std.gpu.counters;
          SELECT
            c.ts,
            c.value,
            w.weight,
            (
              SELECT value FROM stats
              WHERE name = 'gpu_counters_invalid_weight'
            ) AS invalid_weight_stat
          FROM counter AS c
          JOIN gpu_counter_track AS t ON c.track_id = t.id
          LEFT JOIN gpu_counter_weight AS w ON w.counter_id = c.id
          ORDER BY c.ts;
        ''',
        out=Csv('''
          "ts","value","weight","invalid_weight_stat"
          100,10.000000,"[NULL]",3
          200,20.000000,"[NULL]",3
          300,30.000000,"[NULL]",3
          400,40.000000,0.000000,3
          500,50.000000,5.000000,3
        '''))

  # Mode 2 (InternedGpuCounterDescriptor) with interleaved forwards-looking and
  # backwards-looking tracks of different periods emits weights for earlier
  # counter.id values out of insertion order, and supports weighted-average SQL
  # queries joining counter, gpu_counter_track, and gpu_counter_weight.
  def test_gpu_counter_weight_interned_interleaved_and_avg(self):
    return DiffTestBlueprint(
        trace=TextProto(r'''
          packet {
            trusted_packet_sequence_id: 1
            sequence_flags: 1
            timestamp: 100
            interned_data {
              gpu_counter_descriptors {
                iid: 1
                gpu_id: 0
                counter_descriptor {
                  specs {
                    counter_id: 1
                    name: "Slow Ratio"
                    value_type: VALUE_TYPE_RATIO
                  }
                  specs {
                    counter_id: 2
                    name: "Fast Percent"
                    value_type: VALUE_TYPE_PERCENT
                    value_direction: VALUE_DIRECTION_FORWARDS_LOOKING
                  }
                }
              }
            }
            gpu_counter_event {
              counter_descriptor_iid: 1
              counters { counter_id: 1 double_value: 99.0 weight: 999.0 }
              counters { counter_id: 2 double_value: 10.0 weight: 100.0 }
            }
          }
          packet {
            trusted_packet_sequence_id: 1
            sequence_flags: 2
            timestamp: 110
            gpu_counter_event {
              counter_descriptor_iid: 1
              counters { counter_id: 2 double_value: 30.0 weight: 300.0 }
            }
          }
          packet {
            trusted_packet_sequence_id: 1
            sequence_flags: 2
            timestamp: 120
            gpu_counter_event {
              counter_descriptor_iid: 1
              counters { counter_id: 2 double_value: 0.0 weight: 0.0 }
            }
          }
          packet {
            trusted_packet_sequence_id: 1
            sequence_flags: 2
            timestamp: 130
            gpu_counter_event {
              counter_descriptor_iid: 1
              counters { counter_id: 1 double_value: 20.0 weight: 100.0 }
              counters { counter_id: 2 double_value: 50.0 weight: 100.0 }
            }
          }
          packet {
            trusted_packet_sequence_id: 1
            sequence_flags: 2
            timestamp: 160
            gpu_counter_event {
              counter_descriptor_iid: 1
              counters { counter_id: 1 double_value: 60.0 weight: 300.0 }
            }
          }
        '''),
        query='''
          INCLUDE PERFETTO MODULE std.gpu.counters;
          SELECT
            t.name,
            COUNT(w.weight) AS weighted_samples,
            SUM(c.value * w.weight) / SUM(w.weight) AS weighted_avg
          FROM counter AS c
          JOIN gpu_counter_track AS t ON c.track_id = t.id
          JOIN gpu_counter_weight AS w ON w.counter_id = c.id
          GROUP BY t.id
          ORDER BY t.counter_id;
        ''',
        out=Csv('''
          "name","weighted_samples","weighted_avg"
          "Slow Ratio",2,50.000000
          "Fast Percent",4,30.000000
        '''))

  # One stage for each StandardStage value, and a last stage whose
  # specification does not set standard_stage. Both STANDARD_STAGE_UNSPECIFIED
  # and an unset field map to NULL.
  def test_gpu_render_stage_standard_stage(self):
    return DiffTestBlueprint(
        trace=Path('gpu_render_stage_standard_stage.textproto'),
        query='''
          SELECT ts, name, standard_stage
          FROM gpu_slice
          ORDER BY ts;
        ''',
        out=Csv('''
          "ts","name","standard_stage"
          100,"unspecified","[NULL]"
          200,"binning","STANDARD_STAGE_BINNING"
          300,"render","STANDARD_STAGE_RENDER"
          400,"compute","STANDARD_STAGE_COMPUTE"
          500,"ray_tracing","STANDARD_STAGE_RAY_TRACING"
          600,"acceleration_structure","STANDARD_STAGE_ACCELERATION_STRUCTURE"
          700,"neural","STANDARD_STAGE_NEURAL"
          800,"transfer","STANDARD_STAGE_TRANSFER"
          900,"clear","STANDARD_STAGE_CLEAR"
          1000,"resolve","STANDARD_STAGE_RESOLVE"
          1100,"blit","STANDARD_STAGE_BLIT"
          1200,"present","STANDARD_STAGE_PRESENT"
          1300,"driver_internal","STANDARD_STAGE_DRIVER_INTERNAL"
          1400,"other","STANDARD_STAGE_OTHER"
          1500,"custom","STANDARD_STAGE_CUSTOM"
          1600,"unset","[NULL]"
        '''))

  # A render pass wrapper with a binning and a render child, a compute stage
  # with a vendor child, a stage whose parent_event_id matches no stage in
  # the trace, a child and parent pair at the same timestamp where the packet
  # of the child comes first, and a self-parenting stage.
  def test_gpu_render_stage_parent(self):
    return DiffTestBlueprint(
        trace=Path('gpu_render_stage_parent.textproto'),
        query='''
          SELECT
            stage.ts,
            stage.dur,
            stage.name,
            stage.standard_stage,
            parent.name AS parent_name,
            parent.standard_stage AS parent_standard_stage,
            extract_arg(stage.arg_set_id, 'event_id') AS event_id_arg,
            extract_arg(stage.arg_set_id, 'parent_event_id')
              AS parent_event_id_arg
          FROM gpu_slice AS stage
          LEFT JOIN gpu_slice AS parent
            ON stage.parent_stage_id = parent.id
          ORDER BY stage.ts, stage.id;
        ''',
        out=Csv('''
          "ts","dur","name","standard_stage","parent_name","parent_standard_stage","event_id_arg","parent_event_id_arg"
          100,100,"render pass","STANDARD_STAGE_CUSTOM","[NULL]","[NULL]","[NULL]","[NULL]"
          100,40,"binning","STANDARD_STAGE_BINNING","render pass","STANDARD_STAGE_CUSTOM","[NULL]","[NULL]"
          140,60,"render","STANDARD_STAGE_RENDER","render pass","STANDARD_STAGE_CUSTOM","[NULL]","[NULL]"
          300,50,"compute","STANDARD_STAGE_COMPUTE","[NULL]","[NULL]","[NULL]","[NULL]"
          310,20,"vendor step","STANDARD_STAGE_CUSTOM","compute","STANDARD_STAGE_COMPUTE","[NULL]","[NULL]"
          400,10,"compute","STANDARD_STAGE_COMPUTE","[NULL]","[NULL]","[NULL]","[NULL]"
          500,30,"binning","STANDARD_STAGE_BINNING","render pass","STANDARD_STAGE_CUSTOM","[NULL]","[NULL]"
          500,80,"render pass","STANDARD_STAGE_CUSTOM","[NULL]","[NULL]","[NULL]","[NULL]"
          600,15,"compute","STANDARD_STAGE_COMPUTE","[NULL]","[NULL]","[NULL]","[NULL]"
        '''))

  # Two submissions repeat the same render pass instance id and the same
  # command instance ids. The submission id tells them apart and joins each
  # stage to its vkQueueSubmit slice. The last stage sets
  # render_pass_instance_id to 0, which parsers treat as unset (NULL).
  def test_gpu_render_stage_instance_ids(self):
    return DiffTestBlueprint(
        trace=Path('gpu_render_stage_instance_ids.textproto'),
        query='''
          SELECT
            submit.ts AS submit_ts,
            stage.submission_id,
            stage.ts,
            stage.name,
            stage.render_pass_instance_id,
            extract_arg(stage.arg_set_id, 'correlation_id') AS correlation_id,
            command.key AS command_key,
            command.int_value AS command_instance_id
          FROM gpu_slice AS stage
          JOIN gpu_slice AS submit
            ON submit.name = 'vkQueueSubmit'
            AND submit.submission_id = stage.submission_id
          LEFT JOIN args AS command
            ON command.arg_set_id = stage.arg_set_id
            AND command.flat_key = 'command_instance_ids'
          WHERE stage.name != 'vkQueueSubmit'
          ORDER BY stage.ts, command.key;
        ''',
        out=Csv('''
          "submit_ts","submission_id","ts","name","render_pass_instance_id","correlation_id","command_key","command_instance_id"
          1000,1,1100,"binning",1,"rp:#1","[NULL]","[NULL]"
          1000,1,1200,"render",1,"rp:#1","[NULL]","[NULL]"
          1000,1,1300,"compute","[NULL]","[NULL]","command_instance_ids[0]",1
          1000,1,1400,"transfer","[NULL]","[NULL]","command_instance_ids[0]",2
          1000,1,1400,"transfer","[NULL]","[NULL]","command_instance_ids[1]",3
          2000,2,2100,"binning",1,"rp:#1","[NULL]","[NULL]"
          2000,2,2200,"render",1,"rp:#1","[NULL]","[NULL]"
          2000,2,2300,"compute","[NULL]","[NULL]","command_instance_ids[0]",1
          2000,2,2400,"transfer","[NULL]","[NULL]","command_instance_ids[0]",2
          2000,2,2400,"transfer","[NULL]","[NULL]","command_instance_ids[1]",3
          2000,2,2500,"binning","[NULL]","[NULL]","[NULL]","[NULL]"
        '''))

  # Unknown wire enum values on GpuCounterSpec.{value_type, standard_counter}
  # and InternedGpuRenderStageSpecification.standard_stage map to NULL.
  def test_gpu_unknown_wire_enums(self):
    unknown_counter_spec = (
        _varint_field(1, 1) + _bytes_field(2, b'Unknown Counter Enums') +
        _varint_field(13, 999) + _varint_field(14, 999))
    known_counter_spec = (
        _varint_field(1, 2) + _bytes_field(2, b'Known Counter Enums') +
        _varint_field(13, 1) + _varint_field(14, 1))
    counter_descriptor = (
        _bytes_field(1, unknown_counter_spec) +
        _bytes_field(1, known_counter_spec))
    counter_packet = (
        _varint_field(8, 0) + _varint_field(10, 1) +
        _bytes_field(52, _bytes_field(1, counter_descriptor)))

    queue_spec = _varint_field(1, 1) + _bytes_field(2, b'queue')
    unknown_stage_spec = (
        _varint_field(1, 2) + _bytes_field(2, b'unknown_stage') +
        _varint_field(6, 999))
    known_stage_spec = (
        _varint_field(1, 3) + _bytes_field(2, b'known_stage') +
        _varint_field(6, 2))
    interned_data = (
        _bytes_field(24, queue_spec) + _bytes_field(24, unknown_stage_spec) +
        _bytes_field(24, known_stage_spec))
    interned_packet = (
        _varint_field(8, 0) + _varint_field(10, 1) +
        _bytes_field(12, interned_data) + _varint_field(13, 1))

    unknown_stage_event = (
        _varint_field(1, 1) + _varint_field(2, 10) + _varint_field(13, 1) +
        _varint_field(14, 2))
    unknown_stage_packet = (
        _varint_field(8, 100) + _varint_field(10, 1) + _varint_field(13, 2) +
        _bytes_field(53, unknown_stage_event))

    known_stage_event = (
        _varint_field(1, 2) + _varint_field(2, 10) + _varint_field(13, 1) +
        _varint_field(14, 3))
    known_stage_packet = (
        _varint_field(8, 200) + _varint_field(10, 1) + _varint_field(13, 2) +
        _bytes_field(53, known_stage_event))

    trace_bytes = (
        _bytes_field(1, counter_packet) + _bytes_field(1, interned_packet) +
        _bytes_field(1, unknown_stage_packet) +
        _bytes_field(1, known_stage_packet))
    return DiffTestBlueprint(
        trace=Zip({'trace.pftrace': trace_bytes}),
        query='''
          SELECT
            'counter_track' AS kind,
            name,
            value_type,
            standard_counter,
            NULL AS standard_stage
          FROM gpu_counter_track
          UNION ALL
          SELECT
            'render_stage' AS kind,
            name,
            NULL AS value_type,
            NULL AS standard_counter,
            standard_stage
          FROM gpu_slice
          ORDER BY kind, name;
        ''',
        out=Csv('''
          "kind","name","value_type","standard_counter","standard_stage"
          "counter_track","Known Counter Enums","VALUE_TYPE_INCREMENTAL_SUM","STANDARD_COUNTER_ACTIVE_CYCLES","[NULL]"
          "counter_track","Unknown Counter Enums","[NULL]","[NULL]","[NULL]"
          "render_stage","known_stage","[NULL]","[NULL]","STANDARD_STAGE_RENDER"
          "render_stage","unknown_stage","[NULL]","[NULL]","[NULL]"
        '''))

  # Multi-machine trace with host (machine_id 0) and remote (machine_id 1001)
  # GpuRenderStageEvent slices using parent_event_id. Both machines reuse
  # event_id 1 and sequence_id 1, and remote emits child before parent at the
  # same timestamp. Remote readers must run OnEventsFullyExtracted() to flush
  # deferred args and resolve parent_stage_id within their own machine.
  def test_gpu_render_stage_parent_multi_machine(self):
    return DiffTestBlueprint(
        trace=TextProto(r'''
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 0
            interned_data {
              gpu_specifications {
                iid: 1
                name: "host_queue"
              }
              gpu_specifications {
                iid: 2
                name: "render pass"
                standard_stage: STANDARD_STAGE_CUSTOM
              }
              gpu_specifications {
                iid: 3
                name: "render"
                standard_stage: STANDARD_STAGE_RENDER
              }
            }
            sequence_flags: 1
          }
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 100
            gpu_render_stage_event {
              event_id: 1
              duration: 100
              hw_queue_iid: 1
              stage_iid: 2
              submission_id: 10
            }
            sequence_flags: 2
          }
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 120
            gpu_render_stage_event {
              event_id: 2
              duration: 40
              hw_queue_iid: 1
              stage_iid: 3
              submission_id: 10
              parent_event_id: 1
            }
            sequence_flags: 2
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
            trusted_packet_sequence_id: 1
            timestamp: 0
            interned_data {
              gpu_specifications {
                iid: 1
                name: "remote_queue"
              }
              gpu_specifications {
                iid: 2
                name: "remote pass"
                standard_stage: STANDARD_STAGE_CUSTOM
              }
              gpu_specifications {
                iid: 3
                name: "binning"
                standard_stage: STANDARD_STAGE_BINNING
              }
            }
            sequence_flags: 1
          }
          packet {
            machine_id: 1001
            trusted_packet_sequence_id: 1
            timestamp: 200
            gpu_render_stage_event {
              event_id: 2
              duration: 30
              hw_queue_iid: 1
              stage_iid: 3
              submission_id: 20
              parent_event_id: 1
            }
            sequence_flags: 2
          }
          packet {
            machine_id: 1001
            trusted_packet_sequence_id: 1
            timestamp: 200
            gpu_render_stage_event {
              event_id: 1
              duration: 80
              hw_queue_iid: 1
              stage_iid: 2
              submission_id: 20
            }
            sequence_flags: 2
          }
        '''),
        query='''
          SELECT
            m.raw_id AS raw_machine_id,
            stage.ts,
            stage.name,
            stage.standard_stage,
            stage.submission_id,
            parent.name AS parent_name,
            parent_m.raw_id AS parent_raw_machine_id
          FROM gpu_slice AS stage
          JOIN gpu_track AS gt ON stage.track_id = gt.id
          JOIN machine AS m ON gt.machine_id = m.id
          LEFT JOIN gpu_slice AS parent ON stage.parent_stage_id = parent.id
          LEFT JOIN gpu_track AS parent_gt ON parent.track_id = parent_gt.id
          LEFT JOIN machine AS parent_m ON parent_gt.machine_id = parent_m.id
          ORDER BY m.raw_id, stage.ts, stage.name;
        ''',
        out=Csv('''
          "raw_machine_id","ts","name","standard_stage","submission_id","parent_name","parent_raw_machine_id"
          0,100,"render pass","STANDARD_STAGE_CUSTOM",10,"[NULL]","[NULL]"
          0,120,"render","STANDARD_STAGE_RENDER",10,"render pass",0
          1001,200,"binning","STANDARD_STAGE_BINNING",20,"remote pass",1001
          1001,200,"remote pass","STANDARD_STAGE_CUSTOM",20,"[NULL]","[NULL]"
        '''))

  def test_gpu_render_stage_hw_queue_id_multi_sequence(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
          packet {
            trusted_packet_sequence_id: 1
            sequence_flags: 1
            interned_data {
              gpu_specifications { iid: 5 hw_queue_id: 0 }
              gpu_specifications { iid: 10 name: "k0" category: COMPUTE }
            }
          }
          packet {
            trusted_packet_sequence_id: 2
            sequence_flags: 1
            interned_data {
              gpu_specifications {
                iid: 9
                hw_queue_id: 0
                name: "Compute 0"
                description: "Primary compute"
              }
              gpu_specifications { iid: 20 name: "k1" category: COMPUTE }
            }
          }
          packet {
            trusted_packet_sequence_id: 1
            sequence_flags: 2
            timestamp: 10
            gpu_render_stage_event {
              event_id: 1
              duration: 20
              hw_queue_iid: 5
              stage_iid: 10
            }
          }
          packet {
            trusted_packet_sequence_id: 2
            sequence_flags: 2
            timestamp: 15
            gpu_render_stage_event {
              event_id: 2
              duration: 20
              hw_queue_iid: 9
              stage_iid: 20
            }
          }
          packet {
            trusted_packet_sequence_id: 2
            sequence_flags: 2
            timestamp: 40
            gpu_render_stage_event {
              event_id: 3
              duration: 10
              hw_queue_iid: 9
              stage_iid: 20
            }
          }
        """),
        query="""
          SELECT
            s.ts,
            s.name AS slice_name,
            s.hw_queue_id,
            g.name AS track_name,
            g.description AS track_desc,
            extract_arg(t.dimension_arg_set_id, 'gpu') AS gpu,
            extract_arg(t.dimension_arg_set_id, 'gpu_hw_queue') AS gpu_hw_queue,
            extract_arg(t.dimension_arg_set_id, 'track_compressor_idx') AS lane,
            (
              SELECT COUNT(DISTINCT t2.track_group_id)
              FROM gpu_slice s2
              JOIN track t2 ON t2.id = s2.track_id
            ) AS group_count
          FROM gpu_slice s
          JOIN gpu_track g ON g.id = s.track_id
          JOIN track t ON t.id = s.track_id
          ORDER BY s.ts;
        """,
        out=Csv("""
          "ts","slice_name","hw_queue_id","track_name","track_desc","gpu","gpu_hw_queue","lane","group_count"
          10,"k0",0,"Compute 0","Primary compute",0,0,0,1
          15,"k1",0,"Compute 0","Primary compute",0,0,1,1
          40,"k1",0,"Compute 0","Primary compute",0,0,0,1
        """))

  def test_gpu_render_stage_hw_queue_id_isolation(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
          packet {
            trusted_packet_sequence_id: 1
            sequence_flags: 1
            interned_data {
              gpu_specifications { iid: 1 name: "Legacy 1" }
              gpu_specifications { iid: 2 hw_queue_id: 1 name: "Explicit 1" }
              gpu_specifications {
                iid: 3
                hw_queue_id: 4294967297
                name: "High A"
              }
              gpu_specifications {
                iid: 4
                hw_queue_id: 8589934593
                name: "High B"
              }
              gpu_specifications { iid: 10 name: "stage" category: COMPUTE }
            }
          }
          packet {
            trusted_packet_sequence_id: 1
            sequence_flags: 2
            timestamp: 10
            gpu_render_stage_event {
              event_id: 1 duration: 10 gpu_id: 0 hw_queue_iid: 1 stage_iid: 10
            }
          }
          packet {
            trusted_packet_sequence_id: 1
            sequence_flags: 2
            timestamp: 20
            gpu_render_stage_event {
              event_id: 2 duration: 10 gpu_id: 0 hw_queue_iid: 2 stage_iid: 10
            }
          }
          packet {
            trusted_packet_sequence_id: 1
            sequence_flags: 2
            timestamp: 30
            gpu_render_stage_event {
              event_id: 3 duration: 10 gpu_id: 1 hw_queue_iid: 2 stage_iid: 10
            }
          }
          packet {
            trusted_packet_sequence_id: 1
            sequence_flags: 2
            timestamp: 40
            gpu_render_stage_event {
              event_id: 4 duration: 10 gpu_id: 0 hw_queue_iid: 3 stage_iid: 10
            }
          }
          packet {
            trusted_packet_sequence_id: 1
            sequence_flags: 2
            timestamp: 50
            gpu_render_stage_event {
              event_id: 5 duration: 10 gpu_id: 0 hw_queue_iid: 4 stage_iid: 10
            }
          }
        """),
        query="""
          SELECT
            s.ts,
            g.name AS track_name,
            s.hw_queue_id,
            extract_arg(t.dimension_arg_set_id, 'gpu') AS gpu,
            extract_arg(t.dimension_arg_set_id, 'gpu_hw_queue') AS gpu_hw_queue,
            (SELECT COUNT(DISTINCT track_id) FROM gpu_slice) AS distinct_tracks
          FROM gpu_slice s
          JOIN gpu_track g ON g.id = s.track_id
          JOIN track t ON t.id = s.track_id
          ORDER BY s.ts;
        """,
        out=Csv("""
          "ts","track_name","hw_queue_id","gpu","gpu_hw_queue","distinct_tracks"
          10,"Legacy 1",1,0,"[NULL]",5
          20,"Explicit 1",1,0,1,5
          30,"Explicit 1",1,1,1,5
          40,"High A",4294967297,0,4294967297,5
          50,"High B",8589934593,0,8589934593,5
        """))

  def test_gpu_graph_basic_and_replays(self):
    return DiffTestBlueprint(
        trace=TextProto(r'''
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 0
            sequence_flags: 1
            interned_data {
              gpu_specifications { iid: 1 name: "Compute Queue" category: COMPUTE }
              gpu_specifications { iid: 2 name: "Kernel" category: COMPUTE }
              debug_annotation_string_values { iid: 1 str: "matmul_layer" }
              [perfetto.protos.GpuInternedData.compute_arg_names] {
                iid: 1
                name: "op_name"
              }
              [perfetto.protos.GpuInternedData.gpu_graphs] {
                iid: 1
                name: "train_step"
                args { name: "exec_graph_id" uint_value: 42 }
              }
              [perfetto.protos.GpuInternedData.gpu_graphs] {
                iid: 2
                name: "child_sub"
              }
              [perfetto.protos.GpuInternedData.gpu_graph_nodes] {
                iid: 1
                graph_iid: 1
                name: "kernel_a"
                args { name_iid: 1 string_value_iid: 1 }
              }
              [perfetto.protos.GpuInternedData.gpu_graph_nodes] {
                iid: 2
                graph_iid: 1
                name: "event_record"
                dependency_edges { node_iid: 1 }
                args { name: "event_ptr" uint_value: 4096 }
              }
              [perfetto.protos.GpuInternedData.gpu_graph_nodes] {
                iid: 3
                graph_iid: 1
                name: "kernel_b"
                dependency_edges { node_iid: 2 }
                dependency_edges {
                  node_iid: 1
                  args { name: "dependency_type" string_value: "programmatic" }
                }
              }
              [perfetto.protos.GpuInternedData.gpu_graph_nodes] {
                iid: 4
                graph_iid: 1
                name: "tail_host_cb"
                dependency_edges { node_iid: 3 }
              }
              [perfetto.protos.GpuInternedData.gpu_graph_nodes] {
                iid: 5
                graph_iid: 1
                name: "invoke_child"
                subgraph_iid: 2
                dependency_edges { node_iid: 1 }
              }
            }
          }
          # Replay 1 (submission_id = 100)
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 100
            sequence_flags: 2
            gpu_render_stage_event {
              event_id: 1
              duration: 50
              hw_queue_iid: 1
              stage_iid: 2
              submission_id: 100
              name: "KernelA"
              graph_node_iid: 1
            }
          }
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 160
            sequence_flags: 2
            gpu_render_stage_event {
              event_id: 2
              duration: 40
              hw_queue_iid: 1
              stage_iid: 2
              submission_id: 100
              name: "KernelB"
              graph_node_iid: 3
            }
          }
          # Replay 2 (submission_id = 200)
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 300
            sequence_flags: 2
            gpu_render_stage_event {
              event_id: 3
              duration: 45
              hw_queue_iid: 1
              stage_iid: 2
              submission_id: 200
              name: "KernelA"
              graph_node_iid: 1
            }
          }
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 350
            sequence_flags: 2
            gpu_render_stage_event {
              event_id: 4
              duration: 35
              hw_queue_iid: 1
              stage_iid: 2
              submission_id: 200
              name: "KernelB"
              graph_node_iid: 3
            }
          }
        '''),
        query='''
          INCLUDE PERFETTO MODULE std.gpu.graph;

          SELECT
            'graph' AS kind,
            g.name AS a,
            CAST(extract_arg(g.arg_set_id, 'exec_graph_id') AS TEXT) AS b,
            NULL AS c
          FROM gpu_graph g
          UNION ALL
          SELECT
            'node' AS kind,
            n.name AS a,
            sg.name AS b,
            COALESCE(
              extract_arg(n.arg_set_id, 'op_name'),
              CAST(extract_arg(n.arg_set_id, 'event_ptr') AS TEXT)
            ) AS c
          FROM gpu_graph_node n
          LEFT JOIN gpu_graph sg ON sg.id = n.subgraph_id
          UNION ALL
          SELECT
            'edge' AS kind,
            src.name AS a,
            dst.name AS b,
            extract_arg(e.arg_set_id, 'dependency_type') AS c
          FROM gpu_graph_edge e
          JOIN gpu_graph_node src ON src.id = e.source_node_id
          JOIN gpu_graph_node dst ON dst.id = e.dest_node_id
          UNION ALL
          SELECT
            'slice' AS kind,
            s.name AS a,
            n.name AS b,
            CAST(s.submission_id AS TEXT) AS c
          FROM gpu_slice s
          JOIN gpu_graph_node n ON n.id = s.graph_node_id
          UNION ALL
          SELECT
            'flow_count' AS kind,
            CAST(COUNT(*) AS TEXT) AS a,
            NULL AS b,
            NULL AS c
          FROM flow
          ORDER BY kind, a, b, c;
        ''',
        out=Csv('''
          "kind","a","b","c"
          "edge","event_record","kernel_b","[NULL]"
          "edge","kernel_a","event_record","[NULL]"
          "edge","kernel_a","invoke_child","[NULL]"
          "edge","kernel_a","kernel_b","programmatic"
          "edge","kernel_b","tail_host_cb","[NULL]"
          "flow_count","0","[NULL]","[NULL]"
          "graph","child_sub","[NULL]","[NULL]"
          "graph","train_step","42","[NULL]"
          "node","event_record","[NULL]","4096"
          "node","invoke_child","child_sub","[NULL]"
          "node","kernel_a","[NULL]","matmul_layer"
          "node","kernel_b","[NULL]","[NULL]"
          "node","tail_host_cb","[NULL]","[NULL]"
          "slice","KernelA","kernel_a","100"
          "slice","KernelA","kernel_a","200"
          "slice","KernelB","kernel_b","100"
          "slice","KernelB","kernel_b","200"
        '''))

  def test_gpu_graph_search_integration(self):
    return DiffTestBlueprint(
        trace=TextProto(r'''
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 0
            sequence_flags: 1
            interned_data {
              gpu_specifications { iid: 1 name: "Q" category: COMPUTE }
              gpu_specifications { iid: 2 name: "K" category: COMPUTE }
              [perfetto.protos.GpuInternedData.gpu_graphs] { iid: 1 name: "g" }
              [perfetto.protos.GpuInternedData.gpu_graph_nodes] {
                iid: 1 graph_iid: 1 name: "A"
              }
              [perfetto.protos.GpuInternedData.gpu_graph_nodes] {
                iid: 2 graph_iid: 1 name: "B"
                dependency_edges { node_iid: 1 }
              }
              [perfetto.protos.GpuInternedData.gpu_graph_nodes] {
                iid: 3 graph_iid: 1 name: "C"
                dependency_edges { node_iid: 2 }
              }
            }
          }
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 100
            sequence_flags: 2
            gpu_render_stage_event {
              event_id: 1 duration: 10 hw_queue_iid: 1 stage_iid: 2
              graph_node_iid: 3
            }
          }
        '''),
        query='''
          INCLUDE PERFETTO MODULE std.gpu.graph;
          INCLUDE PERFETTO MODULE graphs.search;

          SELECT n.name
          FROM graph_reachable_dfs!(
            gpu_graph_edge,
            (SELECT id AS node_id FROM gpu_graph_node WHERE name = 'A')
          ) r
          JOIN gpu_graph_node n ON n.id = r.node_id
          ORDER BY n.name;
        ''',
        out=Csv('''
          "name"
          "A"
          "B"
          "C"
        '''))

  def test_gpu_graph_sequence_isolation_and_reset(self):
    return DiffTestBlueprint(
        trace=TextProto(r'''
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 0
            sequence_flags: 1
            interned_data {
              gpu_specifications { iid: 1 name: "Q1" category: COMPUTE }
              gpu_specifications { iid: 2 name: "K" category: COMPUTE }
              [perfetto.protos.GpuInternedData.gpu_graphs] { iid: 1 name: "seq1_v1" }
              [perfetto.protos.GpuInternedData.gpu_graph_nodes] {
                iid: 1 graph_iid: 1 name: "n_seq1_v1"
              }
            }
          }
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 100
            sequence_flags: 2
            gpu_render_stage_event {
              event_id: 1 duration: 10 hw_queue_iid: 1 stage_iid: 2
              name: "s1_v1"
              graph_node_iid: 1
            }
          }
          # Sequence 2 reuses iid 1 independently.
          packet {
            trusted_packet_sequence_id: 2
            timestamp: 150
            sequence_flags: 1
            interned_data {
              gpu_specifications { iid: 1 name: "Q2" category: COMPUTE }
              gpu_specifications { iid: 2 name: "K" category: COMPUTE }
              [perfetto.protos.GpuInternedData.gpu_graphs] { iid: 1 name: "seq2" }
              [perfetto.protos.GpuInternedData.gpu_graph_nodes] {
                iid: 1 graph_iid: 1 name: "n_seq2"
              }
            }
          }
          packet {
            trusted_packet_sequence_id: 2
            timestamp: 200
            sequence_flags: 2
            gpu_render_stage_event {
              event_id: 2 duration: 10 hw_queue_iid: 1 stage_iid: 2
              name: "s2"
              graph_node_iid: 1
            }
          }
          # Sequence 1 clears incremental state and reuses iid 1.
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 250
            sequence_flags: 1
            interned_data {
              gpu_specifications { iid: 1 name: "Q1" category: COMPUTE }
              gpu_specifications { iid: 2 name: "K" category: COMPUTE }
              [perfetto.protos.GpuInternedData.gpu_graphs] { iid: 1 name: "seq1_v2" }
              [perfetto.protos.GpuInternedData.gpu_graph_nodes] {
                iid: 1 graph_iid: 1 name: "n_seq1_v2"
              }
            }
          }
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 300
            sequence_flags: 2
            gpu_render_stage_event {
              event_id: 3 duration: 10 hw_queue_iid: 1 stage_iid: 2
              name: "s1_v2"
              graph_node_iid: 1
            }
          }
        '''),
        query='''
          INCLUDE PERFETTO MODULE std.gpu.graph;

          SELECT
            s.name AS slice_name,
            g.name AS graph_name,
            n.name AS node_name,
            (SELECT COUNT(*) FROM gpu_graph) AS distinct_graphs,
            (SELECT COUNT(*) FROM gpu_graph_node) AS distinct_nodes
          FROM gpu_slice s
          JOIN gpu_graph_node n ON n.id = s.graph_node_id
          JOIN gpu_graph g ON g.id = n.graph_id
          ORDER BY s.ts;
        ''',
        out=Csv('''
          "slice_name","graph_name","node_name","distinct_graphs","distinct_nodes"
          "s1_v1","seq1_v1","n_seq1_v1",3,3
          "s2","seq2","n_seq2",3,3
          "s1_v2","seq1_v2","n_seq1_v2",3,3
        '''))

  def test_gpu_graph_cycle_and_missing_refs(self):
    return DiffTestBlueprint(
        trace=TextProto(r'''
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 0
            sequence_flags: 1
            interned_data {
              gpu_specifications { iid: 1 name: "Q" category: COMPUTE }
              gpu_specifications { iid: 2 name: "K" category: COMPUTE }
              [perfetto.protos.GpuInternedData.gpu_graphs] { iid: 1 name: "cyclic" }
              [perfetto.protos.GpuInternedData.gpu_graph_nodes] {
                iid: 1 graph_iid: 1 name: "A"
                dependency_edges { node_iid: 2 }
                dependency_edges { node_iid: 1 }
                dependency_edges { node_iid: 999 }
                dependency_edges {
                  args { name: "orphan" int_value: 1 }
                }
              }
              [perfetto.protos.GpuInternedData.gpu_graph_nodes] {
                iid: 2 graph_iid: 1 name: "B"
                dependency_edges { node_iid: 1 }
              }
              [perfetto.protos.GpuInternedData.gpu_graph_nodes] {
                iid: 3 graph_iid: 777 subgraph_iid: 666 name: "missing_graphs"
              }
            }
          }
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 100
            sequence_flags: 2
            gpu_render_stage_event {
              event_id: 1 duration: 10 hw_queue_iid: 1 stage_iid: 2
              name: "valid"
              graph_node_iid: 1
            }
          }
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 200
            sequence_flags: 2
            gpu_render_stage_event {
              event_id: 2 duration: 10 hw_queue_iid: 1 stage_iid: 2
              name: "missing"
              graph_node_iid: 888
            }
          }
        '''),
        query='''
          INCLUDE PERFETTO MODULE std.gpu.graph;

          SELECT
            'edge' AS kind,
            src.name AS a,
            dst.name AS b
          FROM gpu_graph_edge e
          JOIN gpu_graph_node src ON src.id = e.source_node_id
          JOIN gpu_graph_node dst ON dst.id = e.dest_node_id
          UNION ALL
          SELECT
            'node' AS kind,
            n.name AS a,
            COALESCE(g.name, 'NULL') || ':' || COALESCE(sg.name, 'NULL') AS b
          FROM gpu_graph_node n
          LEFT JOIN gpu_graph g ON g.id = n.graph_id
          LEFT JOIN gpu_graph sg ON sg.id = n.subgraph_id
          UNION ALL
          SELECT
            'slice' AS kind,
            s.name AS a,
            COALESCE(n.name, 'NULL') AS b
          FROM gpu_slice s
          LEFT JOIN gpu_graph_node n ON n.id = s.graph_node_id
          ORDER BY kind, a, b;
        ''',
        out=Csv('''
          "kind","a","b"
          "edge","A","A"
          "edge","A","B"
          "edge","B","A"
          "node","A","cyclic:NULL"
          "node","B","cyclic:NULL"
          "node","missing_graphs","NULL:NULL"
          "slice","missing","NULL"
          "slice","valid","A"
        '''))

  def test_gpu_graph_without_render_stage_event(self):
    return DiffTestBlueprint(
        trace=TextProto(r'''
          # Interval 1: interned graph + nodes with no GpuRenderStageEvent,
          # flushed when SEQ_INCREMENTAL_STATE_CLEARED arrives.
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 0
            sequence_flags: 1
            interned_data {
              [perfetto.protos.GpuInternedData.gpu_graphs] {
                iid: 1 name: "unexecuted_cleared"
              }
              [perfetto.protos.GpuInternedData.gpu_graph_nodes] {
                iid: 1 graph_iid: 1 name: "u1_a"
              }
              [perfetto.protos.GpuInternedData.gpu_graph_nodes] {
                iid: 2 graph_iid: 1 name: "u1_b"
                dependency_edges { node_iid: 1 }
              }
            }
          }
          # Interval 2: clears sequence 1 and defines a new graph with no
          # GpuRenderStageEvent, flushed at OnEventsFullyExtracted.
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 100
            sequence_flags: 1
            interned_data {
              [perfetto.protos.GpuInternedData.gpu_graphs] {
                iid: 1 name: "unexecuted_eof"
              }
              [perfetto.protos.GpuInternedData.gpu_graph_nodes] {
                iid: 1 graph_iid: 1 name: "u2_a"
              }
            }
          }
        '''),
        query='''
          INCLUDE PERFETTO MODULE std.gpu.graph;

          SELECT
            'node' AS kind,
            g.name AS a,
            n.name AS b
          FROM gpu_graph_node n
          JOIN gpu_graph g ON g.id = n.graph_id
          UNION ALL
          SELECT
            'edge' AS kind,
            src.name AS a,
            dst.name AS b
          FROM gpu_graph_edge e
          JOIN gpu_graph_node src ON src.id = e.source_node_id
          JOIN gpu_graph_node dst ON dst.id = e.dest_node_id
          ORDER BY kind, a, b;
        ''',
        out=Csv('''
          "kind","a","b"
          "edge","u1_a","u1_b"
          "node","unexecuted_cleared","u1_a"
          "node","unexecuted_cleared","u1_b"
          "node","unexecuted_eof","u2_a"
        '''))

  def test_gpu_graph_packet_loss_dedup(self):
    return DiffTestBlueprint(
        trace=TextProto(r'''
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 0
            sequence_flags: 1
            interned_data {
              gpu_specifications { iid: 1 name: "Compute Queue" category: COMPUTE }
              gpu_specifications { iid: 2 name: "Kernel" category: COMPUTE }
              [perfetto.protos.GpuInternedData.gpu_graphs] {
                iid: 1 name: "post_loss_graph"
              }
              [perfetto.protos.GpuInternedData.gpu_graph_nodes] {
                iid: 1 graph_iid: 1 name: "n1"
              }
              [perfetto.protos.GpuInternedData.gpu_graph_nodes] {
                iid: 2 graph_iid: 1 name: "n2"
                dependency_edges { node_iid: 1 }
              }
            }
          }
          # Post-loss event without SEQ_NEEDS_INCREMENTAL_STATE must share the
          # same GpuGraphSequenceState as the pre-loss generation so flushing
          # at EOF does not duplicate graph/node/edge rows.
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 100
            previous_packet_dropped: 1
            gpu_render_stage_event {
              event_id: 1
              duration: 20
              hw_queue_iid: 1
              stage_iid: 2
              name: "after_loss"
              graph_node_iid: 2
            }
          }
        '''),
        query='''
          INCLUDE PERFETTO MODULE std.gpu.graph;

          SELECT
            (SELECT count(*) FROM gpu_graph) AS graphs,
            (SELECT count(*) FROM gpu_graph_node) AS nodes,
            (SELECT count(*) FROM gpu_graph_edge) AS edges,
            n.name AS slice_node
          FROM gpu_slice s
          JOIN gpu_graph_node n ON n.id = s.graph_node_id;
        ''',
        out=Csv('''
          "graphs","nodes","edges","slice_node"
          1,2,1,"n2"
        '''))

  def test_gpu_render_stage_logical_queue_id(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
          packet {
            trusted_packet_sequence_id: 1
            sequence_flags: 1
            interned_data {
              graphics_contexts { iid: 1 pid: 42 api: CUDA }
              gpu_specifications { iid: 1 hw_queue_id: 0 name: "Channel #0" }
              gpu_specifications { iid: 2 name: "gemm" category: COMPUTE }
            }
          }
          packet {
            trusted_packet_sequence_id: 1
            sequence_flags: 2
            timestamp: 10
            gpu_render_stage_event {
              event_id: 1
              duration: 15
              gpu_id: 0
              hw_queue_iid: 1
              stage_iid: 2
              context: 1
              logical_queue_id: 4294967303
            }
          }
          packet {
            trusted_packet_sequence_id: 1
            timestamp: 30
            gpu_render_stage_event {
              event_id: 2
              duration: 10
              gpu_id: 0
              hw_queue_iid: 1
              stage_iid: 2
              context: 1
            }
          }
        """),
        query="""
          SELECT
            s.ts,
            s.name,
            p.pid,
            s.hw_queue_id,
            s.logical_queue_id,
            (SELECT count(*) FROM gpu_slice) AS gpu_slice_count
          FROM gpu_slice s
          LEFT JOIN process p USING (upid)
          ORDER BY s.ts;
        """,
        out=Csv("""
          "ts","name","pid","hw_queue_id","logical_queue_id","gpu_slice_count"
          10,"gemm",42,0,4294967303,2
          30,"gemm",42,0,"[NULL]",2
        """))
