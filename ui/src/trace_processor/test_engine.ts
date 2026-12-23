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

// Helpers for running real Trace Processor SQL queries in Vitest unit tests
// using the compiled 32-bit `trace_processor.wasm` module in-process (no
// Worker thread or HTTP RPC server required).
//
// Note: Node.js test environments only (Vitest Node or jsdom). This module
// uses Node's `fs`/`path` to read `trace_processor.wasm` and trace files from
// disk, so it will not work in a browser. Must only be imported from test
// files (`*_unittest.ts` / `*_jsdomtest.ts`), never from shipped UI code.

import fs from 'fs';
import path from 'path';
import {fileURLToPath} from 'url';
import {WasmBridge} from '../engine/wasm_bridge';
import {EngineBase} from './engine';

const THIS_DIR = path.dirname(fileURLToPath(import.meta.url));
const REPO_ROOT = path.resolve(THIS_DIR, '../../..');

let nextEngineId = 0;
let cachedWasmModule: WebAssembly.Module | undefined;
let initQueue: Promise<void> = Promise.resolve();

// Emscripten builds trace_processor.js with `-sENVIRONMENT=worker`, so its
// startup check asserts `!globalThis.window && !!globalThis.WorkerGlobalScope`.
// Temporarily present a worker-like globalThis during module initialization
// (jsdom sets `window` on globalThis; pure Node sets neither). Serialized so
// concurrent `createTestEngine()` calls cannot clobber each other's saved
// globals.
async function withWorkerGlobals<T>(fn: () => Promise<T>): Promise<T> {
  const prev = initQueue;
  let release!: () => void;
  initQueue = new Promise<void>((resolve) => {
    release = resolve;
  });
  await prev;

  try {
    const g = globalThis as Record<string, unknown>;
    const prevWindowDesc = Object.getOwnPropertyDescriptor(g, 'window');
    const prevWorkerGlobalScope = g['WorkerGlobalScope'];
    const hadWorkerGlobalScope = 'WorkerGlobalScope' in g;
    const prevSelf = g['self'];
    const hadSelf = 'self' in g;

    if (prevWindowDesc !== undefined && prevWindowDesc.configurable) {
      Object.defineProperty(g, 'window', {
        value: undefined,
        configurable: true,
        writable: true,
      });
    }
    if (!hadWorkerGlobalScope || prevWorkerGlobalScope === undefined) {
      g['WorkerGlobalScope'] = function WorkerGlobalScope() {};
    }
    if (!hadSelf || prevSelf === undefined) {
      g['self'] = {location: {href: ''}};
    }

    try {
      return await fn();
    } finally {
      if (prevWindowDesc !== undefined && prevWindowDesc.configurable) {
        Object.defineProperty(g, 'window', prevWindowDesc);
      }
      if (hadWorkerGlobalScope) {
        g['WorkerGlobalScope'] = prevWorkerGlobalScope;
      } else {
        delete g['WorkerGlobalScope'];
      }
      if (hadSelf) {
        g['self'] = prevSelf;
      } else {
        delete g['self'];
      }
    }
  } finally {
    release();
  }
}

function resolveWasmPath(): string {
  const candidates = [
    process.env.PERFETTO_TEST_WASM_PATH,
    // `ui/run-unittests` runs Vitest with cwd set to the build out dir
    // (e.g. `out/ui` in CI).
    path.resolve(process.cwd(), 'ui', 'dist_version', 'trace_processor.wasm'),
    path.resolve(
      REPO_ROOT,
      'out',
      'ui',
      'ui',
      'dist_version',
      'trace_processor.wasm',
    ),
    path.resolve(
      REPO_ROOT,
      'ui',
      'out',
      'dist_version',
      'trace_processor.wasm',
    ),
  ];

  for (const candidate of candidates) {
    if (candidate !== undefined && fs.existsSync(candidate)) {
      return candidate;
    }
  }

  throw new Error(
    'Could not locate trace_processor.wasm for unit tests. ' +
      'Run `ui/run-unittests` (or `ui/build`), or set ' +
      'PERFETTO_TEST_WASM_PATH. Checked:\n' +
      candidates.filter((c) => c !== undefined).join('\n'),
  );
}

function getCompiledWasmModule(): WebAssembly.Module {
  if (cachedWasmModule !== undefined) {
    return cachedWasmModule;
  }
  const wasmPath = resolveWasmPath();
  const raw = fs.readFileSync(wasmPath);
  const bytes = new Uint8Array(raw.byteLength);
  bytes.set(raw);
  cachedWasmModule = new WebAssembly.Module(bytes);
  return cachedWasmModule;
}

class TestWasmEngine extends EngineBase implements Disposable {
  readonly mode = 'WASM';
  readonly id: string;
  private bridge?: WasmBridge;
  private disposed = false;

  constructor(bridge: WasmBridge) {
    super();
    this.id = `test-wasm-${++nextEngineId}`;
    this.bridge = bridge;
  }

  rpcSendRequestBytes(data: Uint8Array): void {
    if (this.disposed || this.bridge === undefined) {
      throw new Error(`TestWasmEngine ${this.id} has been disposed`);
    }
    // Copy into the active realm's Uint8Array so `data instanceof Uint8Array`
    // passes in WasmBridge.onMessage under jsdom.
    const copy = new Uint8Array(data.byteLength);
    copy.set(data);
    this.bridge.onMessage({data: copy} as MessageEvent);
  }

  [Symbol.dispose](): void {
    this.disposed = true;
    this.bridge = undefined;
  }
}

/**
 * Creates a real Trace Processor engine backed by the in-process WASM build
 * with no trace loaded. Dispose via `using` or `[Symbol.dispose]()`.
 */
export async function createTestEngine(): Promise<EngineBase & Disposable> {
  const bridge = new WasmBridge();
  const engine = new TestWasmEngine(bridge);

  const port = {
    onmessage: undefined as ((ev: MessageEvent) => void) | undefined,
    postMessage(data: unknown): void {
      if (!ArrayBuffer.isView(data)) {
        return;
      }
      // Copy into the active realm's Uint8Array so jsdom/Node buffer checks
      // stay consistent inside EngineBase.onRpcResponseMessage.
      const view = new Uint8Array(
        data.buffer,
        data.byteOffset,
        data.byteLength,
      );
      const copy = new Uint8Array(view.byteLength);
      copy.set(view);
      engine.onRpcResponseBytes(copy);
    },
  };

  await withWorkerGlobals(() =>
    bridge.initialize(
      port as unknown as MessagePort,
      getCompiledWasmModule(),
      /* useMemory64= */ false,
    ),
  );
  return engine;
}

function readTraceBytes(pathOrBytes: string | Uint8Array): Uint8Array {
  if (pathOrBytes instanceof Uint8Array) {
    return pathOrBytes;
  }
  const resolved = path.isAbsolute(pathOrBytes)
    ? pathOrBytes
    : fs.existsSync(path.resolve(REPO_ROOT, pathOrBytes))
      ? path.resolve(REPO_ROOT, pathOrBytes)
      : path.resolve(process.cwd(), pathOrBytes);
  const raw = fs.readFileSync(resolved);
  const bytes = new Uint8Array(raw.byteLength);
  bytes.set(raw);
  return bytes;
}

/**
 * Creates a real Trace Processor engine and loads a trace file (path relative
 * to repo root or absolute) or raw trace bytes.
 */
export async function loadTestTrace(
  pathOrBytes: string | Uint8Array,
): Promise<EngineBase & Disposable> {
  const engine = await createTestEngine();
  try {
    await engine.parse(readTraceBytes(pathOrBytes));
    await engine.notifyEof();
    return engine;
  } catch (err) {
    engine[Symbol.dispose]();
    throw err;
  }
}
