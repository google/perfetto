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

import {describe, expect, it} from 'vitest';
import {
  buildSqlComboboxFilter,
  buildSqlComboboxOrderBy,
} from './sql_combobox';

describe('buildSqlComboboxFilter', () => {
  it('returns empty string for empty or whitespace-only search', () => {
    expect(buildSqlComboboxFilter('value', '')).toBe('');
    expect(buildSqlComboboxFilter('value', '   \t\n  ')).toBe('');
  });

  it('builds case-insensitive fuzzy subsequence LIKE clause for a token', () => {
    expect(buildSqlComboboxFilter('value', 'HMap')).toBe(
      "LOWER(CAST(value AS TEXT)) LIKE '%h%m%a%p%' ESCAPE '\\'",
    );
  });

  it('splits multiple whitespace tokens into AND-ed fuzzy clauses', () => {
    expect(buildSqlComboboxFilter('cls', '  and   Bmp  ')).toBe(
      "LOWER(CAST(cls AS TEXT)) LIKE '%a%n%d%' ESCAPE '\\' AND " +
        "LOWER(CAST(cls AS TEXT)) LIKE '%b%m%p%' ESCAPE '\\'",
    );
  });

  it('escapes SQL LIKE wildcards and quotes safely', () => {
    expect(buildSqlComboboxFilter('value', "a_b%\\c'")).toBe(
      "LOWER(CAST(value AS TEXT)) LIKE '%a%\\_%b%\\%%\\\\%c%''%' ESCAPE '\\'",
    );
  });

  it('falls back to contiguous LIKE for very long tokens', () => {
    const longToken = 'a'.repeat(70);
    expect(buildSqlComboboxFilter('value', longToken)).toBe(
      `LOWER(CAST(value AS TEXT)) LIKE '%${longToken}%' ESCAPE '\\'`,
    );
  });
});

describe('buildSqlComboboxOrderBy', () => {
  it('orders alphabetically when search is empty', () => {
    expect(buildSqlComboboxOrderBy('value', '')).toBe('value ASC');
    expect(buildSqlComboboxOrderBy('cls', '   ')).toBe('cls ASC');
  });

  it('ranks exact, suffix, prefix, and contiguous matches ahead of fuzzy ones', () => {
    const orderBy = buildSqlComboboxOrderBy('value', 'HashMap');
    expect(orderBy).toContain("= 'hashmap' THEN 0");
    expect(orderBy).toContain("LIKE '%.hashmap' ESCAPE '\\'");
    expect(orderBy).toContain("LIKE '%$hashmap' ESCAPE '\\'");
    expect(orderBy).toContain("LIKE '%hashmap%' ESCAPE '\\' THEN 3");
    expect(orderBy).toContain('LENGTH(CAST(value AS TEXT)) ASC, value ASC');
  });
});
