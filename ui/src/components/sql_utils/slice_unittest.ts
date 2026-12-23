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

import {Time} from '../../base/time';
import {NUM} from '../../trace_processor/query_result';
import {loadTestTrace} from '../../trace_processor/test_engine';
import {asSliceSqlId} from './core_types';
import {
  getDescendantSliceTree,
  getSlice,
  getSliceFromConstraints,
} from './slice';

const TRACE_JSON = JSON.stringify({
  traceEvents: [
    {
      name: 'process_name',
      ph: 'M',
      pid: 200,
      tid: 200,
      args: {name: 'app'},
    },
    {
      name: 'thread_name',
      ph: 'M',
      pid: 200,
      tid: 201,
      args: {name: 'main'},
    },
    {
      name: 'root',
      cat: 'render',
      ph: 'X',
      ts: 1000,
      dur: 500,
      tts: 100,
      tdur: 80,
      pid: 200,
      tid: 201,
      args: {frame: 1},
    },
    {
      name: 'child1',
      cat: 'render',
      ph: 'X',
      ts: 1050,
      dur: 200,
      pid: 200,
      tid: 201,
    },
    {
      name: 'grandchild',
      cat: 'render',
      ph: 'X',
      ts: 1100,
      dur: 50,
      pid: 200,
      tid: 201,
    },
    {
      name: 'child2',
      cat: 'render',
      ph: 'X',
      ts: 1300,
      dur: 100,
      pid: 200,
      tid: 201,
    },
    {
      name: 'sibling',
      cat: 'render',
      ph: 'X',
      ts: 2000,
      dur: 100,
      pid: 200,
      tid: 201,
    },
    {
      name: 'proc_async',
      cat: 'async',
      ph: 'b',
      id2: {local: '1'},
      ts: 3000,
      pid: 200,
      tid: 201,
    },
    {
      name: 'proc_async',
      cat: 'async',
      ph: 'e',
      id2: {local: '1'},
      ts: 3200,
      pid: 200,
      tid: 201,
    },
    {
      name: 'global_async',
      cat: 'async',
      ph: 'b',
      id: '1',
      ts: 4000,
      pid: 200,
      tid: 201,
    },
    {
      name: 'global_async',
      cat: 'async',
      ph: 'e',
      id: '1',
      ts: 4100,
      pid: 200,
      tid: 201,
    },
  ],
});

describe('slice sql_utils with real engine', () => {
  let engine: Awaited<ReturnType<typeof loadTestTrace>> | undefined;

  beforeAll(async () => {
    engine = await loadTestTrace(
      Uint8Array.from(new TextEncoder().encode(TRACE_JSON)),
    );
  });

  afterAll(() => {
    engine?.[Symbol.dispose]();
  });

  test('getSlice returns full details including thread, process, threadTs/Dur, and args', async () => {
    const res = await engine!.query("SELECT id FROM slice WHERE name = 'root'");
    const rootId = asSliceSqlId(res.firstRow({id: NUM}).id);

    const slice = await getSlice(engine!, rootId);
    expect(slice).toBeDefined();
    expect(slice).toMatchObject({
      id: rootId,
      name: 'root',
      ts: Time.fromRaw(1_000_000n),
      dur: 500_000n,
      depth: 0,
      parentId: undefined,
      category: 'render',
      threadTs: Time.fromRaw(100_000n),
      threadDur: 80_000n,
      args: {args: {frame: 1n}},
    });
    expect(slice?.thread).toMatchObject({
      tid: 201n,
      name: 'main',
    });
    expect(slice?.process).toMatchObject({
      pid: 200n,
      name: 'app',
    });
  });

  test('getSlice resolves process for process-scoped async slices and omits both for global async slices', async () => {
    const procRes = await engine!.query(
      "SELECT id FROM slice WHERE name = 'proc_async'",
    );
    const procSlice = await getSlice(
      engine!,
      asSliceSqlId(procRes.firstRow({id: NUM}).id),
    );
    expect(procSlice).toBeDefined();
    expect(procSlice?.name).toBe('proc_async');
    expect(procSlice?.dur).toBe(200_000n);
    expect(procSlice?.thread).toBeUndefined();
    expect(procSlice?.process).toMatchObject({
      pid: 200n,
      name: 'app',
    });

    const globalRes = await engine!.query(
      "SELECT id FROM slice WHERE name = 'global_async'",
    );
    const globalSlice = await getSlice(
      engine!,
      asSliceSqlId(globalRes.firstRow({id: NUM}).id),
    );
    expect(globalSlice).toBeDefined();
    expect(globalSlice?.name).toBe('global_async');
    expect(globalSlice?.dur).toBe(100_000n);
    expect(globalSlice?.thread).toBeUndefined();
    expect(globalSlice?.process).toBeUndefined();
  });

  test('getSlice returns undefined for non-existent id', async () => {
    expect(await getSlice(engine!, asSliceSqlId(999999))).toBeUndefined();
  });

  test('getSliceFromConstraints applies filters, orderBy, and limit', async () => {
    const slices = await getSliceFromConstraints(engine!, {
      filters: ["category = 'render'", 'depth >= 1'],
      orderBy: [{fieldName: 'ts', direction: 'DESC'}],
      limit: 2,
    });
    expect(slices.map((s) => s.name)).toEqual(['child2', 'grandchild']);
  });

  test('getDescendantSliceTree builds parent/children hierarchy and excludes siblings', async () => {
    const res = await engine!.query("SELECT id FROM slice WHERE name = 'root'");
    const rootId = asSliceSqlId(res.firstRow({id: NUM}).id);

    const tree = await getDescendantSliceTree(engine!, rootId);
    expect(tree).toBeDefined();
    expect(tree?.name).toBe('root');
    expect(tree?.parent).toBeUndefined();
    expect(tree?.children.map((c) => c.name)).toEqual(['child1', 'child2']);

    const child1 = tree?.children[0];
    expect(child1?.parent).toBe(tree);
    expect(child1?.children.map((c) => c.name)).toEqual(['grandchild']);
    expect(child1?.children[0]?.parent).toBe(child1);

    const child2 = tree?.children[1];
    expect(child2?.parent).toBe(tree);
    expect(child2?.children).toEqual([]);
  });

  test('getDescendantSliceTree returns undefined for non-existent id', async () => {
    expect(
      await getDescendantSliceTree(engine!, asSliceSqlId(999999)),
    ).toBeUndefined();
  });
});
