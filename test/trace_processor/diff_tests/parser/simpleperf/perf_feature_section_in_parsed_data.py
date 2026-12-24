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
"""Writes a perf.data whose feature section starts before the feature headers.

The section covers the feature headers table, which is parsed and dropped from
the buffer before the sections it describes are read.
"""

import struct
import sys

FEATURE_OS_RELEASE = 4
PERF_TYPE_SOFTWARE = 1

FILE_HEADER = struct.Struct('<8s12Q')
EVENT_ATTR_SIZE = 64
SECTION = struct.Struct('<QQ')


def main():
  attrs_offset = FILE_HEADER.size
  attrs_size = EVENT_ATTR_SIZE + SECTION.size
  data_offset = attrs_offset + attrs_size

  attr = struct.pack('<II', PERF_TYPE_SOFTWARE, EVENT_ATTR_SIZE)
  data = FILE_HEADER.pack(
      b'PERFILE2',
      FILE_HEADER.size,
      attrs_size,
      *(attrs_offset, attrs_size),
      *(data_offset, 0),  # No records.
      *(0, 0),  # No event types.
      1 << FEATURE_OS_RELEASE,
      *(0, 0, 0))
  data += attr.ljust(EVENT_ATTR_SIZE, b'\0')
  data += SECTION.pack(0, 0)  # No ids.

  # The only feature header. A valid offset would be data_offset + SECTION.size.
  data += SECTION.pack(data_offset - 8, 40)
  data += struct.pack('<I', 12) + b'6.1.0'.ljust(12, b'\0')
  sys.stdout.buffer.write(data)


if __name__ == '__main__':
  main()
