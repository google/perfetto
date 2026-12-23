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

import {WdpWebSocketStream} from './wdp_websocket_stream ';

describe('WdpWebSocketStream', () => {
  test('closes stream instead of throwing on invalid JSON schema', async () => {
    const close = vi.fn();
    const sock = {
      binaryType: '',
      onclose: null as (() => void) | null,
      onmessage: null as ((e: MessageEvent) => Promise<void>) | null,
      readyState: 1,
      send: vi.fn(),
      close,
    };
    const stream = new WdpWebSocketStream(sock as unknown as WebSocket);
    const onData = vi.fn();
    stream.onData = onData;

    await sock.onmessage?.({
      data: JSON.stringify({unexpected: 1}),
    } as MessageEvent);

    expect(close).toHaveBeenCalledTimes(1);
    expect(onData).not.toHaveBeenCalled();
  });
});
