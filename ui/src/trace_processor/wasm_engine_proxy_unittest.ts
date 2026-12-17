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

import {vi} from 'vitest';
import {defer} from '../base/deferred';
import {errResult} from '../base/result';
import {createQueryResult} from './query_result';

interface MockWorkerRecord {
  onerror: ((e: ErrorEvent) => void) | null;
  postedMessages: Array<{data: unknown; transfer?: unknown[]}>;
  terminated: boolean;
}

interface MockPortRecord {
  onmessage: ((m: MessageEvent) => void) | null;
  postedMessages: unknown[];
  postMessage(data: unknown): void;
}

interface MockChannelRecord {
  port1: MockPortRecord;
  port2: MockPortRecord;
}

describe('WasmEngineProxy', () => {
  let createdWorkers: MockWorkerRecord[];
  let createdChannels: MockChannelRecord[];
  let origWorker: typeof Worker | undefined;
  let origMessageChannel: typeof MessageChannel | undefined;
  let origFetch: typeof fetch | undefined;
  let origCompileStreamingDesc: PropertyDescriptor | undefined;
  let compileStreamingImpl: () => Promise<WebAssembly.Module>;

  beforeEach(() => {
    vi.resetModules();
    createdWorkers = [];
    createdChannels = [];
    compileStreamingImpl = () => Promise.resolve({} as WebAssembly.Module);

    origWorker = globalThis.Worker;
    origMessageChannel = globalThis.MessageChannel;
    origFetch = globalThis.fetch;
    origCompileStreamingDesc = Object.getOwnPropertyDescriptor(
      WebAssembly,
      'compileStreaming',
    );

    globalThis.Worker = class {
      onerror: ((e: ErrorEvent) => void) | null = null;
      postedMessages: Array<{data: unknown; transfer?: unknown[]}> = [];
      terminated = false;
      constructor(_scriptUrl: string) {
        createdWorkers.push(this);
      }
      postMessage(data: unknown, transfer?: unknown[]) {
        this.postedMessages.push({data, transfer});
      }
      terminate() {
        this.terminated = true;
      }
    } as unknown as typeof Worker;

    globalThis.MessageChannel = class {
      port1: MockPortRecord = {
        onmessage: null,
        postedMessages: [],
        postMessage(data: unknown) {
          this.postedMessages.push(data);
        },
      };
      port2: MockPortRecord = {
        onmessage: null,
        postedMessages: [],
        postMessage(data: unknown) {
          this.postedMessages.push(data);
        },
      };
      constructor() {
        createdChannels.push(this);
      }
    } as unknown as typeof MessageChannel;

    globalThis.fetch = (() =>
      Promise.resolve({} as Response)) as unknown as typeof fetch;

    Object.defineProperty(WebAssembly, 'compileStreaming', {
      configurable: true,
      writable: true,
      value: () => compileStreamingImpl(),
    });
  });

  afterEach(() => {
    if (origWorker !== undefined) {
      globalThis.Worker = origWorker;
    } else {
      Reflect.deleteProperty(globalThis, 'Worker');
    }
    if (origMessageChannel !== undefined) {
      globalThis.MessageChannel = origMessageChannel;
    } else {
      Reflect.deleteProperty(globalThis, 'MessageChannel');
    }
    if (origFetch !== undefined) {
      globalThis.fetch = origFetch;
    } else {
      Reflect.deleteProperty(globalThis, 'fetch');
    }
    if (origCompileStreamingDesc !== undefined) {
      Object.defineProperty(
        WebAssembly,
        'compileStreaming',
        origCompileStreamingDesc,
      );
    } else {
      Reflect.deleteProperty(WebAssembly, 'compileStreaming');
    }
  });

  it('rejects pending and future requests when worker port posts error', async () => {
    const {WasmEngineProxy} = await import('./wasm_engine_proxy');
    const engine = new WasmEngineProxy('test-port-error');
    const parsePromise = engine.parse(new Uint8Array([1, 2, 3]));

    await Promise.resolve();
    expect(createdWorkers.length).toBeGreaterThanOrEqual(1);
    expect(createdWorkers[0]?.postedMessages.length).toBe(1);

    const port = createdChannels[0]?.port2;
    expect(port?.onmessage).not.toBeNull();
    expect(() =>
      port?.onmessage?.({data: {error: 'Safari init failed'}} as MessageEvent),
    ).toThrow('Safari init failed');

    expect(engine.failed).toBe('Safari init failed');
    await expect(parsePromise).rejects.toThrow('Safari init failed');
    await expect(engine.notifyEof()).rejects.toThrow('Safari init failed');
  });

  it('rejects pending requests on worker error', async () => {
    const {WasmEngineProxy} = await import('./wasm_engine_proxy');
    const engine = new WasmEngineProxy('test-worker-error');
    const eofPromise = engine.notifyEof();

    const worker = createdWorkers[0];
    expect(worker?.onerror).not.toBeNull();
    expect(() =>
      worker?.onerror?.({message: 'Worker load crashed'} as ErrorEvent),
    ).toThrow('Worker load crashed');

    expect(engine.failed).toBe('Worker load crashed');
    await expect(eofPromise).rejects.toThrow('Worker load crashed');
  });

  it('rejects pending and future requests when wasm compilation fails', async () => {
    compileStreamingImpl = () => Promise.reject(new Error('404 wasm'));
    const {WasmEngineProxy} = await import('./wasm_engine_proxy');
    const engine = new WasmEngineProxy('test-compile-error');
    const parsePromise = engine.parse(new Uint8Array([1]));

    await expect(parsePromise).rejects.toThrow('404 wasm');
    expect(engine.failed).toBe('404 wasm');
    await expect(engine.notifyEof()).rejects.toThrow('404 wasm');
  });

  it('ignores late worker or compilation errors after disposal', async () => {
    const compileDeferred = defer<WebAssembly.Module>();
    compileStreamingImpl = () => compileDeferred;
    const {WasmEngineProxy} = await import('./wasm_engine_proxy');
    const engine = new WasmEngineProxy('test-disposed');

    engine[Symbol.dispose]();
    expect(createdWorkers[0]?.terminated).toBe(true);
    expect(createdWorkers[0]?.onerror).toBeNull();
    expect(createdChannels[0]?.port2.onmessage).toBeNull();

    compileDeferred.reject(new Error('late compile failure'));
    await Promise.resolve();
    await Promise.resolve();

    expect(() =>
      engine.onMessage({data: {error: 'late port failure'}} as MessageEvent),
    ).not.toThrow();
    expect(engine.failed).toBeUndefined();
  });

  it('rejects in-flight query and waitAllRows on worker error', async () => {
    const {WasmEngineProxy} = await import('./wasm_engine_proxy');
    const engine = new WasmEngineProxy('test-inflight-query-error');
    const queryPromise = engine.query('SELECT 1');
    const streamingQr = createQueryResult({query: 'SELECT 2'});
    engine.streamingQuery(streamingQr, 'SELECT 2');
    const waitAllPromise = streamingQr.waitAllRows();
    const waitMorePromise = streamingQr.waitMoreRows();

    const worker = createdWorkers[0];
    expect(() =>
      worker?.onerror?.({message: 'Worker crashed mid-query'} as ErrorEvent),
    ).toThrow('Worker crashed mid-query');

    expect(engine.failed).toBe('Worker crashed mid-query');
    await expect(queryPromise).rejects.toThrow('Worker crashed mid-query');
    await expect(waitAllPromise).rejects.toThrow('Worker crashed mid-query');
    await expect(waitMorePromise).rejects.toThrow('Worker crashed mid-query');
    expect(streamingQr.isComplete()).toBe(true);
    expect(streamingQr.error()).toBe('Worker crashed mid-query');
  });

  it('rejects query and tryQuery issued after worker failure', async () => {
    const {WasmEngineProxy} = await import('./wasm_engine_proxy');
    const engine = new WasmEngineProxy('test-post-failure-query');

    const worker = createdWorkers[0];
    expect(() =>
      worker?.onerror?.({message: 'Worker load crashed'} as ErrorEvent),
    ).toThrow('Worker load crashed');

    expect(engine.failed).toBe('Worker load crashed');
    await expect(engine.query('SELECT 1')).rejects.toThrow(
      'Worker load crashed',
    );
    await expect(engine.tryQuery('SELECT 2')).resolves.toEqual(
      errResult('Worker load crashed'),
    );

    const streamingQr = createQueryResult({query: 'SELECT 3'});
    engine.streamingQuery(streamingQr, 'SELECT 3');
    expect(streamingQr.isComplete()).toBe(true);
    expect(streamingQr.error()).toBe('Worker load crashed');
    await expect(streamingQr.waitAllRows()).rejects.toThrow(
      'Worker load crashed',
    );
  });
});
