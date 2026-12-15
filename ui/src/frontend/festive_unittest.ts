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
  FESTIVE_MODE_FLAG,
  isFestiveModeEnabled,
  isFestiveSeason,
} from './festive';

describe('isFestiveSeason', () => {
  test('is active from Dec 1 through Jan 2 inclusive', () => {
    expect(isFestiveSeason(new Date(2026, 10, 30, 23, 59, 59))).toBe(false);
    expect(isFestiveSeason(new Date(2026, 11, 1, 0, 0, 0))).toBe(true);
    expect(isFestiveSeason(new Date(2026, 11, 15, 12, 0, 0))).toBe(true);
    expect(isFestiveSeason(new Date(2026, 11, 25, 12, 0, 0))).toBe(true);
    expect(isFestiveSeason(new Date(2026, 11, 31, 23, 59, 59))).toBe(true);
    expect(isFestiveSeason(new Date(2027, 0, 1, 0, 0, 0))).toBe(true);
    expect(isFestiveSeason(new Date(2027, 0, 2, 23, 59, 59))).toBe(true);
    expect(isFestiveSeason(new Date(2027, 0, 3, 0, 0, 0))).toBe(false);
  });

  test('returns false mid-year', () => {
    expect(isFestiveSeason(new Date(2026, 5, 15, 12, 0, 0))).toBe(false);
  });

  test('handles leap-year and non-leap-year rollovers', () => {
    // 2023 -> 2024 (leap year)
    expect(isFestiveSeason(new Date(2023, 11, 31, 23, 59, 59))).toBe(true);
    expect(isFestiveSeason(new Date(2024, 0, 1, 0, 0, 0))).toBe(true);
    expect(isFestiveSeason(new Date(2024, 0, 2, 23, 59, 59))).toBe(true);
    expect(isFestiveSeason(new Date(2024, 0, 3, 0, 0, 0))).toBe(false);

    // 2024 -> 2025 (non-leap year)
    expect(isFestiveSeason(new Date(2024, 11, 31, 23, 59, 59))).toBe(true);
    expect(isFestiveSeason(new Date(2025, 0, 1, 0, 0, 0))).toBe(true);
    expect(isFestiveSeason(new Date(2025, 0, 2, 23, 59, 59))).toBe(true);
    expect(isFestiveSeason(new Date(2025, 0, 3, 0, 0, 0))).toBe(false);
  });
});

describe('isFestiveModeEnabled', () => {
  const dec15 = new Date(2026, 11, 15, 12, 0, 0);
  const jun15 = new Date(2026, 5, 15, 12, 0, 0);

  afterEach(() => {
    FESTIVE_MODE_FLAG.reset();
  });

  test('follows date window in default state when not in testing mode', () => {
    expect(isFestiveModeEnabled(false, dec15)).toBe(true);
    expect(isFestiveModeEnabled(false, jun15)).toBe(false);
  });

  test('stays disabled in testing mode when flag is default', () => {
    expect(isFestiveModeEnabled(true, dec15)).toBe(false);
    expect(isFestiveModeEnabled(true, jun15)).toBe(false);
  });

  test('respects explicit flag override to true', () => {
    FESTIVE_MODE_FLAG.set(true);
    expect(isFestiveModeEnabled(false, jun15)).toBe(true);
    expect(isFestiveModeEnabled(true, jun15)).toBe(true);
  });

  test('respects explicit flag override to false', () => {
    FESTIVE_MODE_FLAG.set(false);
    expect(isFestiveModeEnabled(false, dec15)).toBe(false);
    expect(isFestiveModeEnabled(true, dec15)).toBe(false);
  });
});
