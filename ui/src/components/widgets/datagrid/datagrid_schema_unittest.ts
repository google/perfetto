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
  type ColumnSchema,
  escapePath,
  getColumnInfo,
  splitPath,
} from './datagrid_schema';

describe('splitPath', () => {
  test('empty string returns single empty part', () => {
    expect(splitPath('')).toStrictEqual(['']);
  });

  test('single segment with no dots', () => {
    expect(splitPath('foo')).toStrictEqual(['foo']);
  });

  test('two segments separated by dot', () => {
    expect(splitPath('parent.child')).toStrictEqual(['parent', 'child']);
  });

  test('three segments', () => {
    expect(splitPath('a.b.c')).toStrictEqual(['a', 'b', 'c']);
  });

  test('trailing dot produces empty last part', () => {
    expect(splitPath('foo.')).toStrictEqual(['foo', '']);
  });

  test('leading dot produces empty first part', () => {
    expect(splitPath('.foo')).toStrictEqual(['', 'foo']);
  });

  test('escaped period is preserved in the part', () => {
    expect(splitPath('parent.name..with..dots')).toStrictEqual([
      'parent',
      'name.with.dots',
    ]);
  });

  test('escaped period at the start', () => {
    expect(splitPath('foo..bar.baz')).toStrictEqual(['foo.bar', 'baz']);
  });

  test('multiple consecutive escaped periods', () => {
    expect(splitPath('a..b..c..d')).toStrictEqual(['a.b.c.d']);
  });

  test('mix of escaped and unescaped periods', () => {
    expect(splitPath('a.b..c.d..e.f')).toStrictEqual(['a', 'b.c', 'd.e', 'f']);
  });

  test('escaped period between unescaped separators', () => {
    expect(splitPath('x.y..z.w')).toStrictEqual(['x', 'y.z', 'w']);
  });

  test('only escaped periods', () => {
    expect(splitPath('a..b..c')).toStrictEqual(['a.b.c']);
  });

  test('odd number of dots ends the part on a literal dot', () => {
    // "foo." followed by a separator then "bar".
    expect(splitPath('foo...bar')).toStrictEqual(['foo.', 'bar']);
  });
});

describe('escapePath', () => {
  test('leaves plain names unchanged', () => {
    expect(escapePath('foo')).toBe('foo');
  });

  test('doubles a single dot', () => {
    expect(escapePath('foo.bar')).toBe('foo..bar');
  });

  test('doubles every dot', () => {
    expect(escapePath('a.b.c')).toBe('a..b..c');
  });

  test('round-trips through splitPath as a single part', () => {
    const name = 'weird.name.with.dots';
    expect(splitPath(escapePath(name))).toStrictEqual([name]);
  });
});

describe('getColumnInfo', () => {
  test('extracts description and titleParts for leaf and nested columns', () => {
    const schema: ColumnSchema = {
      shallow: {
        title: 'Shallow',
        description: 'Memory used by this object alone.',
      },
      plain: {
        title: 'Plain',
      },
      parent: {
        title: 'Parent',
        schema: {
          retained: {
            title: 'Retained',
            description: 'Total retained memory.',
          },
        },
      },
      args: {
        parameterized: true,
        title: 'Args',
      },
    };

    const shallow = getColumnInfo(schema, 'shallow');
    expect(shallow?.titleParts).toStrictEqual(['Shallow']);
    expect(shallow?.titleString).toBe('Shallow');
    expect(shallow?.description).toBe('Memory used by this object alone.');

    const plain = getColumnInfo(schema, 'plain');
    expect(plain?.titleParts).toStrictEqual(['Plain']);
    expect(plain?.titleString).toBe('Plain');
    expect(plain?.description).toBeUndefined();

    const nested = getColumnInfo(schema, 'parent.retained');
    expect(nested?.titleParts).toStrictEqual(['Parent', 'Retained']);
    expect(nested?.titleString).toBe('Parent > Retained');
    expect(nested?.description).toBe('Total retained memory.');

    const param = getColumnInfo(schema, 'args.foo');
    expect(param?.paramKey).toBe('foo');
    expect(param?.titleParts).toHaveLength(1);
    expect(param?.titleString).toBe('Args[foo]');
    expect(param?.description).toBeUndefined();
  });
});
