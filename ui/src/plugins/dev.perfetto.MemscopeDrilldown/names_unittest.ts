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
  classLabel,
  functionLabel,
  makeIsAppClass,
  makeIsAppFunction,
  packageOf,
  splitField,
} from './names';

test('classLabel', () => {
  expect(classLabel('java.util.HashMap$Node')).toBe('HashMap$Node');
  expect(classLabel('java.util.HashMap$Node[]')).toBe('HashMap$Node[]');
  expect(classLabel('java.lang.Class<com.example.Foo>')).toBe('Foo (static)');
});

test('functionLabel', () => {
  expect(functionLabel('com.example.Foo$Bar.baz')).toBe('Foo$Bar.baz');
  expect(functionLabel('malloc')).toBe('malloc');
  expect(functionLabel('android::Bitmap::allocateHeapBitmap(SkBitmap*)')).toBe(
    'Bitmap::allocateHeapBitmap',
  );
  expect(
    functionLabel('void mandel::Tile<std::pair<int, a::b>>::render(int) const'),
  ).toBe('Tile::render');
  expect(functionLabel('operator new(unsigned long)')).toBe(
    'operator new(unsigned long)',
  );
});

test('JNI functions go by the Java method they implement', () => {
  const name = 'Java_com_example_Tile_1Engine_computeTile';
  expect(functionLabel(name)).toBe('Tile_Engine.computeTile');
  expect(functionLabel(`${name}__II`)).toBe('Tile_Engine.computeTile');
  expect(packageOf(name)).toBe('com.example');
});

test('packageOf', () => {
  expect(packageOf('com.example.app.Foo$Bar.baz')).toBe('com.example.app');
  expect(packageOf('malloc')).toBeUndefined();
  expect(packageOf('mandel::Tile::render(a.b.c)')).toBeUndefined();
});

test('splitField', () => {
  expect(splitField('com.example.Foo.bar')).toEqual({
    declaredBy: 'com.example.Foo',
    name: 'bar',
  });
  expect(splitField('bar')).toEqual({name: 'bar'});
  expect(splitField('')).toEqual({name: ''});
});

describe('makeIsAppClass', () => {
  test('tells app classes from the runtime and the platform', () => {
    const isApp = makeIsAppClass('com.example.app:remote');
    expect(isApp('com.example.app.Cache$1')).toBe(true);
    expect(isApp('java.lang.Class<com.example.app.Cache>')).toBe(true);
    expect(isApp('okhttp3.OkHttpClient')).toBe(true);
    expect(isApp('a')).toBe(true); // Obfuscated.
    expect(isApp('java.util.HashMap')).toBe(false);
    expect(isApp('java.lang.Class<java.util.HashMap>')).toBe(false);
    expect(isApp('androidx.compose.ui.Modifier')).toBe(false);
    expect(isApp('com.android.internal.policy.DecorView')).toBe(false);
    expect(isApp('int')).toBe(false);
  });

  test('arrays never count, even of app classes', () => {
    const isApp = makeIsAppClass('com.example.app');
    expect(isApp('byte[]')).toBe(false);
    expect(isApp('com.example.app.Tile[][]')).toBe(false);
  });

  test('platform packages count in the process that owns them', () => {
    const isSysUi = makeIsAppClass('com.android.systemui.qs.panel');
    expect(isSysUi('com.android.systemui.shade.ShadeView')).toBe(true);
    expect(isSysUi('com.android.internal.policy.DecorView')).toBe(false);
    const isSystemServer = makeIsAppClass('system_server');
    expect(isSystemServer('com.android.server.am.ProcessRecord')).toBe(true);
    const isPhotos = makeIsAppClass('com.google.android.apps.photos');
    expect(isPhotos('com.google.android.apps.photos.Grid')).toBe(true);
    expect(isPhotos('com.google.android.gms.common.Api')).toBe(false);
  });

  test('works without a process name', () => {
    const isApp = makeIsAppClass(undefined);
    expect(isApp('com.example.app.Cache')).toBe(true);
    expect(isApp('com.android.server.am.ProcessRecord')).toBe(false);
  });
});

test('makeIsAppFunction', () => {
  const isApp = makeIsAppFunction('com.example.app');
  expect(isApp('com.example.app.Cache.put')).toBe(true);
  expect(isApp('render_tile')).toBe(true);
  expect(isApp('mandel::Tile::render(std::vector<int>&)')).toBe(true);
  expect(isApp('androidx.compose.ui.graphics.ImageBitmap')).toBe(false);
  expect(isApp('kotlin.collections.ArrayDeque.addLast')).toBe(false);
  expect(isApp('std::__ndk1::vector<int>::push_back(int&&)')).toBe(false);
  expect(isApp('void std::__ndk1::vector<a::B>::__grow<a::B>(a::B)')).toBe(
    false,
  );
});
