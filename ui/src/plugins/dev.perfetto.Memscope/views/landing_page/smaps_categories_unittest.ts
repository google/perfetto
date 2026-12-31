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

import {classifyMapping, type SmapsGroup} from './smaps_categories';

describe('classifyMapping', () => {
  const cases: ReadonlyArray<
    readonly [string, {group: SmapsGroup; sub: string}]
  > = [
    // Shared libraries and strict numeric version tails.
    [
      '/data/app/base.apk!/lib/arm64-v8a/libfoo.so',
      {group: 'file', sub: 'so_libs'},
    ],
    [
      '/data/app/base.apk!/lib/arm64-v8a/libfoo.so.1',
      {group: 'file', sub: 'so_libs'},
    ],
    [
      '/data/app/base.apk!/lib/arm64-v8a/libfoo.so.12.34',
      {group: 'file', sub: 'so_libs'},
    ],
    ['/system/lib64/libc.SO', {group: 'file', sub: 'so_libs'}],
    ['/system/lib64/libfoo.so.6 (deleted)', {group: 'file', sub: 'other_file'}],
    ['/data/app/base.apk!/lib.so.1.', {group: 'file', sub: 'resources'}],
    ['/data/app/base.apk!/lib.so.1..2', {group: 'file', sub: 'resources'}],
    ['/data/app/base.apk!/lib.so.1.a.so1', {group: 'file', sub: 'resources'}],
    [
      '/data/app/base.apk!/assets/libfoo.so.1.json',
      {group: 'file', sub: 'resources'},
    ],
    [
      '/data/app/base.apk!/assets/libfoo.so.1/classes.dex',
      {group: 'file', sub: 'java_code'},
    ],
    // Resolved archive entries containing dmabuf/dalvik stay file-backed.
    ['/data/app/base.apk!/libdmabufheap.so', {group: 'file', sub: 'so_libs'}],
    [
      '/data/app/base.apk!/assets/dalvik/foo',
      {group: 'file', sub: 'resources'},
    ],
    // Archive containers, case-insensitivity, and bucket precedence.
    ['/data/app/base.apk!/classes2.dex', {group: 'file', sub: 'java_code'}],
    ['/archive.zip!/resources.arsc', {group: 'file', sub: 'resources'}],
    ['/data/app/base.apk!/res/raw/data.bin', {group: 'file', sub: 'resources'}],
    ['/data/app/base.apk!/[zip_cd]', {group: 'file', sub: 'resources'}],
    ['/data/app/base.APK!/[zip_cd]', {group: 'file', sub: 'resources'}],
    [
      '/data/app/com.example.so.app/base.apk!/[zip_cd]',
      {group: 'file', sub: 'resources'},
    ],
    [
      '/system/framework/framework.jar!/[zip_cd]',
      {group: 'file', sub: 'java_code'},
    ],
    [
      '/system/framework/framework.JAR!/[zip_cd]',
      {group: 'file', sub: 'java_code'},
    ],
    [
      '/system/framework/framework.jar!/resources.arsc',
      {group: 'file', sub: 'resources'},
    ],
    [
      '/data/local/tmp/archive.zip!/blob.bin',
      {group: 'file', sub: 'other_file'},
    ],
    [
      '/apex/com.example.apex!/apex_payload.img',
      {group: 'file', sub: 'other_file'},
    ],
    // Raw and deleted container paths.
    ['/data/app/base.apk', {group: 'file', sub: 'resources'}],
    ['/data/app/base.APK', {group: 'file', sub: 'resources'}],
    ['/system/framework/framework.jar', {group: 'file', sub: 'java_code'}],
    ['/data/app/base.apk (deleted)', {group: 'file', sub: 'other_file'}],
    [
      '/system/framework/framework.jar (deleted)',
      {group: 'file', sub: 'other_file'},
    ],
    // Graphics / shared and anonymous mappings.
    ['/dev/ashmem/dalvik-main', {group: 'gfx', sub: 'ashmem'}],
    ['anon_inode:dmabuf', {group: 'gfx', sub: 'ashmem'}],
    ['/dev/kgsl-3d0', {group: 'gfx', sub: 'gpu'}],
    ['/dev/mali0', {group: 'gfx', sub: 'gpu'}],
    ['/dev/dri/renderD128', {group: 'gfx', sub: 'gpu'}],
    ['[anon:dalvik-main space]', {group: 'anon', sub: 'java_heap'}],
    ['[anon:dalvik-indirect ref table]', {group: 'anon', sub: 'java_other'}],
    ['[stack]', {group: 'anon', sub: 'stacks'}],
    ['[anon:stack_and_tls:1234]', {group: 'anon', sub: 'stacks'}],
    ['[anon:scudo:primary]', {group: 'anon', sub: 'native_heap'}],
    ['[heap]', {group: 'anon', sub: 'native_heap'}],
    ['[anon:other]', {group: 'anon', sub: 'other_anon'}],
  ];

  it.each(cases)('classifies %s', (path, expected) => {
    expect(classifyMapping(path)).toEqual(expected);
  });
});
