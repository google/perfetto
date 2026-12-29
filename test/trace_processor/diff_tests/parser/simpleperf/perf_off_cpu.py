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
"""Writes a perf.data with samples like those of perf record --off-cpu.

The off-cpu event is a BPF output event whose samples carry their task,
period and callchain in the raw payload. Like the samples perf dumps
directly, the payload has the thread id before the process id.
"""

import struct
import sys

PERF_TYPE_SOFTWARE = 1
PERF_COUNT_SW_BPF_OUTPUT = 10

PERF_SAMPLE_TID = 1 << 1
PERF_SAMPLE_TIME = 1 << 2
PERF_SAMPLE_PERIOD = 1 << 8
PERF_SAMPLE_RAW = 1 << 10

ATTR_SAMPLE_ID_ALL = 1 << 18

PERF_RECORD_COMM = 3
PERF_RECORD_SAMPLE = 9

PERF_CONTEXT_USER = (1 << 64) - 512


def pack_record(rec_type, payload, misc=2):
  return struct.pack('<IHH', rec_type, misc, 8 + len(payload)) + payload


def pack_comm(pid, tid, name, time_ns):
  name_bytes = name.encode('utf-8') + b'\x00'
  name_bytes += b'\x00' * ((8 - len(name_bytes) % 8) % 8)
  payload = struct.pack('<II', pid, tid) + name_bytes
  return pack_record(PERF_RECORD_COMM,
                     payload + struct.pack('<IIQ', pid, tid, time_ns))


def pack_off_cpu_sample(time_ns, tid, pid, period, ips):
  raw = struct.pack('<IIQQ', tid, pid, period, len(ips) + 1)
  raw += struct.pack('<Q', PERF_CONTEXT_USER)
  raw += b''.join(struct.pack('<Q', ip) for ip in ips)
  raw += struct.pack('<Q', 0)  # cgroup id
  raw += b'\x00' * 4  # pads the u32 size + payload to a multiple of 8
  # The regular task and period fields are zero: perf only fills the raw
  # payload.
  payload = struct.pack('<IIQQ', 0, 0, time_ns, 0)
  payload += struct.pack('<I', len(raw)) + raw
  return pack_record(PERF_RECORD_SAMPLE, payload)


def main():
  sample_type = (
      PERF_SAMPLE_TID | PERF_SAMPLE_TIME | PERF_SAMPLE_PERIOD | PERF_SAMPLE_RAW)
  attr = bytearray(136)
  struct.pack_into('<IIQQQQQ', attr, 0, PERF_TYPE_SOFTWARE, 136,
                   PERF_COUNT_SW_BPF_OUTPUT, 1, sample_type, 0,
                   ATTR_SAMPLE_ID_ALL)

  records = b''.join([
      pack_comm(100, 100, 'main', 500),
      pack_comm(100, 101, 'worker', 500),
      pack_off_cpu_sample(10000, 101, 100, 4000, [0x1000, 0x2000]),
      pack_off_cpu_sample(20000, 100, 100, 7000, [0x3000]),
      pack_off_cpu_sample(30000, 101, 100, 6000, [0x1000, 0x2000]),
      # A thread of a process the trace knows nothing about.
      pack_off_cpu_sample(40000, 201, 200, 3000, [0x1000, 0x2000]),
  ])

  header_size = 104
  ids_blob = struct.pack('<Q', 1)
  ids_off = header_size
  attrs_off = ids_off + len(ids_blob)
  attrs_blob = bytes(attr) + struct.pack('<QQ', ids_off, len(ids_blob))
  data_off = attrs_off + len(attrs_blob)

  header = struct.pack('<8sQQQQQQQQQQQQ', b'PERFILE2', header_size, 152,
                       attrs_off, len(attrs_blob), data_off, len(records), 0,
                       0, 0, 0, 0, 0)

  sys.stdout.buffer.write(header + ids_blob + attrs_blob + records)


if __name__ == '__main__':
  main()
