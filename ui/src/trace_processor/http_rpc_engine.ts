// Copyright (C) 2019 The Android Open Source Project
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

import protos from '../protos';
import {fetchWithTimeout} from '../base/http_utils';
import {reportError} from '../base/logging';
import {assertIsArrayBufferView, ensureExists} from '../base/assert';
import {EngineBase} from '../trace_processor/engine';

const RPC_CONNECT_TIMEOUT_MS = 2000;

export interface HttpRpcState {
  connected: boolean;
  status?: protos.StatusResult;
  failure?: string;
}

export class HttpRpcEngine extends EngineBase {
  readonly mode = 'HTTP_RPC';
  readonly id: string;
  private requestQueue = new Array<Uint8Array<ArrayBuffer>>();
  private httpQueue = new Array<Uint8Array<ArrayBuffer>>();
  private isSendingHttp = false;
  private websocket?: WebSocket;
  private connected = false;
  private disposed = false;
  private queue: Blob[] = [];
  private isProcessingQueue = false;

  // Can be changed by frontend/index.ts when passing ?rpc_port=1234 .
  static rpcPort = '9001';
  // Same-origin proxy base path (e.g. /tp-rpc/<id>), set via ?rpc_base=... .
  static rpcBase = '';

  constructor(id: string) {
    super();
    this.id = id;
  }

  rpcSendRequestBytes(data: Uint8Array): void {
    assertIsArrayBufferView(data);
    if (this.disposed) return;
    // When talking through a same-origin HTTP proxy (?rpc_base=...), use plain
    // HTTP POST /rpc instead of WebSocket so reverse proxies that restrict or
    // break WebSocket upgrades work seamlessly.
    if (HttpRpcEngine.rpcBase) {
      this.httpQueue.push(data.slice());
      void this.drainHttpQueue();
      return;
    }
    if (this.websocket === undefined) {
      const wsUrl = `ws://${HttpRpcEngine.hostAndPort}/websocket`;
      this.websocket = new WebSocket(wsUrl);
      this.websocket.onopen = () => this.onWebsocketConnected();
      this.websocket.onmessage = (e) => this.onWebsocketMessage(e);
      this.websocket.onclose = (e) => this.onWebsocketClosed(e);
      this.websocket.onerror = (e) =>
        super.fail(
          `WebSocket error rs=${(e.target as WebSocket)?.readyState} (ERR:ws)`,
        );
    }

    if (this.connected) {
      this.websocket.send(data);
    } else {
      this.requestQueue.push(data); // onWebsocketConnected() will flush this.
    }
  }

  private async drainHttpQueue(): Promise<void> {
    if (this.isSendingHttp) return;
    this.isSendingHttp = true;
    const rpcUrl = `${window.location.origin}${HttpRpcEngine.rpcBase}/rpc`;
    try {
      while (!this.disposed && this.httpQueue.length > 0) {
        const resp = await fetch(rpcUrl, {
          method: 'POST',
          body: this.httpQueue.shift()!,
          cache: 'no-cache',
          headers: {'Content-Type': 'application/x-protobuf'},
        }).catch((e) => {
          if (!this.disposed) super.fail(`HTTP RPC fetch failed: ${e}`);
          return undefined;
        });
        if (!resp) return;
        if (!resp.ok) {
          const detail = await resp.text().catch(() => '');
          super.fail(`HTTP RPC error ${resp.status}: ${detail.slice(0, 200)}`);
          return;
        }
        const buf = new Uint8Array(await resp.arrayBuffer());
        if (buf.length > 0 && !this.disposed) super.onRpcResponseBytes(buf);
      }
    } finally {
      this.isSendingHttp = false;
    }
  }

  private onWebsocketConnected() {
    for (;;) {
      const queuedMsg = this.requestQueue.shift();
      if (queuedMsg === undefined) break;
      ensureExists(this.websocket).send(queuedMsg);
    }
    this.connected = true;
  }

  private onWebsocketClosed(e: CloseEvent) {
    if (this.disposed) return;
    if (e.code === 1006 && this.connected) {
      // On macbooks the act of closing the lid / suspending often causes socket
      // disconnections. Try to gracefully re-connect.
      console.log('Websocket closed, reconnecting');
      this.websocket = undefined;
      this.connected = false;
      this.rpcSendRequestBytes(new Uint8Array()); // Triggers a reconnection.
    } else {
      super.fail(`Websocket closed (${e.code}: ${e.reason}) (ERR:ws)`);
    }
  }

  private onWebsocketMessage(e: MessageEvent) {
    const blob = ensureExists(e.data as Blob);
    this.queue.push(blob);
    this.processQueue();
  }

  private async processQueue() {
    if (this.isProcessingQueue) return;
    this.isProcessingQueue = true;
    while (this.queue.length > 0) {
      try {
        const blob = ensureExists(this.queue.shift());
        const buf = await blob.arrayBuffer();
        super.onRpcResponseBytes(new Uint8Array(buf));
      } catch (e) {
        reportError(e);
      }
    }
    this.isProcessingQueue = false;
  }

  static async checkConnection(): Promise<HttpRpcState> {
    const RPC_URL = HttpRpcEngine.rpcBase
      ? `${window.location.origin}${HttpRpcEngine.rpcBase}/`
      : `http://${HttpRpcEngine.hostAndPort}/`;
    const httpRpcState: HttpRpcState = {connected: false};
    console.info(
      `It's safe to ignore the ERR_CONNECTION_REFUSED on ${RPC_URL} below. ` +
        `That might happen while probing the external native accelerator. The ` +
        `error is non-fatal and unlikely to be the culprit for any UI bug.`,
    );
    try {
      const resp = await fetchWithTimeout(
        RPC_URL + 'status',
        {method: 'post', cache: 'no-cache'},
        RPC_CONNECT_TIMEOUT_MS,
      );
      if (resp.status !== 200) {
        httpRpcState.failure = `${resp.status} - ${resp.statusText}`;
      } else {
        const buf = new Uint8Array(await resp.arrayBuffer());
        // Decode the response buffer first. If decoding is successful, update the connection state.
        // This ensures that the connection state is only set to true if the data is correctly parsed.
        httpRpcState.status = protos.StatusResult.decode(buf);
        httpRpcState.connected = true;
      }
    } catch (err) {
      httpRpcState.failure = `${err}`;
    }
    return httpRpcState;
  }

  static get hostAndPort() {
    return `127.0.0.1:${HttpRpcEngine.rpcPort}`;
  }

  [Symbol.dispose]() {
    this.disposed = true;
    this.connected = false;
    const websocket = this.websocket;
    this.websocket = undefined;
    websocket?.close();
  }
}
