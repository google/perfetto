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
  type FeatureName,
  featureName,
  MAX_FEATURE_NAME_LENGTH,
} from './feature_name';

describe('featureName', () => {
  test('accepts valid single-segment and path-shaped literals', () => {
    expect(featureName('estimates_tab')).toBe('estimates_tab');
    expect(featureName('estimates_tab/cpu_chart')).toBe(
      'estimates_tab/cpu_chart',
    );
    expect(featureName('a/b/c_123')).toBe('a/b/c_123');
    expect(featureName('0')).toBe('0');
  });

  test('accepts const literals and unions of fixed literals', () => {
    const fixed = 'estimates_tab/summary';
    expect(featureName(fixed)).toBe('estimates_tab/summary');

    const pick = (flag: boolean): FeatureName =>
      featureName(flag ? 'tab_a' : 'tab_b');
    expect(pick(true)).toBe('tab_a');
    expect(pick(false)).toBe('tab_b');
  });

  test('accepts a literal at the 100-character limit', () => {
    const exact100 =
      'aaaaaaaaaa_bbbbbbbbbb_cccccccccc_dddddddddd_eeeeeeeeee_ffffffffff_gggggggggg_hhhhhhhhhh_iiiiiiiiii_j';
    expect(exact100.length).toBe(MAX_FEATURE_NAME_LENGTH);
    expect(featureName(exact100)).toBe(exact100);
  });

  test('rejects invalid formats at runtime', () => {
    expect(() => featureName('')).toThrow();
    expect(() => featureName('EstimatesTab')).toThrow();
    expect(() => featureName('estimates tab')).toThrow();
    expect(() => featureName('estimates-tab')).toThrow();
    expect(() => featureName('/estimates')).toThrow();
    expect(() => featureName('estimates/')).toThrow();
    expect(() => featureName('estimates//chart')).toThrow();
    expect(() => featureName('estimates.chart')).toThrow();
    expect(() => featureName('estimates:chart')).toThrow();
  });

  test('rejects names longer than 100 characters at runtime', () => {
    const tooLong =
      'aaaaaaaaaa_bbbbbbbbbb_cccccccccc_dddddddddd_eeeeeeeeee_ffffffffff_gggggggggg_hhhhhhhhhh_iiiiiiiiii_jj';
    expect(tooLong.length).toBe(MAX_FEATURE_NAME_LENGTH + 1);
    expect(() => featureName(tooLong)).toThrow(/exceeds 100 characters/);
  });

  test('rejects non-literal and dynamically interpolated strings at compile time', () => {
    const dynamic: string = 'estimates_tab';
    const num: number = 1;
    const big: bigint = 1n;
    const cond: boolean = true;

    // @ts-expect-error plain string is not a compile-time literal
    expect(featureName(dynamic)).toBe('estimates_tab');
    // @ts-expect-error template literal with dynamic string suffix
    expect(featureName(`estimates/${dynamic}`)).toBe('estimates/estimates_tab');
    // @ts-expect-error template literal with dynamic string prefix
    expect(featureName(`${dynamic}/chart`)).toBe('estimates_tab/chart');
    // @ts-expect-error template literal with dynamic string in the middle
    expect(featureName(`a/${dynamic}/b`)).toBe('a/estimates_tab/b');
    // @ts-expect-error template literal with dynamic number
    expect(featureName(`tab_${num}`)).toBe('tab_1');
    // @ts-expect-error template literal with dynamic number in the middle
    expect(featureName(`tab_${num}_view`)).toBe('tab_1_view');
    // @ts-expect-error template literal with dynamic bigint
    expect(featureName(`tab_${big}`)).toBe('tab_1');
    // @ts-expect-error mixed union with a dynamic string branch
    expect(featureName(cond ? 'tab_a' : `a_${dynamic}`)).toBe('tab_a');
    // @ts-expect-error mixed union with a dynamic number branch
    expect(featureName(cond ? 'tab_a' : `tab_${num}`)).toBe('tab_a');

    // A plain string is not assignable to FeatureName without featureName().
    // @ts-expect-error plain string is not a FeatureName
    const unbranded: FeatureName = 'estimates_tab';
    expect(unbranded).toBe('estimates_tab');
  });
});
