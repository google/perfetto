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

// The websocket connection to tools/agent_bridge, the local process that runs
// the user's agent CLIs. See that script for the wire protocol.

export const BRIDGE_PROTOCOL_VERSION = 1;

export interface BridgeModel {
  readonly id: string;
  readonly label: string;
}

export interface BridgeAgent {
  readonly id: string;
  readonly label: string;
  readonly available: boolean;
  readonly models?: readonly BridgeModel[];
  readonly note?: string;
}

export interface BridgeHello {
  readonly version: number;
  readonly agents: readonly BridgeAgent[];
}

// Events the bridge sends for one session.
export type BridgeEvent =
  | {readonly type: 'text' | 'thought'; readonly text: string}
  | {
      readonly type: 'tool-call';
      readonly callId: string;
      readonly name: string;
      readonly args: Record<string, unknown>;
    }
  | {
      readonly type: 'usage';
      readonly inputTokens?: number;
      readonly outputTokens?: number;
      readonly totalTokens?: number;
    }
  | {
      readonly type: 'turn-end';
      readonly reason: 'end' | 'interrupted' | 'error';
      readonly error?: string;
    };

// Messages the UI sends for one session.
export type BridgeRequest =
  | {
      readonly type: 'open';
      readonly sid: string;
      readonly agent: string;
      readonly model: string;
      readonly systemPrompt: string;
      readonly tools: readonly {
        readonly name: string;
        readonly description: string;
        readonly inputSchema: Record<string, unknown>;
      }[];
    }
  | {readonly type: 'user'; readonly sid: string; readonly text: string}
  | {
      readonly type: 'tool-results';
      readonly sid: string;
      readonly results: readonly {
        readonly callId: string;
        readonly text: string;
        readonly isError: boolean;
      }[];
    }
  | {readonly type: 'interrupt' | 'close'; readonly sid: string};

type SessionListener = (evt: BridgeEvent) => void;

export class BridgeClient {
  private ws?: WebSocket;
  private connecting?: Promise<BridgeHello>;
  private readonly listeners = new Map<string, SessionListener>();

  constructor(
    private readonly url: () => string,
    private readonly onConnectionChange: (hello?: BridgeHello) => void,
  ) {}

  get connected(): boolean {
    return this.ws?.readyState === WebSocket.OPEN;
  }

  // Connect (or return the live connection's handshake). Rejects if the bridge
  // isn't running or refuses this page's origin.
  connect(): Promise<BridgeHello> {
    if (this.connecting) return this.connecting;
    this.connecting = new Promise<BridgeHello>((resolve, reject) => {
      let ws: WebSocket;
      try {
        ws = new WebSocket(this.url());
      } catch (e) {
        reject(e);
        return;
      }
      let hello: BridgeHello | undefined;
      ws.onopen = () => ws.send(JSON.stringify({type: 'hello'}));
      ws.onmessage = (e) => {
        const msg = JSON.parse(String(e.data));
        if (msg.type === 'hello') {
          hello = msg as BridgeHello;
          this.ws = ws;
          resolve(hello);
          this.onConnectionChange(hello);
          return;
        }
        if (msg.type === 'error' && msg.sid === undefined) {
          console.warn('agent bridge:', msg.message);
          return;
        }
        this.listeners.get(msg.sid)?.(msg as BridgeEvent);
      };
      ws.onclose = () => {
        this.connecting = undefined;
        if (hello === undefined) {
          reject(new Error(`Could not connect to ${this.url()}`));
          return;
        }
        this.ws = undefined;
        // Every session's agent died with the connection.
        for (const listener of this.listeners.values()) {
          listener({
            type: 'turn-end',
            reason: 'error',
            error: 'Lost the connection to the agent bridge.',
          });
        }
        this.listeners.clear();
        this.onConnectionChange(undefined);
      };
    });
    return this.connecting;
  }

  listen(sid: string, listener: SessionListener): void {
    this.listeners.set(sid, listener);
  }

  unlisten(sid: string): void {
    this.listeners.delete(sid);
  }

  send(msg: BridgeRequest): void {
    this.ws?.send(JSON.stringify(msg));
  }
}
