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

import {Time} from '../../base/time';
import type {StackFrame} from './card';
import {
  accumulate,
  type AllocStack,
  chargeTo,
  mergeStacks,
  NativeProfile,
} from './native_profile';

const MALLOC: StackFrame = {
  name: 'malloc',
  library: 'libc.so',
  category: 'runtime',
};
const INTERPRETER: StackFrame = {
  name: 'art::interpreter::Execute',
  library: 'libart.so',
  category: 'runtime',
};
const CREATE_BITMAP: StackFrame = {
  name: 'android.graphics.Bitmap.createBitmap',
  library: 'boot-framework.oat',
  category: 'system',
};
const LOAD: StackFrame = {
  name: 'com.example.Loader.load',
  library: 'base.odex',
  category: 'app',
};
const RUN: StackFrame = {
  name: 'com.example.Main.run',
  library: 'base.odex',
  category: 'app',
};

function makeStack(
  id: number,
  frames: readonly StackFrame[],
  bytes: readonly number[],
): AllocStack {
  return {
    id,
    frames,
    bytes: Float64Array.from(bytes),
    count: Float64Array.from(bytes, (b) => b / 10),
    allocated: Math.max(...bytes),
  };
}

const NOTHING = {bytes: new Float64Array(2), count: new Float64Array(2)};

describe('chargeTo', () => {
  test('blames the innermost function of the app', () => {
    expect(chargeTo([MALLOC, CREATE_BITMAP, LOAD, RUN])).toEqual({
      name: 'com.example.Loader.load',
      isAppCode: true,
      library: 'base.odex',
    });
  });

  test('falls back on the system library, then on whatever there is', () => {
    expect(chargeTo([MALLOC, CREATE_BITMAP])).toEqual({
      name: 'boot-framework.oat',
      isAppCode: false,
    });
    expect(chargeTo([MALLOC]).name).toBe('libc.so');
    expect(chargeTo([]).name).toBe('unknown');
  });
});

test('accumulate turns changes into running totals', () => {
  const change = {stackId: 7, count: 1, allocated: 0};
  expect(
    accumulate(
      [
        {...change, dump: 0, bytes: 100, allocated: 100},
        {...change, dump: 2, bytes: -40, count: -1},
      ],
      4,
    ),
  ).toEqual([
    {
      id: 7,
      bytes: Float64Array.of(100, 100, 60, 60),
      count: Float64Array.of(1, 1, 0, 0),
      allocated: 100,
    },
  ]);
});

test('mergeStacks merges stacks that differ only in runtime frames', () => {
  const merged = mergeStacks(
    [
      makeStack(1, [MALLOC, LOAD, RUN], [10, 20]),
      makeStack(2, [MALLOC, LOAD, INTERPRETER, RUN], [30, 40]),
      makeStack(3, [MALLOC, RUN], [5, 5]),
    ],
    2,
  );
  expect(merged.map((s) => [s.id, Array.from(s.bytes)])).toEqual([
    [2, [40, 60]],
    [3, [5, 5]],
  ]);
});

describe('NativeProfile', () => {
  const profile = new NativeProfile(
    [Time.fromRaw(10n), Time.fromRaw(20n)],
    [
      makeStack(1, [MALLOC, CREATE_BITMAP, LOAD, RUN], [30, 90]),
      makeStack(2, [MALLOC, LOAD, RUN], [10, 10]),
      makeStack(3, [MALLOC, RUN], [0, 50]),
    ],
    NOTHING,
  );

  test('groups stacks by the function they are charged to', () => {
    expect(
      profile.allocators.map((a) => [a.name, Array.from(a.bytes)]),
    ).toEqual([
      ['com.example.Loader.load', [40, 100]],
      ['com.example.Main.run', [0, 50]],
    ]);
    expect(profile.allocators[0]?.bitmapShare).toBeCloseTo(0.9);
    expect(profile.allocators[1]?.bitmapShare).toBe(0);
    expect(Array.from(profile.total.bytes)).toEqual([40, 150]);
  });

  test('finds stacks by id', () => {
    expect(profile.stack(2)?.allocator.name).toBe('com.example.Loader.load');
    expect(profile.stack(99)).toBeUndefined();
  });

  test('uses the last dump before a snapshot', () => {
    expect(profile.dumpAt(Time.fromRaw(5n))).toBe(-1);
    expect(profile.dumpAt(Time.fromRaw(10n))).toBe(0);
    expect(profile.dumpAt(Time.fromRaw(99n))).toBe(1);
  });
});
