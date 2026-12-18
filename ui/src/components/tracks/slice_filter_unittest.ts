// Copyright (C) 2026 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

import {
  describeFilter,
  filterToSqlPredicate,
  isValidNameFilter,
  parseDepth,
} from './slice_filter';

describe('filterToSqlPredicate', () => {
  test('empty filter keeps everything', () => {
    expect(filterToSqlPredicate({}, 'slice')).toBeUndefined();
    expect(filterToSqlPredicate({name: ''}, 'slice')).toBeUndefined();
  });

  test('depth range', () => {
    expect(filterToSqlPredicate({maxDepth: 3}, 'slice')).toBe('depth <= 3');
    expect(filterToSqlPredicate({minDepth: 1, maxDepth: 3}, 'slice')).toBe(
      'depth >= 1 AND depth <= 3',
    );
  });

  test('bare name is an escaped case-insensitive substring', () => {
    expect(filterToSqlPredicate({name: 'a.b'}, 'slice')).toBe(
      `regexp('a\\.b', name, 'i')`,
    );
  });

  test('slashes opt into a case-sensitive regex', () => {
    expect(filterToSqlPredicate({name: '/^type(ck|_of)$/'}, 'slice')).toBe(
      `regexp('^type(ck|_of)$', name, 'c')`,
    );
  });

  test('thread kind matches thread or process name, ignores depth', () => {
    expect(filterToSqlPredicate({name: 'sf', maxDepth: 1}, 'thread')).toBe(
      `utid IN (SELECT utid FROM thread LEFT JOIN process USING (upid) ` +
        `WHERE regexp('sf', thread.name, 'i') OR ` +
        `regexp('sf', process.name, 'i'))`,
    );
  });

  test('invalid regex is rejected', () => {
    expect(isValidNameFilter('/(/')).toBe(false);
    expect(isValidNameFilter('(')).toBe(true);
  });
});

describe('parseDepth', () => {
  test('accepts non-negative integers and blank', () => {
    expect(parseDepth(' 3 ')).toBe(3);
    expect(parseDepth('')).toBeUndefined();
    expect(parseDepth('-1')).toBeUndefined();
    expect(parseDepth('1.5')).toBeUndefined();
  });
});

describe('describeFilter', () => {
  test('lists name and depth range', () => {
    expect(describeFilter({name: 'foo', maxDepth: 2})).toBe(
      'name ~ foo, depth 0..2',
    );
    expect(describeFilter({minDepth: 1})).toBe('depth 1..∞');
  });
});
