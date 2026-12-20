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

import '../../../base/static_initializers';
import {okResult} from '../../../base/result';
import protos from '../../../protos';
import {ByteStream} from '../interfaces/byte_stream';
import {ConsumerIpcTracingSession} from './consumer_ipc_tracing_session';
import {TracingProtocol} from './tracing_protocol';

class FakeByteStream extends ByteStream {
  connected = true;
  readonly sent: Uint8Array[] = [];

  async write(data: Uint8Array<ArrayBuffer>): Promise<void> {
    this.sent.push(data.slice());
  }

  close(): void {
    if (!this.connected) return;
    this.connected = false;
    this.onClose();
  }

  emitFrame(frame: protos.IPCFrame): void {
    const payload = protos.IPCFrame.encode(frame).finish();
    const bytes = new Uint8Array(4 + payload.byteLength);
    new DataView(bytes.buffer).setUint32(0, payload.byteLength, true);
    bytes.set(payload, 4);
    this.onData(bytes);
  }
}

async function createBoundProtocol(): Promise<{
  stream: FakeByteStream;
  ipc: TracingProtocol;
}> {
  const stream = new FakeByteStream();
  const createPromise = TracingProtocol.create(stream);
  await Promise.resolve();
  stream.emitFrame(
    new protos.IPCFrame({
      requestId: 1,
      msgBindServiceReply: new protos.IPCFrame.BindServiceReply({
        success: true,
        serviceId: 1,
        methods: [
          new protos.IPCFrame.BindServiceReply.MethodInfo({
            id: 1,
            name: 'EnableTracing',
          }),
          new protos.IPCFrame.BindServiceReply.MethodInfo({
            id: 2,
            name: 'Flush',
          }),
          new protos.IPCFrame.BindServiceReply.MethodInfo({
            id: 3,
            name: 'ReadBuffers',
          }),
          new protos.IPCFrame.BindServiceReply.MethodInfo({
            id: 4,
            name: 'QueryServiceState',
          }),
          new protos.IPCFrame.BindServiceReply.MethodInfo({
            id: 5,
            name: 'CloneSession',
          }),
        ],
      }),
    }),
  );
  return {stream, ipc: await createPromise};
}

describe('TracingProtocol error propagation', () => {
  test('create rejects if stream closes during BindService', async () => {
    const stream = new FakeByteStream();
    const createPromise = TracingProtocol.create(stream);
    await Promise.resolve();
    stream.close();
    await expect(createPromise).rejects.toThrow(/BindService/);
  });

  test('invoke rejects on success=false without throwing in onData', async () => {
    const {stream, ipc} = await createBoundProtocol();
    const promise = ipc.invoke(
      'EnableTracing',
      new protos.EnableTracingRequest({}),
    );

    expect(() =>
      stream.emitFrame(
        new protos.IPCFrame({
          requestId: 2,
          msgInvokeMethodReply: new protos.IPCFrame.InvokeMethodReply({
            success: false,
            hasMore: false,
          }),
        }),
      ),
    ).not.toThrow();

    await expect(promise).rejects.toThrow(/EnableTracing failed/);
  });

  test('ignores reply for unknown requestId', async () => {
    const {stream} = await createBoundProtocol();
    expect(() =>
      stream.emitFrame(
        new protos.IPCFrame({
          requestId: 999,
          msgInvokeMethodReply: new protos.IPCFrame.InvokeMethodReply({
            success: true,
            hasMore: false,
          }),
        }),
      ),
    ).not.toThrow();
  });

  test('close rejects pending calls and streaming decoders, resolves failSilently', async () => {
    const {ipc} = await createBoundProtocol();
    const enablePromise = ipc.invoke(
      'EnableTracing',
      new protos.EnableTracingRequest({}),
    );
    const flushPromise = ipc.invoke('Flush', new protos.FlushRequest({}));
    const readStream = ipc.invokeStreaming(
      'ReadBuffers',
      new protos.ReadBuffersRequest({}),
    );
    const readErr = vi.fn();
    readStream.onError = readErr;
    const statePromise = ipc.invokeStreaming(
      'QueryServiceState',
      new protos.QueryServiceStateRequest({}),
    ).promise;

    ipc.close();

    await expect(enablePromise).rejects.toThrow(/closed/);
    await expect(flushPromise).resolves.toBeInstanceOf(protos.FlushResponse);
    expect(readErr).toHaveBeenCalledTimes(1);
    await expect(statePromise).rejects.toThrow(/closed/);
  });

  test('ConsumerIpcTracingSession marks session ERRORED on EnableTracing failure', async () => {
    const {stream, ipc} = await createBoundProtocol();
    const res = await ConsumerIpcTracingSession.create({
      ipcFactory: async () => okResult(ipc),
      traceConfig: {},
    });
    expect(res.ok).toBe(true);
    if (!res.ok) return;
    const session = res.value;

    stream.emitFrame(
      new protos.IPCFrame({
        requestId: 2,
        msgInvokeMethodReply: new protos.IPCFrame.InvokeMethodReply({
          success: false,
          hasMore: false,
        }),
      }),
    );
    await new Promise((r) => setTimeout(r, 0));
    expect(session.state).toBe('ERRORED');
  });

  test('ConsumerIpcTracingSession snapshot returns error when ReadBuffers stream closes', async () => {
    const main = await createBoundProtocol();
    const snap = await createBoundProtocol();
    let calls = 0;
    const res = await ConsumerIpcTracingSession.create({
      ipcFactory: async () => okResult(++calls === 1 ? main.ipc : snap.ipc),
      traceConfig: {uniqueSessionName: 'test-session'},
    });
    expect(res.ok).toBe(true);
    if (!res.ok) return;

    const snapPromise = res.value.snapshot();
    await new Promise((r) => setTimeout(r, 0));
    snap.stream.emitFrame(
      new protos.IPCFrame({
        requestId: 2,
        msgInvokeMethodReply: new protos.IPCFrame.InvokeMethodReply({
          success: true,
          hasMore: false,
          replyProto: protos.CloneSessionResponse.encode(
            new protos.CloneSessionResponse({success: true}),
          ).finish(),
        }),
      }),
    );
    await new Promise((r) => setTimeout(r, 0));
    snap.stream.close();

    const snapRes = await snapPromise;
    expect(snapRes.ok).toBe(false);
  });
});
