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
  backTo,
  drilldownHref,
  drillInto,
  type DrillState,
  formatSubpage,
  parseStepId,
  parseSubpage,
  stepId,
  withSnapshot,
} from './trail';

const STATE: DrillState = {
  upid: 944,
  snap: {id: 9, baseId: 1},
  trail: [
    {kind: 'java'},
    {kind: 'class', arg: 'com.example.Cache$1'},
    {kind: 'object', arg: '1234'},
  ],
};

describe('step ids', () => {
  test('round trip', () => {
    for (const id of ['native', 'class:byte[]', 'function:a::b(int)::c']) {
      expect(stepId(parseStepId(id)!)).toBe(id);
    }
  });

  test('reject unknown kinds and missing or unexpected arguments', () => {
    expect(parseStepId('nope')).toBeUndefined();
    expect(parseStepId('toString')).toBeUndefined();
    expect(parseStepId('class')).toBeUndefined();
    expect(parseStepId('class:')).toBeUndefined();
    expect(parseStepId('native:foo')).toBeUndefined();
    expect(parseStepId('native:')).toBeUndefined();
  });

  test('reject ids that are not numbers', () => {
    expect(parseStepId('object:1234')).toEqual({kind: 'object', arg: '1234'});
    expect(parseStepId('object:0x4d2')).toBeUndefined();
    expect(parseStepId('stack:foo')).toBeUndefined();
    expect(parseStepId("maps:' OR 1")).toBeUndefined();
  });
});

describe('subpage', () => {
  test('round trips a trail', () => {
    expect(formatSubpage(STATE)).toBe(
      '/944/1..9/java/class:com.example.Cache%241/object:1234',
    );
    expect(parseSubpage(formatSubpage(STATE))).toEqual(STATE);
  });

  test('escapes arguments that look like URL syntax', () => {
    const state: DrillState = {
      upid: 1,
      snap: {id: 2},
      trail: [
        {kind: 'function', arg: 'std::map<int, a/b>::operator[](int)?#&%'},
        {kind: 'stack', arg: '7'},
      ],
    };
    const url = new URL(`https://example.com${formatSubpage(state)}`);
    expect(url.search).toBe('');
    expect(url.hash).toBe('');
    expect(parseSubpage(url.pathname)).toEqual(state);
  });

  test('needs a process and a snapshot', () => {
    expect(parseSubpage('')).toBeUndefined();
    expect(parseSubpage('/944')).toBeUndefined();
    expect(parseSubpage('/foo/1')).toBeUndefined();
    expect(parseSubpage('/944/0')).toBeUndefined();
  });

  test('stops at the first malformed step', () => {
    expect(parseSubpage('/1/2/native/bogus/java')?.trail).toEqual([
      {kind: 'native'},
    ]);
    expect(parseSubpage('/1/2/native/class:%E0%A4%A')?.trail).toEqual([
      {kind: 'native'},
    ]);
  });

  test('makes an href', () => {
    expect(drilldownHref({upid: 1, snap: {id: 2}, trail: []})).toBe(
      '#!/memory_drilldown/1/2',
    );
  });
});

describe('navigation', () => {
  test('drilling from an earlier card replaces the cards below it', () => {
    expect(drillInto(STATE, 0, {kind: 'native'}).trail).toEqual([
      {kind: 'native'},
    ]);
    expect(drillInto(STATE, 1, {kind: 'bitmaps'}).trail).toEqual([
      {kind: 'java'},
      {kind: 'bitmaps'},
    ]);
  });

  test('going back keeps the card you go back to', () => {
    expect(backTo(STATE, 1).trail).toEqual([{kind: 'java'}]);
    expect(backTo(STATE, 0).trail).toEqual([]);
  });

  test('changing snapshot drops objects, which belong to one dump', () => {
    expect(withSnapshot(STATE, {id: 8, baseId: 1}).trail).toEqual(
      STATE.trail.slice(0, 2),
    );
    // Only the baseline changes: the objects still exist.
    expect(withSnapshot(STATE, {id: 9}).trail).toEqual(STATE.trail);
  });
});
