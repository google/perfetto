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

import {NUM_NULL} from '../../trace_processor/query_result';
import {loadTestTrace} from '../../trace_processor/test_engine';
import {getArgs, parseArgs} from './args';
import {asArgSetId} from './core_types';

const TRACE_JSON = JSON.stringify({
  traceEvents: [
    {
      name: 'slice_with_args',
      cat: 'test',
      ph: 'X',
      ts: 1000,
      dur: 500,
      pid: 10,
      tid: 20,
      args: {
        strVal: 'hello',
        intVal: 42,
        boolVal: true,
        nested: {
          a: 'nested_str',
          b: 7,
        },
        list: ['x', 'y'],
      },
    },
    {
      name: 'slice_without_args',
      cat: 'test',
      ph: 'X',
      ts: 2000,
      dur: 500,
      pid: 10,
      tid: 20,
    },
  ],
});

describe('parseArgs', () => {
  test('parses JSON objects including bigints, floats, and nested values', () => {
    const parsed = parseArgs(
      '{"small": 12, "floatVal": 1.5, "big": 9007199254740993, "nested": {"k": "v"}, "arr": [1, true, null]}',
    );
    expect(parsed).toEqual({
      small: 12n,
      floatVal: 1.5,
      big: 9007199254740993n,
      nested: {k: 'v'},
      arr: [1n, true, null],
    });
  });
});

describe('getArgs with real engine', () => {
  let engine: Awaited<ReturnType<typeof loadTestTrace>> | undefined;

  beforeAll(async () => {
    engine = await loadTestTrace(
      Uint8Array.from(new TextEncoder().encode(TRACE_JSON)),
    );
  });

  afterAll(() => {
    engine?.[Symbol.dispose]();
  });

  test('fetches and parses args for a slice arg_set_id', async () => {
    const res = await engine!.query(
      "SELECT arg_set_id FROM slice WHERE name = 'slice_with_args'",
    );
    const argSetId = res.firstRow({arg_set_id: NUM_NULL}).arg_set_id;
    expect(argSetId).not.toBeNull();

    const args = await getArgs(engine!, asArgSetId(argSetId!));
    expect(args).toMatchObject({
      args: {
        strVal: 'hello',
        intVal: 42n,
        boolVal: true,
        nested: {
          a: 'nested_str',
          b: 7n,
        },
        list: ['x', 'y'],
      },
    });
  });

  test('returns empty object for non-existent arg_set_id', async () => {
    const args = await getArgs(engine!, asArgSetId(999999));
    expect(args).toEqual({});
  });
});
