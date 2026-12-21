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
"""Runs the cases in cases.py against a trace_processor_shell.

  test/trace_processor/pipeline_coordinator/run.py \\
      out/linux_clang_release/trace_processor_shell [--filter REGEX] [--runs N]

Prints one line per case: PASS or FAIL, and for timed cases the median query
time over --runs runs, with the setup's time taken off.
"""

import argparse
import os
import re
import statistics
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from cases import CASES, PRAGMA, to_reference  # pylint: disable=wrong-import-position


def run_shell(shell, tmp, sql, package_dir):
  trace = os.path.join(tmp, 'empty.pb')
  perf = os.path.join(tmp, 'perf.txt')
  cmd = [shell, '--perf-file', perf, trace, '-Q', sql]
  if package_dir:
    cmd += ['--add-sql-package', package_dir]
  p = subprocess.run(cmd, capture_output=True, text=True, timeout=300)
  query_ns = None
  if p.returncode == 0:
    with open(perf) as f:
      query_ns = int(f.read().strip().split(',')[1])
  return p, query_ns


def check(case, p):
  if case.error is not None:
    if p.returncode == 0:
      return 'expected an error'
    return '' if case.error in p.stderr else 'wrong error'
  if p.returncode != 0:
    lines = [l for l in p.stderr.splitlines() if 'error' in l.lower()]
    return lines[-1].strip() if lines else 'failed'
  actual = p.stdout.strip().split('\n\n')[-1]
  return '' if actual == case.expected else 'got ' + repr(actual)


def main():
  parser = argparse.ArgumentParser()
  parser.add_argument('shell')
  parser.add_argument('--filter', default='.*')
  parser.add_argument('--runs', type=int, default=3)
  parser.add_argument(
      '--reference',
      action='store_true',
      help='Run the cases with their pipelines written as SQL.')
  args = parser.parse_args()
  ref = to_reference if args.reference else lambda sql: sql

  failed = 0
  with tempfile.TemporaryDirectory() as tmp:
    open(os.path.join(tmp, 'empty.pb'), 'w').close()
    for case in CASES:
      if not re.search(args.filter, case.name):
        continue
      package_dir = None
      if case.package:
        package_dir = os.path.join(tmp, case.name, 'coord')
        os.makedirs(package_dir)
        for name, body in case.package.items():
          with open(os.path.join(package_dir, name), 'w') as f:
            f.write(ref(body))
      setup = PRAGMA + ref(case.setup)
      p, _ = run_shell(args.shell, tmp, setup + '\n' + ref(case.query),
                       package_dir)
      why = check(case, p)
      timing = ''
      if case.timed and not why:
        times = []
        for _ in range(args.runs):
          _, full = run_shell(args.shell, tmp, setup + '\n' + ref(case.query),
                              package_dir)
          _, base = run_shell(args.shell, tmp, setup + '\nSELECT 1;',
                              package_dir)
          times.append((full - base) / 1e6)
        timing = f' {statistics.median(times):9.1f} ms'
      failed += bool(why)
      status = 'FAIL' if why else 'PASS'
      print(f'{status} {case.name:32}{timing} {why}'.rstrip())
  return 1 if failed else 0


if __name__ == '__main__':
  sys.exit(main())
