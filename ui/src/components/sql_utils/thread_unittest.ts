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

import {NUM} from '../../trace_processor/query_result';
import {loadTestTrace} from '../../trace_processor/test_engine';
import {asUpid, asUtid} from './core_types';
import {getFullThreadName, getThreadInfo, getThreadName} from './thread';

const TRACE_JSON = JSON.stringify({
  traceEvents: [
    {
      name: 'process_name',
      ph: 'M',
      pid: 100,
      tid: 100,
      args: {name: 'browser'},
    },
    {
      name: 'thread_name',
      ph: 'M',
      pid: 100,
      tid: 101,
      args: {name: 'CrBrowserMain'},
    },
    {
      name: 'slice_named',
      cat: 'test',
      ph: 'X',
      ts: 1000,
      dur: 200,
      pid: 100,
      tid: 101,
    },
    {
      name: 'slice_unnamed',
      cat: 'test',
      ph: 'X',
      ts: 1500,
      dur: 200,
      pid: 100,
      tid: 102,
    },
  ],
});

describe('getThreadName and getFullThreadName', () => {
  test('formats thread names and full thread names', () => {
    expect(getThreadName(undefined)).toBeUndefined();
    expect(getThreadName({})).toBeUndefined();
    expect(getThreadName({name: 'worker'})).toBe('worker');
    expect(getThreadName({tid: 7n})).toBe('7');
    expect(getThreadName({name: 'worker', tid: 7n})).toBe('worker [7]');

    expect(getFullThreadName(undefined)).toBeUndefined();
    expect(
      getFullThreadName({
        utid: asUtid(1),
        name: 'worker',
        tid: 7n,
      }),
    ).toBe('worker [7]');
    expect(
      getFullThreadName({
        utid: asUtid(1),
        name: 'worker',
        tid: 7n,
        process: {upid: asUpid(1), name: 'app', pid: 100n},
      }),
    ).toBe('worker [7] app [100]');
  });
});

describe('getThreadInfo with real engine', () => {
  let engine: Awaited<ReturnType<typeof loadTestTrace>> | undefined;

  beforeAll(async () => {
    engine = await loadTestTrace(
      Uint8Array.from(new TextEncoder().encode(TRACE_JSON)),
    );
  });

  afterAll(() => {
    engine?.[Symbol.dispose]();
  });

  test('returns thread info including nested process info', async () => {
    const res = await engine!.query('SELECT utid FROM thread WHERE tid = 101');
    const utid = asUtid(res.firstRow({utid: NUM}).utid);

    const info = await getThreadInfo(engine!, utid);
    expect(info.utid).toBe(utid);
    expect(info.tid).toBe(101n);
    expect(info.name).toBe('CrBrowserMain');
    expect(info.process).toMatchObject({
      pid: 100n,
      name: 'browser',
    });
    expect(getFullThreadName(info)).toBe('CrBrowserMain [101] browser [100]');
  });

  test('returns undefined name for an unnamed thread', async () => {
    const res = await engine!.query('SELECT utid FROM thread WHERE tid = 102');
    const utid = asUtid(res.firstRow({utid: NUM}).utid);

    const info = await getThreadInfo(engine!, utid);
    expect(info.utid).toBe(utid);
    expect(info.tid).toBe(102n);
    expect(info.name).toBeUndefined();
    expect(info.process?.pid).toBe(100n);
  });

  test('returns minimal ThreadInfo for non-existent utid', async () => {
    const info = await getThreadInfo(engine!, asUtid(999999));
    expect(info).toEqual({utid: asUtid(999999)});
  });
});
