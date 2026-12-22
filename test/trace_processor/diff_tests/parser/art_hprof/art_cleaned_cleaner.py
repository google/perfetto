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

# Synthetic ART 1.0.3 HPROF dump testing sun.misc.Cleaner native_size
# attribution, including already-cleaned cleaners where next == this:
#   - LiveTailOwner:   live cleaner with next == null -> 1048576
#   - LiveLinkedOwner: live cleaner with next != self -> 4096 (LSB stripped)
#   - RecycledBitmap:  cleaned cleaner with next == self -> 0
#   - MixedOwner:      one cleaned cleaner (1048576) + one live cleaner (98) -> 98

import struct
import sys

HPROF_UTF8 = 0x01
HPROF_LOAD_CLASS = 0x02
HPROF_HEAP_DUMP = 0x0C

HPROF_ROOT_JAVA_FRAME = 0x03
HPROF_CLASS_DUMP = 0x20
HPROF_INSTANCE_DUMP = 0x21

TYPE_OBJECT = 2
TYPE_LONG = 11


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


def instance_dump(obj_id, class_id, data=b''):
  return struct.pack('>BIIII', HPROF_INSTANCE_DUMP, obj_id, 0, class_id,
                     len(data)) + data


def root_java_frame(obj_id):
  return struct.pack('>BIII', HPROF_ROOT_JAVA_FRAME, obj_id, 0, 0)


out = bytearray()
out += b'JAVA PROFILE 1.0.3\x00' + struct.pack('>IQ', 4, 0)

STR_OBJECT = 1
STR_REFERENCE = 2
STR_PHANTOM_REF = 3
STR_CLEANER = 4
STR_THUNK = 5
STR_REGISTRY = 6
STR_LIVE_TAIL = 7
STR_LIVE_LINKED = 8
STR_RECYCLED_BITMAP = 9
STR_MIXED = 10
STR_REFERENT = 11
STR_NEXT = 12
STR_PREV = 13
STR_THUNK_FIELD = 14
STR_THIS0 = 15
STR_SIZE = 16

strings = [
    (STR_OBJECT, 'java.lang.Object'),
    (STR_REFERENCE, 'java.lang.ref.Reference'),
    (STR_PHANTOM_REF, 'java.lang.ref.PhantomReference'),
    (STR_CLEANER, 'sun.misc.Cleaner'),
    (STR_THUNK, 'libcore.util.NativeAllocationRegistry$CleanerThunk'),
    (STR_REGISTRY, 'libcore.util.NativeAllocationRegistry'),
    (STR_LIVE_TAIL, 'LiveTailOwner'),
    (STR_LIVE_LINKED, 'LiveLinkedOwner'),
    (STR_RECYCLED_BITMAP, 'RecycledBitmap'),
    (STR_MIXED, 'MixedOwner'),
    (STR_REFERENT, 'referent'),
    (STR_NEXT, 'next'),
    (STR_PREV, 'prev'),
    (STR_THUNK_FIELD, 'thunk'),
    (STR_THIS0, 'this$0'),
    (STR_SIZE, 'size'),
]
for sid, text in strings:
  out += utf8(sid, text)

CLS_OBJECT = 0x100
CLS_REFERENCE = 0x101
CLS_PHANTOM_REF = 0x102
CLS_CLEANER = 0x103
CLS_THUNK = 0x104
CLS_REGISTRY = 0x105
CLS_LIVE_TAIL = 0x106
CLS_LIVE_LINKED = 0x107
CLS_RECYCLED_BITMAP = 0x108
CLS_MIXED = 0x109

classes = [
    (1, CLS_OBJECT, STR_OBJECT),
    (2, CLS_REFERENCE, STR_REFERENCE),
    (3, CLS_PHANTOM_REF, STR_PHANTOM_REF),
    (4, CLS_CLEANER, STR_CLEANER),
    (5, CLS_THUNK, STR_THUNK),
    (6, CLS_REGISTRY, STR_REGISTRY),
    (7, CLS_LIVE_TAIL, STR_LIVE_TAIL),
    (8, CLS_LIVE_LINKED, STR_LIVE_LINKED),
    (9, CLS_RECYCLED_BITMAP, STR_RECYCLED_BITMAP),
    (10, CLS_MIXED, STR_MIXED),
]
for serial, cid, name_id in classes:
  out += load_class(serial, cid, name_id)

heap = bytearray()
heap += class_dump(CLS_OBJECT, 0, 8)
heap += class_dump(CLS_REFERENCE, CLS_OBJECT, 16, [(STR_REFERENT, TYPE_OBJECT)])
heap += class_dump(CLS_PHANTOM_REF, CLS_REFERENCE, 16)
heap += class_dump(CLS_CLEANER, CLS_PHANTOM_REF, 28, [
    (STR_NEXT, TYPE_OBJECT),
    (STR_PREV, TYPE_OBJECT),
    (STR_THUNK_FIELD, TYPE_OBJECT),
])
heap += class_dump(CLS_THUNK, CLS_OBJECT, 16, [(STR_THIS0, TYPE_OBJECT)])
heap += class_dump(CLS_REGISTRY, CLS_OBJECT, 16, [(STR_SIZE, TYPE_LONG)])
heap += class_dump(CLS_LIVE_TAIL, CLS_OBJECT, 16)
heap += class_dump(CLS_LIVE_LINKED, CLS_OBJECT, 16)
heap += class_dump(CLS_RECYCLED_BITMAP, CLS_OBJECT, 16)
heap += class_dump(CLS_MIXED, CLS_OBJECT, 16)

# NativeAllocationRegistry instances (bit 0 encodes IS_MALLOCED).
REG_1MB = 0x1000
REG_4KB_MALLOCED = 0x1001
REG_98B_MALLOCED = 0x1002
heap += instance_dump(REG_1MB, CLS_REGISTRY, struct.pack('>q', 1048576))
heap += instance_dump(REG_4KB_MALLOCED, CLS_REGISTRY,
                      struct.pack('>q', 4096 | 1))
heap += instance_dump(REG_98B_MALLOCED, CLS_REGISTRY, struct.pack('>q', 98 | 1))

# Referents kept live via Java frame roots.
OBJ_LIVE_TAIL = 0x2000
OBJ_LIVE_LINKED = 0x2001
OBJ_RECYCLED_BITMAP = 0x2002
OBJ_MIXED = 0x2003
for obj_id, cls_id in [
    (OBJ_LIVE_TAIL, CLS_LIVE_TAIL),
    (OBJ_LIVE_LINKED, CLS_LIVE_LINKED),
    (OBJ_RECYCLED_BITMAP, CLS_RECYCLED_BITMAP),
    (OBJ_MIXED, CLS_MIXED),
]:
  heap += root_java_frame(obj_id)
  heap += instance_dump(obj_id, cls_id)

# CleanerThunks.
THUNK_LIVE_TAIL = 0x3000
THUNK_LIVE_LINKED = 0x3001
THUNK_RECYCLED = 0x3002
THUNK_MIXED_CLEANED = 0x3003
THUNK_MIXED_LIVE = 0x3004
for thunk_id, reg_id in [
    (THUNK_LIVE_TAIL, REG_1MB),
    (THUNK_LIVE_LINKED, REG_4KB_MALLOCED),
    (THUNK_RECYCLED, REG_1MB),
    (THUNK_MIXED_CLEANED, REG_1MB),
    (THUNK_MIXED_LIVE, REG_98B_MALLOCED),
]:
  heap += instance_dump(thunk_id, CLS_THUNK, struct.pack('>I', reg_id))

# Cleaners (fields in derived-first order: next, prev, thunk, referent).
CLEANER_LIVE_TAIL = 0x4000
CLEANER_LIVE_LINKED = 0x4001
CLEANER_RECYCLED = 0x4002
CLEANER_MIXED_CLEANED = 0x4003
CLEANER_MIXED_LIVE = 0x4004

# Active doubly-linked list: MIXED_LIVE <-> LIVE_LINKED <-> LIVE_TAIL -> null
heap += instance_dump(
    CLEANER_LIVE_TAIL, CLS_CLEANER,
    struct.pack('>IIII', 0, CLEANER_LIVE_LINKED, THUNK_LIVE_TAIL,
                OBJ_LIVE_TAIL))
heap += instance_dump(
    CLEANER_LIVE_LINKED, CLS_CLEANER,
    struct.pack('>IIII', CLEANER_LIVE_TAIL, CLEANER_MIXED_LIVE,
                THUNK_LIVE_LINKED, OBJ_LIVE_LINKED))
heap += instance_dump(
    CLEANER_MIXED_LIVE, CLS_CLEANER,
    struct.pack('>IIII', CLEANER_LIVE_LINKED, 0, THUNK_MIXED_LIVE, OBJ_MIXED))

# Already-cleaned cleaners: Cleaner.remove() sets next = this, prev = this.
heap += instance_dump(
    CLEANER_RECYCLED, CLS_CLEANER,
    struct.pack('>IIII', CLEANER_RECYCLED, CLEANER_RECYCLED, THUNK_RECYCLED,
                OBJ_RECYCLED_BITMAP))
heap += instance_dump(
    CLEANER_MIXED_CLEANED, CLS_CLEANER,
    struct.pack('>IIII', CLEANER_MIXED_CLEANED, CLEANER_MIXED_CLEANED,
                THUNK_MIXED_CLEANED, OBJ_MIXED))

out += record(HPROF_HEAP_DUMP, bytes(heap))
sys.stdout.buffer.write(out)
