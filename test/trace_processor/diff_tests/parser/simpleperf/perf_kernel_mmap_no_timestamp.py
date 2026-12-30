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
"""Writes a perf.data whose earliest sample is not its first one.

perf writes the buffer of each CPU in turn, so a sample later in the file
can be earlier in time than the first one. The synthesized kernel MMAP2 has
no timestamp and comes first in the file; it must still apply to the
earliest sample.
"""

import struct
import sys

PERF_TYPE_HARDWARE = 0
PERF_COUNT_HW_CPU_CYCLES = 0

PERF_SAMPLE_TID = 1 << 1
PERF_SAMPLE_TIME = 1 << 2
PERF_SAMPLE_CALLCHAIN = 1 << 5

ATTR_SAMPLE_ID_ALL = 1 << 18

PERF_RECORD_MMAP2 = 10
PERF_RECORD_SAMPLE = 9

PERF_RECORD_MISC_KERNEL = 1

PERF_CONTEXT_KERNEL = (1 << 64) - 128

KERNEL_START = 0xffffffff81000000


def pack_record(rec_type, payload, misc=PERF_RECORD_MISC_KERNEL):
  return struct.pack('<IHH', rec_type, misc, 8 + len(payload)) + payload


def pack_kernel_mmap2():
  name = b'[kernel.kallsyms]_text\x00'
  name += b'\x00' * ((8 - len(name) % 8) % 8)
  payload = struct.pack('<IIQQQIIQQII', 0xffffffff, 0, KERNEL_START, 0x1000000,
                        KERNEL_START, 0, 0, 0, 0, 5, 2)
  # The sample id of a synthesized record has no time.
  return pack_record(PERF_RECORD_MMAP2,
                     payload + name + struct.pack('<IIQ', 0, 0, 0))


def pack_sample(time_ns, pid, tid, ip):
  payload = struct.pack('<IIQQQQ', pid, tid, time_ns, 2, PERF_CONTEXT_KERNEL,
                        ip)
  return pack_record(PERF_RECORD_SAMPLE, payload)


def main():
  sample_type = PERF_SAMPLE_TID | PERF_SAMPLE_TIME | PERF_SAMPLE_CALLCHAIN
  attr = bytearray(136)
  struct.pack_into('<IIQQQQQ', attr, 0, PERF_TYPE_HARDWARE, 136,
                   PERF_COUNT_HW_CPU_CYCLES, 1000, sample_type, 0,
                   ATTR_SAMPLE_ID_ALL)

  records = b''.join([
      pack_kernel_mmap2(),
      # The buffer of CPU 0, then the one of CPU 1.
      pack_sample(2000, 100, 100, KERNEL_START + 0x2000),
      pack_sample(1000, 100, 101, KERNEL_START + 0x1000),
  ])

  header_size = 104
  ids_blob = struct.pack('<Q', 1)
  ids_off = header_size
  attrs_off = ids_off + len(ids_blob)
  attrs_blob = bytes(attr) + struct.pack('<QQ', ids_off, len(ids_blob))
  data_off = attrs_off + len(attrs_blob)

  header = struct.pack('<8sQQQQQQQQQQQQ', b'PERFILE2',
                       header_size, 152, attrs_off, len(attrs_blob), data_off,
                       len(records), 0, 0, 0, 0, 0, 0)

  sys.stdout.buffer.write(header + ids_blob + attrs_blob + records)


if __name__ == '__main__':
  main()
