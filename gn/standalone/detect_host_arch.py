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

"""Detects the actual host processor architecture on Windows.

On Windows ARM64, when running under x64 emulation, the PROCESSOR_ARCHITECTURE
environment variable reports "AMD64" instead of "ARM64". This script checks
PROCESSOR_ARCHITEW6432 which contains the actual native architecture.
"""

import os
import sys


def main():
  # On Windows ARM64 with x64 emulation:
  # - PROCESSOR_ARCHITECTURE = "AMD64" (the emulated architecture)
  # - PROCESSOR_ARCHITEW6432 = "ARM64" (the native architecture)
  
  # Check the native architecture first
  native_arch = os.environ.get('PROCESSOR_ARCHITEW6432', '')
  if native_arch == 'ARM64':
    print('arm64')
    return 0
  
  # Fall back to the current architecture
  current_arch = os.environ.get('PROCESSOR_ARCHITECTURE', '')
  if current_arch == 'ARM64':
    print('arm64')
    return 0
  
  # Not ARM64
  print('x64')
  return 0


if __name__ == '__main__':
  sys.exit(main())