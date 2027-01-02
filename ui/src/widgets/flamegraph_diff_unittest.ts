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

import {diffScore, displayDiff} from './flamegraph_diff';

const DIFF = {
  allRootsBaselineCumulativeValue: 0,
  unfilteredBaselineCumulativeValue: 0,
  maxGrowth: 100,
  maxShrink: 50,
};

test('diffScore scales each direction by its largest change', () => {
  expect(diffScore(50, DIFF)).toBe(0.5);
  expect(diffScore(-25, DIFF)).toBe(-0.5);
  expect(diffScore(0, DIFF)).toBe(0);
  // The root can change more than any node.
  expect(diffScore(200, DIFF)).toBe(1);
});

test('displayDiff shows the change and the relative change', () => {
  expect(displayDiff(100, 150, 'B')).toBe('100 B → 150 B (+50 B, +50.00%)');
  expect(displayDiff(100, 0, 'B')).toBe('100 B → 0 B (-100 B, -100.00%)');
  expect(displayDiff(0, 5, 'B')).toBe('0 B → 5 B (+5 B, new)');
  // Rounded before picking the sign, so not "-0.00%".
  expect(displayDiff(100000, 99999, 'B')).toBe(
    '97.66 KiB → 97.66 KiB (-1 B, 0.00%)',
  );
});
