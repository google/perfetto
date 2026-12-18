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

# Minimal non-Android (JAVA PROFILE 1.0.2) HPROF dump with a java.lang.String
# whose char[] backing array sits at string_id + 16. Verifies that non-Android
# dumps are never collapsed even when the ID delta matches ART's layout.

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
TYPE_CHAR = 5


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


def char_array_dump(arr_id, text):
  raw = text.encode('utf-16-be')
  return struct.pack('>BIIIB', HPROF_PRIMITIVE_ARRAY_DUMP, arr_id, 0, len(text),
                     TYPE_CHAR) + raw


out = bytearray()
out += b'JAVA PROFILE 1.0.2\x00' + struct.pack('>IQ', 4, 0)

out += utf8(1, 'java/lang/Object')
out += utf8(2, 'java/lang/String')
out += utf8(3, '[C')
out += utf8(4, 'value')

CLS_OBJECT = 0x100
CLS_STRING = 0x200
CLS_CHAR_ARRAY = 0x300

out += load_class(1, CLS_OBJECT, 1)
out += load_class(2, CLS_STRING, 2)
out += load_class(3, CLS_CHAR_ARRAY, 3)

STR_ID = 0x1000
ARR_ID = 0x1010  # Intentionally str_id + 16 to test format gating.

heap = bytearray()
heap += class_dump(CLS_OBJECT, 0, 8)
heap += class_dump(CLS_STRING, CLS_OBJECT, 16, [(4, TYPE_OBJECT)])
heap += class_dump(CLS_CHAR_ARRAY, CLS_OBJECT, 12)
heap += struct.pack('>BII', HPROF_ROOT_JNI_GLOBAL, STR_ID, 0)
heap += instance_dump(STR_ID, CLS_STRING, struct.pack('>I', ARR_ID))
heap += char_array_dump(ARR_ID, 'hi')

out += record(HPROF_HEAP_DUMP, bytes(heap))
sys.stdout.buffer.write(out)
