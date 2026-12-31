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

import type {HeapPath} from '../memory_data';
import {makeIsAppClass} from '../names';
import {groupPaths} from './java';

const isApp = makeIsAppClass('com.example.app');

// A path given as [class name, field] pairs. Every object keeps 10 bytes alive.
function makePath(
  firstId: number,
  ...nodes: ReadonlyArray<readonly [string, string?]>
): HeapPath {
  return nodes.map(([className, field = ''], i) => ({
    id: firstId + i,
    className,
    field,
    bytes: 10,
  }));
}

// A Tile in the static Cache.tiles, a HashMap.
function tileInCache(firstId: number): HeapPath {
  return makePath(
    firstId,
    ['dalvik.system.PathClassLoader', 'runtimeInternalObjects'],
    ['java.lang.Class<com.example.app.Cache>', 'com.example.app.Cache.tiles'],
    ['java.util.HashMap', 'java.util.HashMap.table'],
    ['java.util.HashMap$Node[]'],
    ['java.util.HashMap$Node', 'java.util.HashMap$Node.value'],
    ['com.example.app.Tile'],
  );
}

// The same, but reached through the list that links the map's entries.
function tileInCacheList(firstId: number): HeapPath {
  return makePath(
    firstId,
    ['java.lang.Class<com.example.app.Cache>', 'com.example.app.Cache.tiles'],
    ['java.util.HashMap', 'java.util.HashMap.head'],
    ['java.util.HashMap$Node', 'java.util.HashMap$Node.after'],
    ['java.util.HashMap$Node', 'java.util.HashMap$Node.after'],
    ['java.util.HashMap$Node', 'java.util.HashMap$Node.value'],
    ['com.example.app.Tile'],
  );
}

describe('groupPaths', () => {
  test('merges paths by the reference of the app, biggest first', () => {
    const paths = groupPaths(
      [
        makePath(
          100,
          ['com.example.app.Screen', 'com.example.app.Screen.tile'],
          ['com.example.app.Tile'],
        ),
        tileInCache(200),
        tileInCache(300),
        tileInCacheList(400),
      ],
      isApp,
    );
    expect(paths.map((p) => [p.count, p.bytes])).toEqual([
      [3, 30],
      [1, 10],
    ]);
  });

  test('keeps paths apart if the app is not in them', () => {
    const path = (field: string) =>
      makePath(100, ['android.app.App', field], ['android.app.Activity']);
    const paths = groupPaths([path('a'), path('b'), path('b')], isApp);
    expect(paths.map((p) => [p.count, p.culprit])).toEqual([
      [2, undefined],
      [1, undefined],
    ]);
  });

  test('skips from one list node to the last', () => {
    const [path] = groupPaths([tileInCacheList(400)], isApp);
    expect(path?.nodes.map((n) => `${n.label}.${n.field}`)).toEqual([
      'Cache (static).tiles',
      'HashMap.head',
      'HashMap$Node.value',
      'Tile.undefined',
    ]);
  });

  test('starts at the static field and marks the reference to cut', () => {
    const [path] = groupPaths([tileInCache(200)], isApp);
    expect(path).toMatchObject({culprit: 'Cache.tiles', isStatic: true});
    expect(path?.nodes[0]).toEqual({
      label: 'Cache (static)',
      field: 'tiles',
      isApp: true,
      isCulprit: true,
      step: {kind: 'object', arg: '201'},
    });
    expect(path?.nodes.filter((n) => n.isCulprit)).toHaveLength(1);
    expect(path?.nodes.at(-1)?.label).toBe('Tile');
  });

  test('says why the first object is a GC root', () => {
    const [node] = makePath(100, ['com.example.app.Listener']);
    const [path] = groupPaths(
      [[{...node!, rootType: 'ROOT_JNI_GLOBAL'}]],
      isApp,
    );
    expect(path?.nodes[0]?.root).toBe('JNI global');
  });

  test('links to classes when there are several objects', () => {
    const [path] = groupPaths(
      [tileInCache(200), tileInCache(300)],
      isApp,
      'com.example.app.Tile',
    );
    expect(path?.nodes[1]?.step).toEqual({
      kind: 'class',
      arg: 'java.util.HashMap',
    });
    // The card is about Tile already.
    expect(path?.nodes.at(-1)?.step).toBeUndefined();
  });
});
