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

import {range} from '../../base/array_utils';
import {classifyTrend} from './trend';

describe('classifyTrend', () => {
  test('needs at least three snapshots', () => {
    expect(classifyTrend([])).toBeUndefined();
    expect(classifyTrend([1, 100])).toBeUndefined();
  });

  test('steady growth is growing, however many snapshots there are', () => {
    expect(classifyTrend([0, 36, 73, 109, 146, 182])).toBe('growing');
    expect(classifyTrend([100, 110, 105, 120, 115, 130])).toBe('growing');
    expect(classifyTrend(range(50).map((i) => 100 + i))).toBe('growing');
  });

  test('stopping at the same size again and again is capped', () => {
    expect(classifyTrend([10, 50, 100, 100, 100])).toBe('capped');
    // A 128 MiB LruCache that is cleared half way through.
    expect(classifyTrend([69, 129, 129, 129, 25, 65, 98, 129, 129])).toBe(
      'capped',
    );
  });

  test('growth that comes to a stop is capped', () => {
    expect(
      classifyTrend([0, 0, 22, 5, 25, 42, 66, 97, 109, 128, 128, 128]),
    ).toBe('capped');
    expect(
      classifyTrend([0, 0, 22, 5, 25, 42, 66, 97, 109, 120, 124, 128]),
    ).toBe('growing');
  });

  test('small changes are flat', () => {
    expect(classifyTrend([100, 101, 99, 102])).toBe('flat');
    expect(classifyTrend([0, 0, 0])).toBe('flat');
  });

  test('tells shrinking from bouncing', () => {
    expect(classifyTrend([100, 80, 60, 40])).toBe('shrinking');
    expect(classifyTrend([50, 100, 20, 90, 30])).toBe('bouncing');
  });
});
