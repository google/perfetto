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

import {describe, expect, it} from 'vitest';
import {matchRoute} from '../../../widgets/router';
import {
  formatBitmapDimensions,
  HEAP_SUBROUTES,
  normalizePathHashes,
  parseBitmapDimensions,
  parseClassMatchMode,
  parseDominatorFlag,
  parseHexOrDecId,
  parseInt64,
  parsePathHashes,
  replaceHashPath,
  stateToSubpage,
  stripMatrixParamFromHash,
} from './nav_state';
import {flamegraphQuery} from './views/flamegraph_objects_view';

describe('nav_state', () => {
  const patterns = Object.values(HEAP_SUBROUTES);

  it('serializes static views', () => {
    expect(stateToSubpage({view: 'overview', params: {}})).toBe('overview');
    expect(stateToSubpage({view: 'flamegraph', params: {}})).toBe('flamegraph');
    expect(stateToSubpage({view: 'dominators', params: {}})).toBe('dominators');
    expect(stateToSubpage({view: 'callstack', params: {}})).toBe('callstack');
  });

  it('serializes views with ; matrix params and matches via Router', () => {
    const classes = stateToSubpage({
      view: 'classes',
      params: {rootClass: 'android.view.View'},
    });
    expect(classes).toBe('classes;root=android.view.View');
    expect(matchRoute(classes, patterns, ';')).toEqual({
      pattern: 'classes',
      cacheKey: 'classes',
      params: {},
      query: {root: 'android.view.View'},
    });

    const objects = stateToSubpage({
      view: 'objects',
      params: {cls: 'java.lang.String[]'},
    });
    expect(objects).toBe('objects;class=java.lang.String%5B%5D');
    expect(matchRoute(objects, patterns, ';')).toEqual({
      pattern: 'objects',
      cacheKey: 'objects',
      params: {},
      query: {class: 'java.lang.String[]'},
    });

    const objectsExact = stateToSubpage({
      view: 'objects',
      params: {cls: 'java.lang.String[]', matchMode: 'exact'},
    });
    expect(objectsExact).toBe(
      'objects;class=java.lang.String%5B%5D;match=exact',
    );
    expect(matchRoute(objectsExact, patterns, ';')).toEqual({
      pattern: 'objects',
      cacheKey: 'objects',
      params: {},
      query: {class: 'java.lang.String[]', match: 'exact'},
    });

    const objectsExactOnly = stateToSubpage({
      view: 'objects',
      params: {matchMode: 'exact'},
    });
    expect(objectsExactOnly).toBe('objects;match=exact');
    expect(matchRoute(objectsExactOnly, patterns, ';')).toEqual({
      pattern: 'objects',
      cacheKey: 'objects',
      params: {},
      query: {match: 'exact'},
    });

    const bitmaps = stateToSubpage({
      view: 'bitmaps',
      params: {
        filterKey: 'hash1',
        dimensions: {width: 1080, height: 2400},
      },
    });
    expect(bitmaps).toBe('bitmaps;fk=hash1;dimensions=1080x2400');
    expect(matchRoute(bitmaps, patterns, ';')).toEqual({
      pattern: 'bitmaps',
      cacheKey: 'bitmaps',
      params: {},
      query: {fk: 'hash1', dimensions: '1080x2400'},
    });

    const strings = stateToSubpage({view: 'strings', params: {q: 'a/b;c=d'}});
    expect(strings).toBe('strings;q=a%2Fb%3Bc%3Dd');
    expect(matchRoute(strings, patterns, ';')).toEqual({
      pattern: 'strings',
      cacheKey: 'strings',
      params: {},
      query: {q: 'a/b;c=d'},
    });

    const arrays = stateToSubpage({
      view: 'arrays',
      params: {arrayHash: 'abc123'},
    });
    expect(arrays).toBe('arrays;ah=abc123');
    expect(matchRoute(arrays, patterns, ';')).toEqual({
      pattern: 'arrays',
      cacheKey: 'arrays',
      params: {},
      query: {ah: 'abc123'},
    });
  });

  it('serializes parameterized dynamic routes and matches via Router', () => {
    const obj = stateToSubpage({view: 'object', params: {id: 0x2a}});
    expect(obj).toBe('object/0x2a');
    expect(matchRoute(obj, patterns, ';')).toEqual({
      pattern: 'object/:id',
      cacheKey: 'object/0x2a',
      params: {id: '0x2a'},
      query: {},
    });

    const fg = stateToSubpage({
      view: 'flamegraph-objects',
      params: {pathHashes: '10,20', isDominator: true},
    });
    expect(fg).toBe('flamegraph_objects/1/10%2C20');
    expect(matchRoute(fg, patterns, ';')).toEqual({
      pattern: 'flamegraph_objects/:dom/:hashes',
      cacheKey: 'flamegraph_objects/1/10%2C20',
      params: {dom: '1', hashes: '10,20'},
      query: {},
    });
  });

  it('parses hex and decimal object ids strictly within safe integer bounds', () => {
    expect(parseHexOrDecId('0x2a')).toBe(0x2a);
    expect(parseHexOrDecId('0XFF')).toBe(255);
    expect(parseHexOrDecId('42')).toBe(42);
    expect(parseHexOrDecId('0')).toBe(0);
    expect(parseHexOrDecId(String(Number.MAX_SAFE_INTEGER))).toBe(
      Number.MAX_SAFE_INTEGER,
    );
    expect(parseHexOrDecId(undefined)).toBeUndefined();
    expect(parseHexOrDecId('')).toBeUndefined();
    expect(parseHexOrDecId('0x')).toBeUndefined();
    expect(parseHexOrDecId('0x1g')).toBeUndefined();
    expect(parseHexOrDecId('12abc')).toBeUndefined();
    expect(parseHexOrDecId('-5')).toBeUndefined();
    expect(parseHexOrDecId('9007199254740992')).toBeUndefined();
    expect(parseHexOrDecId('0xffffffffffffffffffff')).toBeUndefined();
    expect(parseHexOrDecId('9'.repeat(400))).toBeUndefined();
  });

  it('validates int64 values, dominator flags, and flamegraph path hashes', () => {
    expect(parseInt64('0')).toBe(0n);
    expect(parseInt64('-9223372036854775808')).toBe(-9223372036854775808n);
    expect(parseInt64('9223372036854775807')).toBe(9223372036854775807n);
    expect(parseInt64('-9223372036854775809')).toBeUndefined();
    expect(parseInt64('9223372036854775808')).toBeUndefined();
    expect(parseInt64('1e5')).toBeUndefined();
    expect(parseInt64('')).toBeUndefined();

    expect(parseDominatorFlag('1')).toBe(true);
    expect(parseDominatorFlag('0')).toBe(false);
    expect(parseDominatorFlag('2')).toBeUndefined();
    expect(parseDominatorFlag('true')).toBeUndefined();
    expect(parseDominatorFlag(undefined)).toBeUndefined();

    expect(parsePathHashes('10, -20, 9223372036854775807')).toEqual([
      10n,
      -20n,
      9223372036854775807n,
    ]);
    expect(normalizePathHashes('10, -20')).toBe('10,-20');
    expect(parsePathHashes('')).toBeUndefined();
    expect(parsePathHashes('10,')).toBeUndefined();
    expect(parsePathHashes('abc')).toBeUndefined();
    expect(parsePathHashes('1); DROP TABLE heap_graph; --')).toBeUndefined();
    expect(parsePathHashes('9223372036854775808')).toBeUndefined();

    expect(flamegraphQuery('10, -20', true)).toContain('VALUES (10), (-20)');
    expect(
      flamegraphQuery('1); DROP TABLE heap_graph; --', false),
    ).toBeUndefined();
  });

  it('parses class match mode with contains as default', () => {
    expect(parseClassMatchMode('exact')).toBe('exact');
    expect(parseClassMatchMode('contains')).toBe('contains');
    expect(parseClassMatchMode(undefined)).toBe('contains');
    expect(parseClassMatchMode('')).toBe('contains');
    expect(parseClassMatchMode('other')).toBe('contains');
  });

  it('parses and formats bitmap dimensions strictly', () => {
    expect(formatBitmapDimensions({width: 1080, height: 2400})).toBe(
      '1080x2400',
    );
    expect(formatBitmapDimensions({width: 1080})).toBe('1080x');
    expect(formatBitmapDimensions({height: 2400})).toBe('x2400');
    expect(formatBitmapDimensions({})).toBe('');
    expect(parseBitmapDimensions('1080x2400')).toEqual({
      width: 1080,
      height: 2400,
    });
    expect(parseBitmapDimensions('1080x')).toEqual({width: 1080});
    expect(parseBitmapDimensions('x2400')).toEqual({height: 2400});
    expect(parseBitmapDimensions('1080\u00d7')).toEqual({width: 1080});
    expect(parseBitmapDimensions('\u00d72400')).toEqual({height: 2400});
    expect(parseBitmapDimensions('512X512')).toEqual({width: 512, height: 512});
    expect(parseBitmapDimensions('64\u00d7128')).toEqual({
      width: 64,
      height: 128,
    });
    expect(parseBitmapDimensions('0x0')).toEqual({width: 0, height: 0});
    expect(parseBitmapDimensions('0x')).toEqual({width: 0});
    expect(parseBitmapDimensions(undefined)).toBeUndefined();
    expect(parseBitmapDimensions('')).toBeUndefined();
    expect(parseBitmapDimensions('x')).toBeUndefined();
    expect(parseBitmapDimensions('1080')).toBeUndefined();
    expect(parseBitmapDimensions('-10x20')).toBeUndefined();
    expect(parseBitmapDimensions('10x20x30')).toBeUndefined();
    expect(parseBitmapDimensions('abcxdef')).toBeUndefined();
    expect(parseBitmapDimensions('9007199254740992x10')).toBeUndefined();
  });

  it('replaces hash path while preserving route args and trailing fragments', () => {
    expect(
      replaceHashPath(
        '#!/memory/5/1/java/objects?local_cache_key=abc',
        '#!/memory/5/1/java/objects;class=String;match=exact',
      ),
    ).toBe(
      '#!/memory/5/1/java/objects;class=String;match=exact?local_cache_key=abc',
    );

    expect(
      replaceHashPath(
        '#!/memory/5/1/java/objects;class=Foo?local_cache_key=abc#frag',
        '#!/memory/5/1/java/objects',
      ),
    ).toBe('#!/memory/5/1/java/objects?local_cache_key=abc#frag');

    expect(
      replaceHashPath(
        '#!/memory/5/1/java/objects;class=a%2Fb%3Bc%3Dd%3Fe%23f',
        '#!/memory/5/1/java/objects;class=Bar',
      ),
    ).toBe('#!/memory/5/1/java/objects;class=Bar');

    expect(replaceHashPath('', '#!/memory/5/1/java/objects;class=Bar')).toBe(
      '#!/memory/5/1/java/objects;class=Bar',
    );
  });

  it('strips a single matrix param from a hash while preserving route args', () => {
    expect(
      stripMatrixParamFromHash(
        '#!/memory/upid/5/snapshot/1/java/objects;class=java.lang.String%5B%5D?local_cache_key=abc',
        'class',
      ),
    ).toBe('#!/memory/upid/5/snapshot/1/java/objects?local_cache_key=abc');

    expect(
      stripMatrixParamFromHash(
        '#!/memory/upid/5/snapshot/1/java/bitmaps;id=0x2a;fk=hash1?local_cache_key=abc',
        'fk',
      ),
    ).toBe(
      '#!/memory/upid/5/snapshot/1/java/bitmaps;id=0x2a?local_cache_key=abc',
    );

    expect(
      stripMatrixParamFromHash(
        '#!/memory/upid/5/snapshot/1/java/strings;q=a%2Fb%3Bc%3Dd',
        'q',
      ),
    ).toBe('#!/memory/upid/5/snapshot/1/java/strings');
  });
});
