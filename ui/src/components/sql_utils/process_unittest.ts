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
import {asUpid} from './core_types';
import {getProcessInfo, getProcessName} from './process';

const TRACE_JSON = JSON.stringify({
  traceEvents: [
    {
      name: 'process_name',
      ph: 'M',
      pid: 1234,
      tid: 1234,
      args: {name: 'com.example.app'},
    },
    {
      name: 'work',
      cat: 'test',
      ph: 'X',
      ts: 1000,
      dur: 200,
      pid: 1234,
      tid: 1234,
    },
    {
      name: 'unnamed_proc_work',
      cat: 'test',
      ph: 'X',
      ts: 1500,
      dur: 200,
      pid: 5678,
      tid: 5678,
    },
  ],
});

describe('getProcessName', () => {
  test('formats all combinations of name and pid', () => {
    expect(getProcessName(undefined)).toBeUndefined();
    expect(getProcessName({})).toBeUndefined();
    expect(getProcessName({name: 'renderer'})).toBe('renderer');
    expect(getProcessName({pid: 42n})).toBe('42');
    expect(getProcessName({name: 'renderer', pid: 42n})).toBe('renderer [42]');
  });
});

describe('getProcessInfo with real engine', () => {
  let engine: Awaited<ReturnType<typeof loadTestTrace>> | undefined;

  beforeAll(async () => {
    engine = await loadTestTrace(
      Uint8Array.from(new TextEncoder().encode(TRACE_JSON)),
    );
  });

  afterAll(() => {
    engine?.[Symbol.dispose]();
  });

  test('returns process info for a named process', async () => {
    const res = await engine!.query(
      'SELECT upid FROM process WHERE pid = 1234',
    );
    const upid = asUpid(res.firstRow({upid: NUM}).upid);

    const info = await getProcessInfo(engine!, upid);
    expect(info).toEqual({
      upid,
      pid: 1234n,
      name: 'com.example.app',
      uid: undefined,
      packageName: undefined,
      versionCode: undefined,
    });
  });

  test('returns process info with undefined name for an unnamed process', async () => {
    const res = await engine!.query(
      'SELECT upid FROM process WHERE pid = 5678',
    );
    const upid = asUpid(res.firstRow({upid: NUM}).upid);

    const info = await getProcessInfo(engine!, upid);
    expect(info).toEqual({
      upid,
      pid: 5678n,
      name: undefined,
      uid: undefined,
      packageName: undefined,
      versionCode: undefined,
    });
  });
});
