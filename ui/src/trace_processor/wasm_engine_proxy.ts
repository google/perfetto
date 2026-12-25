// Copyright (C) 2018 The Android Open Source Project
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

import {assetSrc} from '../base/assets';
import {ensureExists, assertTrue} from '../base/assert';
import {EngineBase} from '../trace_processor/engine';
import {traceProcessorWasmUrl} from './wasm_modules';

let idleWasmWorker: Worker | undefined = undefined;

// Compiled once on the main thread and shared with every worker we spawn so
// V8 reuses the same tiered-up wasm code across workers. Lazy because
// unit-test setups transitively import this file but never start a wasm
// worker — fetching the .wasm at module-load would error there.
let precompiledWasmModule: Promise<WebAssembly.Module> | undefined;

export function warmupWasmWorker() {
  if (precompiledWasmModule === undefined) {
    precompiledWasmModule = WebAssembly.compileStreaming(
      fetch(traceProcessorWasmUrl()),
    );
  }
  if (idleWasmWorker === undefined) {
    idleWasmWorker = new Worker(assetSrc('engine_bundle.js'));
  }
  return idleWasmWorker;
}

/**
 * This implementation of Engine uses a WASM backend hosted in a separate
 * worker thread. The entrypoint of the worker thread is engine/index.ts.
 */
export class WasmEngineProxy extends EngineBase implements Disposable {
  readonly mode = 'WASM';
  readonly id: string;
  private port: MessagePort;
  private worker: Worker;
  private disposed = false;

  constructor(id: string) {
    super();
    this.id = id;

    const channel = new MessageChannel();
    const port1 = channel.port1;
    this.port = channel.port2;

    // We keep an idle instance around to hide the latency of initializing the
    // instance. Creating the worker (new Worker()) is ~instantaneous, but then
    // the initialization in the worker thread (i.e. the call to
    // `new WasmBridge()` that engine/index.ts makes) takes several seconds.
    // Here we hide that initialization latency by always keeping an idle worker
    // around. The latency is hidden by the fact that the user usually takes few
    // seconds until they click on "open trace file" and pick a file.
    this.worker = warmupWasmWorker(); // Ensures the spare instance exists.
    idleWasmWorker = new Worker(assetSrc('engine_bundle.js'));

    const worker = this.worker;
    worker.onerror = (e: ErrorEvent) => {
      if (!this.disposed) {
        this.fail(e.message || 'WASM worker error');
      }
    };
    // warmupWasmWorker() guarantees precompiledWasmModule is set.
    ensureExists(precompiledWasmModule).then(
      (wasmModule) => {
        if (!this.disposed) {
          worker.postMessage({port: port1, wasmModule}, [port1]);
        }
      },
      (err) => {
        if (!this.disposed) {
          // Reject pending RPCs and record the failure; subsequent RPCs will
          // also reject immediately via EngineBase.rpcSendRequest().
          try {
            this.fail(err instanceof Error ? err.message : `${err}`);
          } catch {
            // Avoid an extra unhandled rejection from this unawaited .then().
          }
        }
      },
    );
    this.port.onmessage = this.onMessage.bind(this);
  }

  onMessage(m: MessageEvent) {
    if (this.disposed) return;
    if (m.data instanceof Uint8Array) {
      super.onRpcResponseBytes(m.data);
      return;
    }
    if (
      typeof m.data === 'object' &&
      m.data !== null &&
      'error' in m.data &&
      typeof (m.data as {error: unknown}).error === 'string'
    ) {
      this.fail((m.data as {error: string}).error);
      return;
    }
    assertTrue(false, 'Unexpected message from WASM worker');
  }

  // Registers a local File/Blob in the WASM worker's io::FileSystem so a
  // subsequent parseFile(path) RPC can read it lazily via FileReaderSync.
  registerLocalFile(path: string, file: Blob): void {
    if (this.disposed || this.failed !== undefined) return;
    this.port.postMessage({type: 'registerFile', path, file});
  }

  rpcSendRequestBytes(data: Uint8Array): void {
    if (this.disposed || this.failed !== undefined) return;
    // We deliberately don't use a transfer list because protobufjs reuses the
    // same buffer when encoding messages (which is good, because creating a new
    // TypedArray for each decode operation would be too expensive).
    this.port.postMessage(data);
  }

  [Symbol.dispose]() {
    this.disposed = true;
    this.worker.onerror = null;
    this.port.onmessage = null;
    this.worker.terminate();
  }
}
