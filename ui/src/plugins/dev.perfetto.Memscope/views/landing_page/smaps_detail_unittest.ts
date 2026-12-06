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

import {classifyMapping, splitMappingPath} from './smaps_detail';

describe('classifyMapping', () => {
  test('classifies file-backed mappings by type', () => {
    expect(classifyMapping('/system/lib64/libart.so')).toEqual({
      group: 'file',
      sub: 'so',
    });
    expect(classifyMapping('/usr/lib/libc.so.6')).toEqual({
      group: 'file',
      sub: 'so',
    });
    expect(classifyMapping('/system/framework/arm64/boot.oat')).toEqual({
      group: 'file',
      sub: 'java_code',
    });
    expect(classifyMapping('/data/app/com.example/base.apk')).toEqual({
      group: 'file',
      sub: 'resources',
    });
    expect(classifyMapping('/data/data/com.app/databases/main.db-wal')).toEqual(
      {
        group: 'file',
        sub: 'data',
      },
    );
    expect(classifyMapping('/data/local/tmp/blob.bin')).toEqual({
      group: 'file',
      sub: 'other_file',
    });
  });

  test('classifies anonymous mappings', () => {
    expect(classifyMapping('[anon:scudo:primary]')).toEqual({
      group: 'anon',
      sub: 'native_heap',
    });
    expect(classifyMapping('[heap]')).toEqual({
      group: 'anon',
      sub: 'native_heap',
    });
    expect(classifyMapping('[anon:dalvik-main space]')).toEqual({
      group: 'anon',
      sub: 'java_heap',
    });
    expect(classifyMapping('[anon:dalvik-jit-code-cache]')).toEqual({
      group: 'anon',
      sub: 'java_other',
    });
    expect(classifyMapping('[stack]')).toEqual({
      group: 'anon',
      sub: 'stacks',
    });
    expect(classifyMapping('/memfd:jit-cache')).toEqual({
      group: 'anon',
      sub: 'other_anon',
    });
  });

  test('classifies graphics and shared memory mappings', () => {
    expect(classifyMapping('/dev/ashmem/dalvik-something')).toEqual({
      group: 'gfx',
      sub: 'ashmem',
    });
    expect(classifyMapping('/dmabuf:1234')).toEqual({
      group: 'gfx',
      sub: 'ashmem',
    });
    expect(classifyMapping('/dev/kgsl-3d0')).toEqual({
      group: 'gfx',
      sub: 'gpu',
    });
  });
});

describe('splitMappingPath', () => {
  test('splits absolute file paths into directory and basename', () => {
    expect(splitMappingPath('/system/lib64/libart.so')).toEqual({
      dir: '/system/lib64/',
      base: 'libart.so',
    });
  });

  test('leaves anonymous/bracketed names intact without a dir', () => {
    expect(splitMappingPath('[anon:scudo:primary]')).toEqual({
      dir: '',
      base: '[anon:scudo:primary]',
    });
  });
});
