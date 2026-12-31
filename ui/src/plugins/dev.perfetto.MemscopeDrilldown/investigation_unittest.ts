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

import {Investigation} from './investigation';
import {backTo, type DrillState, parseStepId, stepId} from './trail';

const NATIVE = parseStepId('native')!;
const JAVA = parseStepId('java')!;
const BITMAPS = parseStepId('bitmaps')!;

function at(...steps: string[]): DrillState {
  return {
    investigationId: 1,
    upid: 1,
    snap: {id: 2, baseId: 1},
    trail: steps.map((id) => parseStepId(id)!),
  };
}

const ids = ({trail}: DrillState) => trail.map(stepId);

describe('Investigation', () => {
  test('brings back the cards below an option it left', () => {
    const investigation = new Investigation(at());
    investigation.moveTo(at('native', 'bitmaps', 'class:Cache'));
    investigation.moveTo(at('java', 'garbage'));

    expect(ids(investigation.take(0, NATIVE))).toEqual([
      'native',
      'bitmaps',
      'class:Cache',
    ]);
    // Taking an option does not go there by itself.
    expect(ids(investigation.state)).toEqual(['java', 'garbage']);
    investigation.moveTo(investigation.take(0, NATIVE));
    expect(ids(investigation.take(0, JAVA))).toEqual(['java', 'garbage']);
  });

  test('a new option starts with nothing below it', () => {
    const investigation = new Investigation(at('native', 'bitmaps'));
    expect(ids(investigation.take(0, JAVA))).toEqual(['java']);
    expect(ids(investigation.take(1, parseStepId('function:f')!))).toEqual([
      'native',
      'function:f',
    ]);
  });

  test('cards that were closed stay closed', () => {
    const investigation = new Investigation(
      at('native', 'bitmaps', 'class:Cache'),
    );
    investigation.moveTo(backTo(investigation.state, 1));
    expect(ids(investigation.take(1, BITMAPS))).toEqual(['native', 'bitmaps']);
    investigation.moveTo(at('java'));
    expect(ids(investigation.take(0, NATIVE))).toEqual(['native']);
  });

  test('closing cards only affects those', () => {
    const investigation = new Investigation(
      at('native', 'function:f', 'stack:1'),
    );
    investigation.moveTo(at('native', 'bitmaps'));
    investigation.moveTo(at('native'));
    expect(ids(investigation.take(1, parseStepId('function:f')!))).toEqual([
      'native',
      'function:f',
      'stack:1',
    ]);
  });

  test('knows where it went before', () => {
    const investigation = new Investigation(at('native', 'bitmaps'));
    investigation.moveTo(at('java'));
    expect(investigation.hasTaken(0, NATIVE)).toBe(true);
    expect(investigation.hasTaken(0, BITMAPS)).toBe(false);
    // It was taken from the native heap, not from the Java heap.
    expect(investigation.hasTaken(1, BITMAPS)).toBe(false);
    expect(investigation.hasAlternatives(0)).toBe(false);
    expect(investigation.hasAlternatives(1)).toBe(true);
  });

  test('forgets objects when it moves to another heap dump', () => {
    const investigation = new Investigation(at('java', 'class:A', 'object:7'));
    investigation.moveTo({...at('native'), snap: {id: 1}});
    expect(ids(investigation.take(0, JAVA))).toEqual(['java', 'class:A']);
  });

  test('starts over in another process', () => {
    const investigation = new Investigation(at('native', 'bitmaps'));
    investigation.moveTo({...at(), upid: 2});
    expect(investigation.hasTaken(0, NATIVE)).toBe(false);
    expect(ids(investigation.take(0, NATIVE))).toEqual(['native']);
  });
});
