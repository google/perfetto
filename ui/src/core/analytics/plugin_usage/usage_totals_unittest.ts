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

import {describe, expect, test} from 'vitest';
import {UsageTotals} from './usage_totals';

describe('UsageTotals', () => {
  test('starts empty', () => {
    expect(new UsageTotals().counts.size).toBe(0);
  });

  test('adds up each measure per owner', () => {
    const totals = new UsageTotals();
    totals.addScreenSamples('a', 600);
    totals.addScreenSamples('b', 400);
    totals.addScreenSamples('a', 500);
    totals.addMouseMs('a', 250);
    totals.addMouseMs('a', 250);
    totals.addInteraction('b');
    totals.addInteraction('b');
    expect(totals.counts).toEqual(
      new Map([
        ['a', {screenSamples: 1100, mouseMs: 500, interactions: 0}],
        ['b', {screenSamples: 400, mouseMs: 0, interactions: 2}],
      ]),
    );
  });

  test('lists only owners with some usage', () => {
    const totals = new UsageTotals();
    totals.addInteraction('clicked');
    expect([...totals.counts.keys()]).toEqual(['clicked']);
  });
});
