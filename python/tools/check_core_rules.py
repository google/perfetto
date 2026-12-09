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
"""Bans patterns src/trace_processor/core/RULES.md forbids.

With no arguments, checks every C++ file under src/trace_processor/core.
Otherwise checks the given files that lie under it.
"""

import argparse
import os
import re
import sys
from dataclasses import dataclass
from typing import Dict, List, Set

ROOT_DIR = os.path.dirname(
    os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
CORE_DIR = 'src/trace_processor/core/'


@dataclass
class Rule:
  name: str
  regex: str
  message: str


RULES = [
    Rule(
        'friend', r'^\s*friend\s',
        'friend only where the alternative makes a private API public; '
        'add it to ALLOWED with the reason'),
    Rule(
        'using', r'^\s*using\s+(namespace\s|[\w:]+::\w+\s*;)',
        'no using-declarations or directives: qualify the name '
        '(type aliases are fine)'),
    Rule('test-hook', r'\b\w+(ForTesting|ForTest)\b|FOR_TESTING|FRIEND_TEST',
         'no test-only hooks: test through the public API'),
    Rule('list-ref',
         r'const\s+(std::vector|FlexVector|Slab)<[^;{}]*>\s*&\s*\w+\s*[,)=]',
         'a function that only reads a list takes base::Span<const T>'),
    Rule(
        'std-container',
        r'std::(unordered_map|unordered_set|map|set|deque|list)<'
        r'|\bFlatHashMap<', 'use base::FlatHashMapV2 or a sorted vector'),
    Rule('visit', r'std::visit\(', 'no std::visit: switch on index()'),
    Rule(
        'dcheck-side-effect', r'PERFETTO_DCHECK\((?=[^;]*(\+\+|--|[^=!<>]=[^=]|'
        r'\.(push_back|emplace_back|Insert|erase|pop_back)\())',
        'PERFETTO_DCHECK compiles away in release: no side effects'),
]

# Allowed lines per file, each with the reason it is allowed.
ALLOWED: Dict[str, Dict[str, str]] = {
    'dataframe/dataframe.h': {
        'friend class Dataframe;':
            'QueryPlan is only built by Dataframe',
        'friend class AdhocDataframeBuilder;':
            'builds the private parts',
        'friend class TypedCursor;':
            'reads and writes cells unchecked',
        'friend class ArrowSerializer;':
            'reads the private parts',
        'friend base::StatusOr<Dataframe> DeserializeFromArrow(':
            'builds the private parts',
        'friend class DataframeBytecodeTest;':
            'builds dataframes no public builder can',
    },
    'dataframe/specs.h': {
        '*using': 'spells core types in the dataframe namespace',
    },
    'util/slab.h': {
        'friend class Slab;': 'the private constructor',
        'friend class FlexVector<T>;': 'grows through the private constructor',
    },
    'exec/buffer_pool.h': {
        'friend class BufferPool;': 'only the pool hands out buffers',
        'friend class ColumnBuffer;': 'buffers give blocks back to the pool',
    },
}

# Allowed in every file under core.
ALLOWED_EVERYWHERE: Set[str] = {'friend class PipelineFormatter;'}


def is_allowed(rel: str, rule: Rule, line: str) -> bool:
  stripped = line.strip()
  if stripped in ALLOWED_EVERYWHERE:
    return True
  allowed = ALLOWED.get(rel, {})
  return stripped in allowed or f'*{rule.name}' in allowed


def check_file(path: str) -> List[str]:
  rel = os.path.relpath(path, ROOT_DIR)[len(CORE_DIR):]
  errors = []
  with open(path, encoding='utf-8') as f:
    for i, line in enumerate(f, 1):
      if line.lstrip().startswith('//'):
        continue
      for rule in RULES:
        if re.search(rule.regex, line) and not is_allowed(rel, rule, line):
          errors.append(f'{CORE_DIR}{rel}:{i}: [{rule.name}] {rule.message}')
  return errors


def main() -> int:
  parser = argparse.ArgumentParser(description=__doc__)
  parser.add_argument('files', nargs='*')
  args = parser.parse_args()

  if args.files:
    files = [os.path.join(ROOT_DIR, f) for f in args.files]
  else:
    files = []
    for root, _, names in os.walk(os.path.join(ROOT_DIR, CORE_DIR)):
      files += [os.path.join(root, n) for n in names]
  core = os.path.join(ROOT_DIR, CORE_DIR)
  files = [
      f for f in files
      if f.startswith(core) and f.endswith(('.h', '.cc')) and os.path.exists(f)
  ]

  errors = []
  for f in sorted(files):
    errors += check_file(f)
  for e in errors:
    print(e)
  if errors:
    print(f'\n{len(errors)} violation(s) of {CORE_DIR}RULES.md')
    return 1
  return 0


if __name__ == '__main__':
  sys.exit(main())
