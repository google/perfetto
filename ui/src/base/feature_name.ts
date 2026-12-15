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

import {assertTrue} from './assert';
import type {Brand} from './brand';

// The DOM attribute that names a sub-feature within an owner's area. When
// nested inside the same owner, the innermost label wins. Placed in base/ so
// widgets, public interfaces, plugins, and core can all reference it.
export const FEATURE_ATTRIBUTE = 'data-feature';

// A fixed sub-feature name written as a string literal in source code, created
// via `featureName()`. Using a branded type keeps feature names code-reviewed
// and prevents dynamic trace data (such as track or slice names) from being
// passed as a feature name.
export type FeatureName = Brand<string, 'FeatureName'>;

// GA4 limits event parameter values to 100 characters.
export const MAX_FEATURE_NAME_LENGTH = 100;

// Lowercase snake_case path segments separated by '/', e.g.
// 'estimates_tab/cpu_chart'.
const FEATURE_NAME_RE = /^[a-z0-9_]+(\/[a-z0-9_]+)*$/;

// Checks a single union member `Orig` by walking `S` character by character.
type CheckStatic<Orig extends string, S extends string> = string extends S
  ? never
  : `${number}` extends S
    ? never
    : `${bigint}` extends S
      ? never
      : S extends `${infer Head}${infer Tail}`
        ? string extends Head
          ? never
          : `${number}` extends Head
            ? never
            : `${bigint}` extends Head
              ? never
              : CheckStatic<Orig, Tail>
        : Orig;

// Rejects non-literal `string` types and template literals containing dynamic
// `${string}`, `${number}`, or `${bigint}` interpolations while accepting
// concrete string literals (and unions of concrete string literals).
// Distributes over `T` first so a mixed union like `'tab_a' | `a_${string}``
// drops the dynamic branch and fails to typecheck.
type StaticString<T extends string> = T extends unknown
  ? CheckStatic<T, T>
  : never;

/**
 * Creates a branded `FeatureName` from a compile-time fixed string literal.
 *
 * Names must be lowercase `snake_case` segments separated by `/` (for example,
 * `'estimates_tab'` or `'estimates_tab/cpu_chart'`) and at most 100 characters
 * long. Throws if the format or length is invalid.
 */
export function featureName<T extends string>(
  name: StaticString<T>,
): FeatureName {
  const value: string = name;
  assertTrue(
    value.length <= MAX_FEATURE_NAME_LENGTH,
    `Feature name "${value}" exceeds ${MAX_FEATURE_NAME_LENGTH} characters`,
  );
  assertTrue(
    FEATURE_NAME_RE.test(value),
    `Invalid feature name "${value}": must match ${FEATURE_NAME_RE}`,
  );
  return value as FeatureName;
}
