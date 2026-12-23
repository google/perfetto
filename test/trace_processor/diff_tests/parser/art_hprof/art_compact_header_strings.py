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

# Minimal ART 1.0.3 HPROF dump with 12-byte compact object headers
# (java.lang.String instance_size = 12). Covers:
#   - empty string at +8  -> folded, RoundUp(12 + 0, 8) = 16
#   - 2-byte ASCII at +12 -> folded, RoundUp(12 + 2, 8) = 16
#   - 5-byte ASCII at +12 -> folded, RoundUp(12 + 5, 8) = 24
#   - negative case: array at +16 on a 12-byte header dump -> NOT folded

import struct
import sys

HPROF_UTF8 = 0x01
HPROF_LOAD_CLASS = 0x02
HPROF_HEAP_DUMP = 0x0C

HPROF_ROOT_JNI_GLOBAL = 0x01
HPROF_CLASS_DUMP = 0x20
HPROF_INSTANCE_DUMP = 0x21
HPROF_PRIMITIVE_ARRAY_DUMP = 0x23

TYPE_OBJECT = 2
TYPE_BYTE = 8


def record(tag, body):
  return struct.pack('>BII', tag, 0, len(body)) + body


def utf8(str_id, text):
  return record(HPROF_UTF8, struct.pack('>I', str_id) + text.encode('utf-8'))


def load_class(serial, class_id, name_id):
  return record(HPROF_LOAD_CLASS,
                struct.pack('>IIII', serial, class_id, 0, name_id))


def class_dump(class_id, super_id, instance_size, fields=()):
  body = struct.pack('>BIIIIIIIIIHHH', HPROF_CLASS_DUMP, class_id, 0, super_id,
                     0, 0, 0, 0, 0, instance_size, 0, 0, len(fields))
  for name_id, ftype in fields:
    body += struct.pack('>IB', name_id, ftype)
  return body


def instance_dump(obj_id, class_id, data):
  return struct.pack('>BIIII', HPROF_INSTANCE_DUMP, obj_id, 0, class_id,
                     len(data)) + data


def byte_array_dump(arr_id, text):
  raw = text.encode('ascii')
  return struct.pack('>BIIIB', HPROF_PRIMITIVE_ARRAY_DUMP, arr_id, 0, len(raw),
                     TYPE_BYTE) + raw


out = bytearray()
out += b'JAVA PROFILE 1.0.3\x00' + struct.pack('>IQ', 4, 0)

out += utf8(1, 'java.lang.Object')
out += utf8(2, 'java.lang.String')
out += utf8(3, 'byte[]')
out += utf8(4, 'value')

CLS_OBJECT = 0x100
CLS_STRING = 0x200
CLS_BYTE_ARRAY = 0x300

out += load_class(1, CLS_OBJECT, 1)
out += load_class(2, CLS_STRING, 2)
out += load_class(3, CLS_BYTE_ARRAY, 3)

heap = bytearray()
heap += class_dump(CLS_OBJECT, 0, 4)
heap += class_dump(CLS_STRING, CLS_OBJECT, 12, [(4, TYPE_OBJECT)])
heap += class_dump(CLS_BYTE_ARRAY, CLS_OBJECT, 8)

cases = [
    (0x1000, 0x1008, ''),  # empty: +8 -> folded, 16 B
    (0x2000, 0x200C, 'hi'),  # non-empty: +12 -> folded, 16 B
    (0x3000, 0x300C, 'hello'),  # non-empty: +12 -> folded, 24 B
    (0x4000, 0x4010, 'neg'),  # +16 on 12 B header -> NOT folded
]
for str_id, arr_id, text in cases:
  heap += struct.pack('>BII', HPROF_ROOT_JNI_GLOBAL, str_id, 0)
  heap += instance_dump(str_id, CLS_STRING, struct.pack('>I', arr_id))
  heap += byte_array_dump(arr_id, text)

out += record(HPROF_HEAP_DUMP, bytes(heap))
sys.stdout.buffer.write(out)
