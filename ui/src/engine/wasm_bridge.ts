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

import {ensureExists, assertTrue} from '../base/assert';
import {
  TraceProcessor32,
  TraceProcessor64,
  memory64Supported,
} from '../trace_processor/wasm_modules';

// Also the size of the standing reservation held for us in the C++ tokenizer.
// Must be <= ProtoRingBuffer::kMaxMsgSize (64MB), and is kept just above
// TRACE_SLICE_SIZE (32MB, trace_stream.ts) so a whole TPM_APPEND_TRACE_DATA
// lands in one write; if that stops holding, writes are simply split.
const MAX_WRITE_SIZE = 33 * 1024 * 1024;

interface WorkerFileReaderSync {
  readAsArrayBuffer(blob: Blob): ArrayBuffer;
}

interface SyncAccessHandle {
  read(buffer: ArrayBufferView, options?: {at?: number}): number;
  write(buffer: ArrayBufferView, options?: {at?: number}): number;
  truncate(newSize: number): void;
  getSize(): number;
  flush(): void;
  close(): void;
}

interface PerfettoWasmHost {
  httpSend(
    urlPtr: number | bigint,
    urlLen: number,
    rangePtr: number | bigint,
    rangeLen: number,
    respCtx: number | bigint,
  ): number;
  blobSize(pathPtr: number | bigint, pathLen: number): number;
  blobRead(
    pathPtr: number | bigint,
    pathLen: number,
    offset: number,
    dstPtr: number | bigint,
    len: number,
  ): number;
  opfsAvailable(): boolean;
  opfsRead(offset: number, ptr: number | bigint, len: number): number;
  opfsWrite(offset: number, ptr: number | bigint, len: number): number;
  opfsTruncate(size: number): number;
  opfsGetSize(): number;
  opfsFlush(): number;
}

declare global {
  var __perfettoHost: PerfettoWasmHost | undefined;
}

const textDecoder = new TextDecoder();
const textEncoder = new TextEncoder();
const emptyBytes = new Uint8Array(0);
// The end-to-end interaction between JS and Wasm is as follows:
// - [JS] Inbound data received by the worker (onmessage() in engine/index.ts).
//   - [JS] onRpcDataReceived() (this file) writes the bytes straight into the
//     address that the previous call handed back, then
//     - [C++] trace_processor_on_rpc_request (wasm_bridge.cc)
//       - [C++] some TraceProcessor::method()
//         for (batch in result_rows)
//           - [C++] RpcResponseFunction(bytes) (wasm_bridge.cc)
//             - [JS] onReply() (this file)
//               - [JS] postMessage() (this file)
export class WasmBridge {
  private aborted = false;
  private connection?: TraceProcessor64.Module;
  // cwrap() resolves the export once; ccall() would redo it on every call.
  private onRpcRequest?: (size: number) => number;
  private httpAllocBody?: (
    respCtx: number,
    statusCode: number,
    bodyLen: number,
    crLen: number,
  ) => number;
  // Where the next request goes; each call hands back the one after it.
  private wrAddr = 0;
  private lastStderr: string[] = [];
  private messagePort?: MessagePort;
  private useMemory64 = false;
  private localFiles = new Map<string, Blob>();
  private fileReaderSync?: WorkerFileReaderSync;

  // |precompiledModule| is compiled once on the main thread and shared with
  // every worker so V8 reuses the same tiered-up wasm code. The port's
  // onmessage is wired up only after init completes, so any RPC bytes that
  // arrive in the meantime stay queued on the port.
  async initialize(
    port: MessagePort,
    precompiledModule: WebAssembly.Module,
  ): Promise<void> {
    assertTrue(this.messagePort === undefined);
    this.messagePort = port;
    this.useMemory64 = memory64Supported();

    const initModule = this.useMemory64 ? TraceProcessor64 : TraceProcessor32;
    const connection = await initModule({
      locateFile: (s: string) => s,
      print: (line: string) => console.log(line),
      printErr: (line: string) => this.appendAndLogErr(line),
      onRuntimeInitialized: () => {},
      instantiateWasm: (imports, successCallback) => {
        const instance = new WebAssembly.Instance(precompiledModule, imports);
        successCallback(instance, precompiledModule);
        return instance.exports;
      },
    });
    const fn = connection.addFunction(this.onReply.bind(this), 'vpi');
    this.connection = connection;
    this.httpAllocBody = connection.cwrap(
      'trace_processor_wasm_http_alloc_body',
      /* return=*/ 'pointer',
      /* args=*/ ['pointer', 'number', 'number', 'number'],
    );
    await this.initHostBridge(connection);
    const init = connection.cwrap(
      'trace_processor_rpc_init',
      /* return=*/ 'pointer',
      /* args=*/ ['pointer', 'number'],
    );
    this.wrAddr = this.wasmPtrCast(init(fn, MAX_WRITE_SIZE));
    this.onRpcRequest = connection.cwrap(
      'trace_processor_on_rpc_request',
      /* return=*/ 'pointer',
      /* args=*/ ['number'],
    );

    // Setting .onmessage implicitly calls port.start() and flushes queued
    // messages. addEventListener('message') doesn't.
    port.onmessage = this.onMessage.bind(this);
  }

  private readWasmString(ptrArg: bigint | number, len: number): string {
    const ptr = this.wasmPtrCast(ptrArg);
    const bytes = ensureExists(this.connection).HEAPU8.subarray(ptr, ptr + len);
    return textDecoder.decode(bytes);
  }

  private onHttpSend(
    urlPtr: bigint | number,
    urlLen: number,
    rangePtr: bigint | number,
    rangeLen: number,
    respCtx: bigint | number,
  ): number {
    const url = this.readWasmString(urlPtr, urlLen);
    const rangeHdr =
      rangeLen > 0 ? this.readWasmString(rangePtr, rangeLen) : undefined;
    try {
      const xhr = new XMLHttpRequest();
      xhr.open('GET', url, /* async= */ false);
      if (rangeHdr !== undefined) {
        xhr.setRequestHeader('Range', rangeHdr);
      }
      xhr.responseType = 'arraybuffer';
      xhr.send();

      const crHeader = xhr.getResponseHeader('Content-Range');
      const crBytes = crHeader ? textEncoder.encode(crHeader) : emptyBytes;
      const body =
        xhr.response instanceof ArrayBuffer
          ? new Uint8Array(xhr.response)
          : emptyBytes;
      const dstPtrArg = ensureExists(this.httpAllocBody)(
        this.wasmPtrCast(respCtx),
        xhr.status,
        body.byteLength,
        crBytes.byteLength,
      );
      if (body.byteLength + crBytes.byteLength > 0) {
        const dstPtr = this.wasmPtrCast(dstPtrArg);
        const heap = ensureExists(this.connection).HEAPU8;
        if (body.byteLength > 0) heap.set(body, dstPtr);
        if (crBytes.byteLength > 0) heap.set(crBytes, dstPtr + body.byteLength);
      }
      return 1;
    } catch {
      return 0;
    }
  }

  private onBlobSize(pathPtr: bigint | number, pathLen: number): number {
    const blob = this.localFiles.get(this.readWasmString(pathPtr, pathLen));
    return blob ? blob.size : -1;
  }

  private onBlobRead(
    pathPtr: bigint | number,
    pathLen: number,
    offset: number,
    dstPtrArg: bigint | number,
    length: number,
  ): number {
    const blob = this.localFiles.get(this.readWasmString(pathPtr, pathLen));
    if (!blob) return -1;
    try {
      this.fileReaderSync ??= new (
        self as unknown as {FileReaderSync: new () => WorkerFileReaderSync}
      ).FileReaderSync();
      const bytes = new Uint8Array(
        this.fileReaderSync.readAsArrayBuffer(
          blob.slice(offset, offset + length),
        ),
      );
      ensureExists(this.connection).HEAPU8.set(
        bytes,
        this.wasmPtrCast(dstPtrArg),
      );
      return bytes.byteLength;
    } catch {
      return -1;
    }
  }

  onMessage(msg: MessageEvent) {
    if (this.aborted) {
      throw new Error('Wasm module crashed');
    }
    if (!(msg.data instanceof Uint8Array)) {
      const m = msg.data as {type?: unknown; path?: string; file?: Blob};
      assertTrue(m?.type === 'registerFile' && m.file instanceof Blob);
      this.localFiles.set(ensureExists(m.path), m.file);
      return;
    }
    const connection = ensureExists(this.connection);
    const data = msg.data;
    let wrSize = 0;
    // If the request data is larger than MAX_WRITE_SIZE, split it into multiple
    // writes. The RPC channel is byte-oriented and is designed to deal with
    // arbitrary fragmentations.
    while (wrSize < data.length) {
      const sliceLen = Math.min(data.length - wrSize, MAX_WRITE_SIZE);
      const dataSlice = data.subarray(wrSize, wrSize + sliceLen);
      connection.HEAPU8.set(dataSlice, this.wrAddr);
      wrSize += sliceLen;
      try {
        this.wrAddr = this.wasmPtrCast(
          ensureExists(this.onRpcRequest)(sliceLen),
        );
      } catch (err) {
        this.aborted = true;
        let abortReason = `${err}`;
        if (err instanceof Error) {
          abortReason = `${err.name}: ${err.message}\n${err.stack}`;
        }
        abortReason += '\n\nstderr: \n' + this.lastStderr.join('\n');
        throw new Error(abortReason);
      }
    } // while(wrSize < data.length)
  }

  // This function is bound and passed to Initialize and is called by the C++
  // code while in the call to trace_processor_on_rpc_request.
  private onReply(heapPtrArg: bigint | number, size: number) {
    const heapPtr = this.wasmPtrCast(heapPtrArg);
    const data = ensureExists(this.connection).HEAPU8.slice(
      heapPtr,
      heapPtr + size,
    );
    ensureExists(this.messagePort).postMessage(data, [data.buffer]);
  }

  private appendAndLogErr(line: string) {
    console.warn(line);
    // Keep the last N lines in the |lastStderr| buffer.
    this.lastStderr.push(line);
    if (this.lastStderr.length > 512) {
      this.lastStderr.shift();
    }
  }

  // Takes a wasm pointer and converts it into a positive number < 2**53.
  // When using memory64 pointer args are passed as BigInt, but they are
  // guaranteed to be < 2**53 anyways.
  // When using memory32, pointer args are passed as numbers. However, because
  // they can be between 2GB and 4GB, we need to remove the negative sign.
  private wasmPtrCast(val: number | bigint): number {
    if (this.useMemory64) {
      return Number(val);
    }
    // Force heapPtr to be a positive using an unsigned right shift.
    // The issue here is the following: the matching code in wasm_bridge.cc
    // invokes this function passing  arguments as uint32_t. However, in the
    // wasm<>JS interop bindings, the uint32 args become Js numbers. If the
    // pointer is > 2GB, this number will be negative, which causes the wrong
    // behaviour when used as an offset on HEAP8U.
    assertTrue(typeof val === 'number');
    return Number(val) >>> 0; // static_cast<uint32_t>
  }

  private async initHostBridge(
    connection: TraceProcessor64.Module,
  ): Promise<void> {
    let handle: SyncAccessHandle | null = null;
    try {
      const storage = navigator.storage as
        {getDirectory?: () => Promise<FileSystemDirectoryHandle>} | undefined;
      const root = await storage?.getDirectory?.();
      if (root !== undefined) {
        const name = `perfetto_spill_${Math.random().toString(36).slice(2)}.bin`;
        const fh = await root.getFileHandle(name, {create: true});
        const createSync = (
          fh as unknown as {
            createSyncAccessHandle?: () => Promise<SyncAccessHandle>;
          }
        ).createSyncAccessHandle;
        if (createSync !== undefined) {
          handle = await createSync.call(fh);
          handle.truncate(0);
        }
      }
    } catch {
      handle = null;
    }

    const withHandle = (fn: (h: SyncAccessHandle) => number): number => {
      if (handle === null) return -1;
      try {
        return fn(handle);
      } catch {
        return -1;
      }
    };
    const heapSlice = (ptr: number | bigint, len: number) => {
      const addr = this.wasmPtrCast(ptr);
      return connection.HEAPU8.subarray(addr, addr + len);
    };

    globalThis.__perfettoHost = {
      httpSend: this.onHttpSend.bind(this),
      blobSize: this.onBlobSize.bind(this),
      blobRead: this.onBlobRead.bind(this),
      opfsAvailable: () => handle !== null,
      opfsRead: (offset, ptr, len) =>
        withHandle((h) => h.read(heapSlice(ptr, len), {at: offset})),
      opfsWrite: (offset, ptr, len) =>
        withHandle((h) => h.write(heapSlice(ptr, len), {at: offset})),
      opfsTruncate: (size) =>
        withHandle((h) => {
          h.truncate(size);
          return 0;
        }),
      opfsGetSize: () => withHandle((h) => h.getSize()),
      opfsFlush: () =>
        withHandle((h) => {
          h.flush();
          return 0;
        }),
    };
  }
}
