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

import {z} from 'zod';
import {ContextRegistry} from './context';
import {
  PostMessageBridge,
  type BridgeWindow,
  type PostMessageTarget,
  type TraceState,
} from './postmessage_bridge';
import {ToolRegistry} from './tools';

interface PostedMessage {
  readonly message: unknown;
  readonly targetOrigin: string;
}

function createFakeHostTarget() {
  const posted: PostedMessage[] = [];
  const target: PostMessageTarget = {
    postMessage(message: unknown, targetOrigin: string) {
      posted.push({message, targetOrigin});
    },
  };
  return {target, posted};
}

function createFakeWindow(opts: {
  readonly parent?: unknown;
  readonly opener?: unknown;
}) {
  const listeners = new Set<(event: MessageEvent) => void>();
  const selfObj = {};
  const hostWindow: BridgeWindow = {
    self: selfObj,
    parent: opts.parent ?? selfObj,
    opener: opts.opener ?? null,
    addEventListener(_type, listener) {
      listeners.add(listener);
    },
    removeEventListener(_type, listener) {
      listeners.delete(listener);
    },
  };
  const dispatch = (
    data: unknown,
    origin: string,
    source: unknown,
  ): Promise<void> => {
    const event = {data, origin, source} as MessageEvent;
    for (const listener of listeners) {
      listener(event);
    }
    return new Promise((resolve) => setTimeout(resolve, 0));
  };
  return {hostWindow, dispatch, listenerCount: () => listeners.size};
}

describe('PostMessageBridge', () => {
  test('handles ping, list_tools, call_tool, and get_context from trusted parent', async () => {
    const tools = new ToolRegistry();
    tools.registerTool({
      name: 'echo_msg',
      description: 'Echo a message back',
      shape: {
        text: z.string().describe('Text to echo'),
      },
      callback: async ({text}) => `echo:${text}`,
    });
    tools.registerTool({
      name: 'zoom_view',
      description: 'Zoom timeline viewport',
      mutating: true,
      shape: {},
      callback: async () => 'zoomed',
    });

    const context = new ContextRegistry();
    context.registerContextProvider({
      id: 'test#selection',
      description: 'Selection info',
      getContext: () => ({
        summary: 'Slice 42',
        data: {eventId: 42},
      }),
    });

    const host = createFakeHostTarget();
    const fakeWin = createFakeWindow({parent: host.target});
    let redraws = 0;
    const state: TraceState = {
      hasTrace: true,
      traceReady: true,
      traceTitle: 'demo.pftrace',
    };

    const bridge = new PostMessageBridge({
      getTools: () => tools,
      getContext: () => context,
      getTraceState: () => state,
      hostWindow: fakeWin.hostWindow,
      isOriginTrusted: (origin) => origin === 'http://127.0.0.1:43210',
      onAfterToolCall: () => {
        redraws++;
      },
    });

    const origin = 'http://127.0.0.1:43210';

    await fakeWin.dispatch(
      {perfettoIgnore: true, perfettoIntelletto: {id: 1, method: 'ping'}},
      origin,
      host.target,
    );
    expect(host.posted[0]).toEqual({
      targetOrigin: origin,
      message: {
        perfettoIntelletto: {
          id: 1,
          result: {
            ready: true,
            hasTrace: true,
            traceReady: true,
            traceTitle: 'demo.pftrace',
            toolCount: 2,
          },
        },
      },
    });

    await fakeWin.dispatch(
      {
        perfettoIgnore: true,
        perfettoIntelletto: {
          id: 2,
          method: 'list_tools',
          params: {filter: 'echo'},
        },
      },
      origin,
      host.target,
    );
    expect(host.posted[1]?.targetOrigin).toBe(origin);
    const listResp = (
      host.posted[1]?.message as {
        perfettoIntelletto: {
          id: number;
          result: {tools: Array<{name: string; inputSchema?: unknown}>};
        };
      }
    ).perfettoIntelletto;
    expect(listResp.id).toBe(2);
    expect(listResp.result.tools.map((t) => t.name)).toEqual(['echo_msg']);
    expect(listResp.result.tools[0]?.inputSchema).toBeDefined();

    await fakeWin.dispatch(
      {
        perfettoIgnore: true,
        perfettoIntelletto: {
          id: 'call-1',
          method: 'call_tool',
          params: {name: 'echo_msg', arguments: {text: 'hello'}},
        },
      },
      origin,
      host.target,
    );
    expect(host.posted[2]).toEqual({
      targetOrigin: origin,
      message: {
        perfettoIntelletto: {
          id: 'call-1',
          result: {result: 'echo:hello'},
        },
      },
    });
    expect(redraws).toBe(1);

    await fakeWin.dispatch(
      {
        perfettoIgnore: true,
        perfettoIntelletto: {id: 4, method: 'get_context'},
      },
      origin,
      host.target,
    );
    expect(host.posted[3]).toEqual({
      targetOrigin: origin,
      message: {
        perfettoIntelletto: {
          id: 4,
          result: {
            hasTrace: true,
            traceReady: true,
            traceTitle: 'demo.pftrace',
            items: [
              {
                id: 'test#selection',
                label: 'Slice 42',
                payload: '{"eventId":42}',
              },
            ],
            descriptions: ['Selection info'],
          },
        },
      },
    });

    bridge[Symbol.dispose]();
    expect(fakeWin.listenerCount()).toBe(0);
  });

  test('rejects untrusted origins and ignores non-host sources', async () => {
    const tools = new ToolRegistry();
    const context = new ContextRegistry();
    const host = createFakeHostTarget();
    const stranger = createFakeHostTarget();
    const fakeWin = createFakeWindow({parent: host.target});

    const bridge = new PostMessageBridge({
      getTools: () => tools,
      getContext: () => context,
      getTraceState: () => ({hasTrace: false, traceReady: false}),
      hostWindow: fakeWin.hostWindow,
      isOriginTrusted: () => false,
    });

    // Stranger source is ignored completely.
    await fakeWin.dispatch(
      {perfettoIgnore: true, perfettoIntelletto: {id: 1, method: 'ping'}},
      'https://evil.example',
      stranger.target,
    );
    expect(stranger.posted).toHaveLength(0);

    // Untrusted parent gets an error reply and is not subscribed.
    await fakeWin.dispatch(
      {perfettoIgnore: true, perfettoIntelletto: {id: 2, method: 'ping'}},
      'https://evil.example',
      host.target,
    );
    expect(host.posted).toHaveLength(1);
    expect(host.posted[0]?.message).toEqual({
      perfettoIntelletto: {
        id: 2,
        error: {
          message:
            'Origin "https://evil.example" is not trusted for Intelletto postMessage API',
        },
      },
    });

    bridge.notifyStateChanged();
    expect(host.posted).toHaveLength(1);
    bridge[Symbol.dispose]();
  });

  test('pushes state_changed notifications and reports errors when no trace loaded', async () => {
    const tools = new ToolRegistry();
    const context = new ContextRegistry();
    const opener = createFakeHostTarget();
    const fakeWin = createFakeWindow({opener: opener.target});
    let state: TraceState = {hasTrace: false, traceReady: false};

    const bridge = new PostMessageBridge({
      getTools: () => tools,
      getContext: () => context,
      getTraceState: () => state,
      hostWindow: fakeWin.hostWindow,
      isOriginTrusted: () => true,
    });

    await fakeWin.dispatch(
      {
        perfettoIgnore: true,
        perfettoIntelletto: {
          id: 1,
          method: 'call_tool',
          params: {name: 'run_query', arguments: {sql: 'SELECT 1'}},
        },
      },
      'http://127.0.0.1:9999',
      opener.target,
    );
    expect(opener.posted[0]?.message).toEqual({
      perfettoIntelletto: {
        id: 1,
        error: {message: 'No trace is currently loaded in Perfetto UI'},
      },
    });

    state = {hasTrace: true, traceReady: true, traceTitle: 'loaded.pftrace'};
    bridge.notifyStateChanged();
    expect(opener.posted[1]).toEqual({
      targetOrigin: 'http://127.0.0.1:9999',
      message: {
        perfettoIntelletto: {
          type: 'state_changed',
          hasTrace: true,
          traceReady: true,
          traceTitle: 'loaded.pftrace',
          toolCount: 0,
        },
      },
    });

    bridge[Symbol.dispose]();
  });
});
