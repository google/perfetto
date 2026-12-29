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
"""Writes a perf.data with PERF_RECORD_SWITCH_CPU_WIDE records.

Mimics `perf record -a --switch-events`: on cpu 0, tid 11 runs until it
is preempted by tid 12, which runs until it blocks, then the cpu idles.
A PERF_RECORD_FINISHED_ROUND bookkeeping record is included too.
"""

import struct
import sys

PERF_TYPE_SOFTWARE = 1
PERF_COUNT_SW_DUMMY = 9

PERF_SAMPLE_TID = 1 << 1
PERF_SAMPLE_TIME = 1 << 2
PERF_SAMPLE_CPU = 1 << 7

ATTR_SAMPLE_ID_ALL = 1 << 18
ATTR_CONTEXT_SWITCH = 1 << 26

PERF_RECORD_COMM = 3
PERF_RECORD_SWITCH_CPU_WIDE = 15
PERF_RECORD_FINISHED_ROUND = 68

MISC_SWITCH_OUT = 1 << 13
MISC_SWITCH_OUT_PREEMPT = 1 << 14


def pack_attr(sample_type, flags):
  buf = bytearray(136)
  struct.pack_into('<IIQQQQQ', buf, 0, PERF_TYPE_SOFTWARE, 136,
                   PERF_COUNT_SW_DUMMY, 0, sample_type, 0, flags)
  return bytes(buf)


def pack_record(rec_type, payload, misc=0):
  return struct.pack('<IHH', rec_type, misc, 8 + len(payload)) + payload


def sample_id(pid, tid, time_ns, cpu):
  return struct.pack('<IIQII', pid, tid, time_ns, cpu, 0)


def pack_comm(pid, tid, name, time_ns):
  name_bytes = name.encode('utf-8') + b'\x00'
  name_bytes += b'\x00' * ((8 - len(name_bytes) % 8) % 8)
  payload = struct.pack('<II', pid, tid) + name_bytes
  return pack_record(PERF_RECORD_COMM,
                     payload + sample_id(pid, tid, time_ns, 0))


def pack_switch(time_ns, cpu, tid, other_tid, out, preempt=False):
  misc = (MISC_SWITCH_OUT if out else 0) | (
      MISC_SWITCH_OUT_PREEMPT if preempt else 0)
  payload = struct.pack('<II', other_tid, other_tid)
  return pack_record(PERF_RECORD_SWITCH_CPU_WIDE,
                     payload + sample_id(tid, tid, time_ns, cpu), misc)


def main():
  sample_type = PERF_SAMPLE_TID | PERF_SAMPLE_TIME | PERF_SAMPLE_CPU
  attr = pack_attr(sample_type, ATTR_SAMPLE_ID_ALL | ATTR_CONTEXT_SWITCH)

  records = b''.join([
      pack_comm(11, 11, 'first', 500),
      pack_comm(12, 12, 'second', 500),
      pack_switch(1000, 0, 11, 0, out=False),
      pack_switch(2000, 0, 11, 12, out=True, preempt=True),
      pack_switch(2000, 0, 12, 11, out=False),
      pack_switch(3000, 0, 12, 0, out=True),
      pack_switch(3000, 0, 0, 12, out=False),
      pack_switch(4000, 0, 11, 0, out=False),
      pack_record(PERF_RECORD_FINISHED_ROUND, b''),
  ])

  header_size = 104
  ids_blob = struct.pack('<Q', 1)
  ids_off = header_size
  attrs_off = ids_off + len(ids_blob)
  attrs_blob = attr + struct.pack('<QQ', ids_off, len(ids_blob))
  data_off = attrs_off + len(attrs_blob)

  header = struct.pack('<8sQQQQQQQQQQQQ', b'PERFILE2',
                       header_size, 152, attrs_off, len(attrs_blob), data_off,
                       len(records), 0, 0, 0, 0, 0, 0)

  sys.stdout.buffer.write(header + ids_blob + attrs_blob + records)


if __name__ == '__main__':
  main()
