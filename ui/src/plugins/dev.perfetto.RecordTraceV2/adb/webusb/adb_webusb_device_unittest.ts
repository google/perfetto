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

import {defer, type Deferred} from '../../../../base/deferred';
import {okResult} from '../../../../base/result';
import {encodeAdbMsg, parseAdbMsgHdr, type AdbMsgHdr} from '../adb_msg';
import type {AdbKeyManager} from './adb_key_manager';
import {AdbWebusbDevice} from './adb_webusb_device';

function encodeFrame(
  cmd: string,
  arg0: number,
  arg1: number,
  payload = new Uint8Array(0),
): DataView[] {
  const hdr = encodeAdbMsg(cmd, arg0, arg1, payload);
  const parts = [new DataView(hdr.buffer, hdr.byteOffset, hdr.byteLength)];
  if (payload.byteLength > 0) {
    parts.push(
      new DataView(payload.buffer, payload.byteOffset, payload.byteLength),
    );
  }
  return parts;
}

class FakeUsbDevice {
  serialNumber = 'TEST-SERIAL';
  opened = false;
  readonly configurations = [
    {
      configurationValue: 1,
      interfaces: [
        {
          interfaceNumber: 0,
          alternates: [
            {
              interfaceClass: 255,
              interfaceSubclass: 66,
              interfaceProtocol: 1,
              endpoints: [
                {
                  endpointNumber: 1,
                  type: 'bulk',
                  direction: 'in',
                  packetSize: 512,
                },
                {
                  endpointNumber: 2,
                  type: 'bulk',
                  direction: 'out',
                  packetSize: 512,
                },
              ],
            },
          ],
        },
      ],
    },
  ];
  readonly sentHeaders: AdbMsgHdr[] = [];
  private readonly rxQueue: Array<DataView | Error> = [];
  private rxWaiter?: Deferred<USBInTransferResult>;
  private pendingTxBytes = 0;

  pushRx(...items: Array<DataView | Error>): void {
    for (const item of items) {
      if (this.rxWaiter !== undefined) {
        const w = this.rxWaiter;
        this.rxWaiter = undefined;
        if (item instanceof Error) {
          w.reject(item);
        } else {
          w.resolve({status: 'ok', data: item} as USBInTransferResult);
        }
      } else {
        this.rxQueue.push(item);
      }
    }
  }

  async open(): Promise<void> {
    this.opened = true;
  }
  async close(): Promise<void> {
    this.opened = false;
  }
  async selectConfiguration(): Promise<void> {}
  async claimInterface(): Promise<void> {}

  async transferIn(): Promise<USBInTransferResult> {
    if (this.rxQueue.length > 0) {
      const item = this.rxQueue.shift()!;
      if (item instanceof Error) throw item;
      return {status: 'ok', data: item} as USBInTransferResult;
    }
    this.rxWaiter = defer<USBInTransferResult>();
    return this.rxWaiter;
  }

  async transferOut(
    _ep: number,
    data: BufferSource,
  ): Promise<USBOutTransferResult> {
    const view = ArrayBuffer.isView(data)
      ? new Uint8Array(data.buffer, data.byteOffset, data.byteLength)
      : new Uint8Array(data);
    if (this.pendingTxBytes > 0) {
      this.pendingTxBytes -= view.byteLength;
    } else if (view.byteLength === 24) {
      const hdr = parseAdbMsgHdr(
        new DataView(view.buffer, view.byteOffset, view.byteLength),
      );
      this.sentHeaders.push(hdr);
      this.pendingTxBytes = hdr.dataLen;
    }
    return {status: 'ok', bytesWritten: view.byteLength};
  }
}

const fakeKeyMgr = {
  getOrCreateKey: async () =>
    okResult({
      sign: () => new Uint8Array(0),
      getPublicKey: () => new Uint8Array(0),
    }),
} as unknown as AdbKeyManager;

async function connectDevice(): Promise<{
  usb: FakeUsbDevice;
  dev: AdbWebusbDevice;
}> {
  const usb = new FakeUsbDevice();
  usb.pushRx(...encodeFrame('CNXN', 0x01000001, 256 * 1024));
  const res = await AdbWebusbDevice.connect(
    usb as unknown as USBDevice,
    fakeKeyMgr,
  );
  if (!res.ok) throw new Error(res.error);
  usb.sentHeaders.length = 0;
  return {usb, dev: res.value};
}

describe('AdbWebusbDevice lifecycle', () => {
  test('closing in-flight stream unblocks queued writes on another stream', async () => {
    const {usb, dev} = await connectDevice();

    const s1Promise = dev.createStream('shell:a');
    usb.pushRx(...encodeFrame('OKAY', 10, 1));
    const s1Res = await s1Promise;
    expect(s1Res.ok).toBe(true);
    if (!s1Res.ok) return;

    const s2Promise = dev.createStream('shell:b');
    usb.pushRx(...encodeFrame('OKAY', 20, 2));
    const s2Res = await s2Promise;
    expect(s2Res.ok).toBe(true);
    if (!s2Res.ok) return;

    // Queue write on s1 (in-flight, no OKAY yet) then write on s2 (queued).
    const w1 = s1Res.value.write('one');
    const w2 = s2Res.value.write('two');

    // Close s1 remotely before OKAY arrives.
    usb.pushRx(...encodeFrame('CLSE', 10, 1));
    await w1;
    await new Promise((r) => setTimeout(r, 0));

    // s2's WRTE should now have been sent and can complete on OKAY.
    expect(usb.sentHeaders.some((h) => h.cmd === 'WRTE' && h.arg0 === 2)).toBe(
      true,
    );
    usb.pushRx(...encodeFrame('OKAY', 20, 2));
    await w2;

    dev.close();
    usb.pushRx(new Error('transfer was cancelled'));
  });

  test('disconnect resolves pending streams, pending writes, and notifies open streams', async () => {
    const {usb, dev} = await connectDevice();

    const s1Promise = dev.createStream('shell:a');
    usb.pushRx(...encodeFrame('OKAY', 10, 1));
    const s1Res = await s1Promise;
    if (!s1Res.ok) return;
    const onClose = vi.fn();
    s1Res.value.onClose = onClose;
    const writePromise = s1Res.value.write('pending');

    const pendingOpen = dev.createStream('shell:b');

    // Simulate abrupt USB disconnect while transferIn is active.
    dev.close();
    usb.pushRx(new Error('transfer was cancelled'));

    const openRes = await pendingOpen;
    expect(openRes.ok).toBe(false);
    await writePromise;
    expect(onClose).toHaveBeenCalledTimes(1);
  });

  test('replies CLSE on WRTE for unknown stream and tolerates spurious OKAY', async () => {
    const {usb, dev} = await connectDevice();

    usb.pushRx(...encodeFrame('WRTE', 99, 77, new Uint8Array([1, 2])));
    usb.pushRx(...encodeFrame('OKAY', 99, 77));
    await new Promise((r) => setTimeout(r, 0));

    expect(
      usb.sentHeaders.some(
        (h) => h.cmd === 'CLSE' && h.arg0 === 0 && h.arg1 === 99,
      ),
    ).toBe(true);
    expect(dev.connected).toBe(true);

    dev.close();
    usb.pushRx(new Error('transfer was cancelled'));
  });
});
