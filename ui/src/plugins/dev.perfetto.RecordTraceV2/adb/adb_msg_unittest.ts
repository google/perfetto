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

import {encodeAdbMsg, parseAdbMsgHdr} from './adb_msg';

describe('parseAdbMsgHdr', () => {
  test('respects DataView byteOffset when reading cmd', () => {
    const encoded = encodeAdbMsg('CNXN', 0x01000000, 4096, new Uint8Array(0));
    const padded = new Uint8Array(encoded.byteLength + 8);
    padded.fill(0x58); // 'X'
    padded.set(encoded, 8);

    const hdr = parseAdbMsgHdr(
      new DataView(padded.buffer, 8, encoded.byteLength),
    );
    expect(hdr.cmd).toBe('CNXN');
    expect(hdr.arg0).toBe(0x01000000);
    expect(hdr.arg1).toBe(4096);
    expect(hdr.dataLen).toBe(0);
  });
});
