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

import m from 'mithril';
import {afterEach, beforeEach, describe, expect, test} from 'vitest';
import {Time} from '../../base/time';
import {createFakeTraceImpl} from '../../core/fake_trace_impl';
import {asSliceSqlId} from '../sql_utils/core_types';
import {renderDetails} from './slice_details';

let container: HTMLElement;

beforeEach(() => {
  container = document.createElement('div');
  document.body.appendChild(container);
});

afterEach(() => {
  m.render(container, null);
  container.remove();
});

function renderAbsTime(absTime: string | undefined): string | undefined {
  const trace = createFakeTraceImpl();
  m.render(
    container,
    renderDetails(trace, {
      id: asSliceSqlId(1),
      name: 'my_slice',
      ts: Time.fromRaw(1_790_864_585_123_456_789n),
      dur: 5_000_000n,
      trackId: 1,
      depth: 0,
      absTime,
    }),
  );
  const row = Array.from(container.querySelectorAll('.pf-tree-node')).find(
    (node) =>
      node.querySelector('.pf-tree-left')?.textContent?.trim() ===
      'Absolute Time',
  );
  return row?.querySelector('.pf-tree-right')?.textContent?.trim();
}

describe('slice_details renderDetails', () => {
  test('appends UTC Z suffix to absTime without duplicating it', () => {
    expect(renderAbsTime('2026-10-01T14:23:05.123456789')).toBe(
      '2026-10-01T14:23:05.123456789Z',
    );
    expect(renderAbsTime('2026-10-01T14:23:05.123456789Z')).toBe(
      '2026-10-01T14:23:05.123456789Z',
    );
    expect(renderAbsTime('')).toBeUndefined();
    expect(renderAbsTime(undefined)).toBeUndefined();
  });
});
