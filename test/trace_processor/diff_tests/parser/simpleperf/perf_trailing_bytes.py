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
"""Writes simpleperf/perf.data with extra bytes after its last section.

When simpleperf doesn't truncate its output file, recording again to the
same path leaves the end of an older, longer recording after the new file's
last section. The file header doesn't reference those bytes and
`simpleperf report` ignores them.
"""

import os
import sys

# This script lives in test/trace_processor/diff_tests/parser/simpleperf/.
ROOT_DIR = os.path.normpath(
    os.path.join(os.path.dirname(os.path.abspath(__file__)), *(['..'] * 5)))


def main():
  path = os.path.join(ROOT_DIR, 'test', 'data', 'simpleperf', 'perf.data')
  with open(path, 'rb') as f:
    data = f.read()
  # Mimics what is left over from an older, longer recording.
  data += b'\xab' * 344
  sys.stdout.buffer.write(data)


if __name__ == '__main__':
  main()
