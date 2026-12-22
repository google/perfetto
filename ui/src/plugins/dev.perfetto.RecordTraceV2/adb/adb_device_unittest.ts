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

import {defer} from '../../../base/deferred';
import {okResult, type Result} from '../../../base/result';
import {utf8Encode} from '../../../base/string_utils';
import {ByteStream} from '../interfaces/byte_stream';
import {AdbDevice} from './adb_device';

class FakeByteStream extends ByteStream {
  closed = false;
  get connected(): boolean {
    return !this.closed;
  }
  async write(): Promise<void> {}
  close(): void {
    this.closed = true;
  }
}

class FakeAdbDevice extends AdbDevice {
  constructor(
    private readonly openStream: (svc: string) => Promise<Result<ByteStream>>,
  ) {
    super();
  }
  createStream(svc: string): Promise<Result<ByteStream>> {
    return this.openStream(svc);
  }
  close(): void {}
}

describe('AdbDevice.shell', () => {
  afterEach(() => {
    vi.useRealTimers();
  });

  test('returns trimmed stdout on close', async () => {
    const stream = new FakeByteStream();
    const dev = new FakeAdbDevice(async () => okResult(stream));

    const promise = dev.shell('echo hi');
    await new Promise((r) => setTimeout(r, 0));
    stream.onData(utf8Encode('hi\n'));
    stream.onClose();

    const res = await promise;
    expect(res).toEqual(okResult('hi'));
  });

  test('times out and closes open stream', async () => {
    vi.useFakeTimers();
    const stream = new FakeByteStream();
    const dev = new FakeAdbDevice(async () => okResult(stream));

    const promise = dev.shell('sleep 10', 100);
    await vi.advanceTimersByTimeAsync(100);

    const res = await promise;
    expect(res.ok).toBe(false);
    expect(stream.closed).toBe(true);
  });

  test('times out while opening stream and closes late stream', async () => {
    vi.useFakeTimers();
    const openDeferred = defer<Result<ByteStream>>();
    const dev = new FakeAdbDevice(() => openDeferred);

    const promise = dev.shell('getprop', 100);
    await vi.advanceTimersByTimeAsync(100);

    const res = await promise;
    expect(res.ok).toBe(false);

    const lateStream = new FakeByteStream();
    openDeferred.resolve(okResult(lateStream));
    await Promise.resolve();
    expect(lateStream.closed).toBe(true);
  });
});
