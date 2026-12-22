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
import {encodeAdbMsg, parseAdbMsgHdr} from '../adb_msg';
import type {AdbKeyManager} from './adb_key_manager';
import {AdbWebusbDevice} from './adb_webusb_device';
import {getAdbWebUsbInterface} from './adb_webusb_utils';

function makeUsbConfig(rxPacketSize = 64, txPacketSize = 64) {
  return [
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
                  packetSize: rxPacketSize,
                },
                {
                  endpointNumber: 2,
                  type: 'bulk',
                  direction: 'out',
                  packetSize: txPacketSize,
                },
              ],
            },
          ],
        },
      ],
    },
  ];
}

function toView(bytes: Uint8Array): DataView {
  return new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
}

class FakeUsbDevice {
  serialNumber = 'TEST-SERIAL';
  opened = false;
  readonly configurations;
  readonly txLengths: number[] = [];
  readonly rxReqLengths: number[] = [];
  private readonly rxQueue: Array<DataView | Error> = [];
  private rxWaiter?: Deferred<USBInTransferResult>;
  txOutGate?: () => Promise<void>;
  readonly txPayloads: Uint8Array[] = [];

  constructor(rxPacketSize = 64, txPacketSize = 64) {
    this.configurations = makeUsbConfig(rxPacketSize, txPacketSize);
  }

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

  async transferIn(_ep: number, len: number): Promise<USBInTransferResult> {
    this.rxReqLengths.push(len);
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
    if (this.txOutGate !== undefined) {
      await this.txOutGate();
    }
    const view = ArrayBuffer.isView(data)
      ? new Uint8Array(data.buffer, data.byteOffset, data.byteLength)
      : new Uint8Array(data);
    this.txLengths.push(view.byteLength);
    this.txPayloads.push(view.slice());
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

describe('AdbWebusbDevice framing', () => {
  test('defaults zero packet sizes to 512', () => {
    const usb = new FakeUsbDevice(0, 0);
    const iface = getAdbWebUsbInterface(usb as unknown as USBDevice);
    expect(iface?.rxPacketSize).toBe(512);
    expect(iface?.txPacketSize).toBe(512);
  });

  test('rounds RX reads to rxPacketSize, skips ZLPs, and reassembles multi-chunk payloads', async () => {
    const usb = new FakeUsbDevice(64, 64);
    const payload = new Uint8Array([1, 2, 3, 4, 5, 6]);
    // Leading ZLP before CNXN header.
    usb.pushRx(
      new DataView(new ArrayBuffer(0)),
      toView(encodeAdbMsg('CNXN', 0x01000001, 1024, new Uint8Array(0))),
    );
    const res = await AdbWebusbDevice.connect(
      usb as unknown as USBDevice,
      fakeKeyMgr,
    );
    expect(res.ok).toBe(true);
    if (!res.ok) return;
    const dev = res.value;

    const sPromise = dev.createStream('shell:cat');
    usb.pushRx(toView(encodeAdbMsg('OKAY', 10, 1, new Uint8Array(0))));
    const sRes = await sPromise;
    expect(sRes.ok).toBe(true);
    if (!sRes.ok) return;

    const received = defer<Uint8Array>();
    sRes.value.onData = (d) => received.resolve(d);

    // Send WRTE header followed by 2 chunks of payload (with an intervening ZLP).
    usb.pushRx(
      toView(encodeAdbMsg('WRTE', 10, 1, payload)),
      toView(payload.subarray(0, 2)),
      new DataView(new ArrayBuffer(0)),
      toView(payload.subarray(2, 6)),
    );

    const got = await received;
    expect(Array.from(got)).toEqual([1, 2, 3, 4, 5, 6]);
    expect(usb.rxReqLengths.every((n) => n % 64 === 0)).toBe(true);

    dev.close();
    usb.pushRx(new Error('transfer was cancelled'));
  });

  test('sends only subarray chunk bytes for multi-chunk writes and serializes TX', async () => {
    const usb = new FakeUsbDevice(64, 64);
    // maxPayload = 4 so a 6-byte write splits into [4, 2] subarrays.
    usb.pushRx(toView(encodeAdbMsg('CNXN', 0x01000001, 4, new Uint8Array(0))));
    const res = await AdbWebusbDevice.connect(
      usb as unknown as USBDevice,
      fakeKeyMgr,
    );
    expect(res.ok).toBe(true);
    if (!res.ok) return;
    const dev = res.value;

    const sPromise = dev.createStream('shell:cat');
    usb.pushRx(toView(encodeAdbMsg('OKAY', 10, 1, new Uint8Array(0))));
    const sRes = await sPromise;
    expect(sRes.ok).toBe(true);
    if (!sRes.ok) return;

    usb.txLengths.length = 0;
    usb.txPayloads.length = 0;

    // Gate each transferOut briefly to confirm sequential header/payload order.
    let inFlight = 0;
    let maxInFlight = 0;
    usb.txOutGate = async () => {
      inFlight++;
      maxInFlight = Math.max(maxInFlight, inFlight);
      await Promise.resolve();
      inFlight--;
    };

    const writePromise = sRes.value.write(
      new Uint8Array([10, 20, 30, 40, 50, 60]),
    );
    await new Promise((r) => setTimeout(r, 0));

    // First chunk must be header (24) + 4 bytes (not the full 6-byte buffer).
    expect(usb.txLengths).toEqual([24, 4]);
    expect(Array.from(usb.txPayloads[1]!)).toEqual([10, 20, 30, 40]);

    usb.pushRx(toView(encodeAdbMsg('OKAY', 10, 1, new Uint8Array(0))));
    await new Promise((r) => setTimeout(r, 0));

    // Second chunk must be header (24) + 2 bytes.
    expect(usb.txLengths).toEqual([24, 4, 24, 2]);
    expect(parseAdbMsgHdr(toView(usb.txPayloads[2]!)).dataLen).toBe(2);
    expect(Array.from(usb.txPayloads[3]!)).toEqual([50, 60]);
    expect(maxInFlight).toBe(1);

    usb.pushRx(toView(encodeAdbMsg('OKAY', 10, 1, new Uint8Array(0))));
    await writePromise;

    dev.close();
    usb.pushRx(new Error('transfer was cancelled'));
  });
});
