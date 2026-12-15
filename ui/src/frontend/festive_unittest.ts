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

import {FESTIVE_MODE_FLAG, isFestiveModeEnabled} from './festive';

describe('isFestiveModeEnabled', () => {
  const optedIn = (testingMode: boolean) => ({
    embedder: {enableFestiveMode: true},
    testingMode,
  });

  afterEach(() => {
    FESTIVE_MODE_FLAG.reset();
  });

  test('stays disabled when embedder has not opted in', () => {
    expect(isFestiveModeEnabled({embedder: {}, testingMode: false})).toBe(
      false,
    );
    expect(
      isFestiveModeEnabled({
        embedder: {enableFestiveMode: false},
        testingMode: false,
      }),
    ).toBe(false);

    FESTIVE_MODE_FLAG.set(true);
    expect(isFestiveModeEnabled({embedder: {}, testingMode: false})).toBe(
      false,
    );
  });

  test('is enabled by default when opted in and not in testing mode', () => {
    expect(isFestiveModeEnabled(optedIn(false))).toBe(true);
  });

  test('stays disabled in testing mode when flag is default', () => {
    expect(isFestiveModeEnabled(optedIn(true))).toBe(false);
  });

  test('respects explicit flag override to true when opted in', () => {
    FESTIVE_MODE_FLAG.set(true);
    expect(isFestiveModeEnabled(optedIn(false))).toBe(true);
    expect(isFestiveModeEnabled(optedIn(true))).toBe(true);
  });

  test('respects explicit flag override to false', () => {
    FESTIVE_MODE_FLAG.set(false);
    expect(isFestiveModeEnabled(optedIn(false))).toBe(false);
    expect(isFestiveModeEnabled(optedIn(true))).toBe(false);
  });
});
