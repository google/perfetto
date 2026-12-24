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

// Exposes Intelletto's ToolRegistry and ContextRegistry over window.postMessage
// to a trusted embedding host (window.parent) or opener (window.opener).
// Requests include `perfettoIgnore: true` so the core trace-loading
// postMessageHandler ignores them cleanly without warnings.

import m from 'mithril';
import {z} from 'zod';
import {assertUnreachable} from '../../base/assert';
import {isTrustedOrigin} from '../../base/trusted_origins';
import type {ContextRegistry} from './context';
import type {ToolDef, ToolRegistry} from './tools';

export interface PostMessageTarget {
  postMessage(message: unknown, targetOrigin: string): void;
}

export interface BridgeWindow {
  readonly self: unknown;
  readonly parent: unknown;
  readonly opener: unknown;
  addEventListener(
    type: 'message',
    listener: (event: MessageEvent) => void,
  ): void;
  removeEventListener(
    type: 'message',
    listener: (event: MessageEvent) => void,
  ): void;
}

export interface TraceState {
  readonly hasTrace: boolean;
  readonly traceReady: boolean;
  readonly traceTitle?: string;
}

export interface PostMessageBridgeOptions {
  readonly getTools: () => ToolRegistry;
  readonly getContext: () => ContextRegistry;
  readonly getTraceState: () => TraceState;
  readonly hostWindow?: BridgeWindow;
  readonly isOriginTrusted?: (origin: string) => boolean;
  readonly onAfterToolCall?: () => void;
}

const REQUEST_ID_SCHEMA = z.union([z.string(), z.number()]);

const PING_REQUEST_SCHEMA = z.object({
  id: REQUEST_ID_SCHEMA,
  method: z.literal('ping'),
  params: z.record(z.string(), z.unknown()).optional(),
});

const LIST_TOOLS_REQUEST_SCHEMA = z.object({
  id: REQUEST_ID_SCHEMA,
  method: z.literal('list_tools'),
  params: z
    .object({
      filter: z.string().optional(),
      includeSchemas: z.boolean().optional(),
    })
    .optional(),
});

const CALL_TOOL_REQUEST_SCHEMA = z.object({
  id: REQUEST_ID_SCHEMA,
  method: z.literal('call_tool'),
  params: z.object({
    name: z.string().min(1),
    arguments: z.record(z.string(), z.unknown()).optional(),
  }),
});

const GET_CONTEXT_REQUEST_SCHEMA = z.object({
  id: REQUEST_ID_SCHEMA,
  method: z.literal('get_context'),
  params: z.record(z.string(), z.unknown()).optional(),
});

const REQUEST_SCHEMA = z.discriminatedUnion('method', [
  PING_REQUEST_SCHEMA,
  LIST_TOOLS_REQUEST_SCHEMA,
  CALL_TOOL_REQUEST_SCHEMA,
  GET_CONTEXT_REQUEST_SCHEMA,
]);

type BridgeRequest = z.infer<typeof REQUEST_SCHEMA>;

const ENVELOPE_SCHEMA = z.object({
  perfettoIntelletto: z.record(z.string(), z.unknown()),
});

interface SerializedTool {
  readonly name: string;
  readonly description: string;
  readonly mutating: boolean;
  readonly inputSchema?: Record<string, unknown>;
}

function serializeTool(tool: ToolDef, includeSchemas: boolean): SerializedTool {
  if (!includeSchemas) {
    return {
      name: tool.name,
      description: tool.description,
      mutating: tool.mutating,
    };
  }
  return {
    name: tool.name,
    description: tool.description,
    mutating: tool.mutating,
    inputSchema: {...z.toJSONSchema(tool.inputSchema)},
  };
}

function isPostMessageTarget(value: unknown): value is PostMessageTarget {
  return (
    typeof value === 'object' &&
    value !== null &&
    'postMessage' in value &&
    typeof (value as {postMessage: unknown}).postMessage === 'function'
  );
}

interface Subscriber {
  readonly target: PostMessageTarget;
  readonly origin: string;
}

export class PostMessageBridge implements Disposable {
  private readonly hostWindow: BridgeWindow;
  private readonly isOriginTrusted: (origin: string) => boolean;
  private readonly onAfterToolCall: () => void;
  private readonly getTools: () => ToolRegistry;
  private readonly getContext: () => ContextRegistry;
  private readonly getTraceState: () => TraceState;
  private subscriber?: Subscriber;
  private readonly boundHandler: (event: MessageEvent) => void;

  constructor(opts: PostMessageBridgeOptions) {
    this.getTools = opts.getTools;
    this.getContext = opts.getContext;
    this.getTraceState = opts.getTraceState;
    this.hostWindow = opts.hostWindow ?? window;
    this.isOriginTrusted = opts.isOriginTrusted ?? isTrustedOrigin;
    this.onAfterToolCall = opts.onAfterToolCall ?? (() => m.redraw());
    this.boundHandler = (event) => {
      void this.onMessage(event);
    };
    this.hostWindow.addEventListener('message', this.boundHandler);
  }

  /** Notify the connected host that trace/tool availability changed. */
  notifyStateChanged(): void {
    const sub = this.subscriber;
    if (sub === undefined) return;
    const state = this.getTraceState();
    try {
      sub.target.postMessage(
        {
          perfettoIntelletto: {
            type: 'state_changed',
            hasTrace: state.hasTrace,
            traceReady: state.traceReady,
            traceTitle: state.traceTitle,
            toolCount: this.getTools().list().length,
          },
        },
        sub.origin,
      );
    } catch {
      // Host window closed or navigated away.
      this.subscriber = undefined;
    }
  }

  [Symbol.dispose](): void {
    this.hostWindow.removeEventListener('message', this.boundHandler);
    this.subscriber = undefined;
  }

  private isAllowedSource(source: unknown): source is PostMessageTarget {
    if (!isPostMessageTarget(source)) return false;
    const fromParent =
      this.hostWindow.parent !== this.hostWindow.self &&
      source === this.hostWindow.parent;
    const fromOpener =
      this.hostWindow.opener !== null &&
      this.hostWindow.opener !== undefined &&
      source === this.hostWindow.opener;
    return fromParent || fromOpener;
  }

  private async onMessage(event: MessageEvent): Promise<void> {
    const envelope = ENVELOPE_SCHEMA.safeParse(event.data);
    if (!envelope.success) return;

    if (!this.isAllowedSource(event.source)) return;
    const source = event.source;
    const origin = event.origin;
    const rawPayload = envelope.data.perfettoIntelletto;
    const rawId = REQUEST_ID_SCHEMA.safeParse(rawPayload['id']);

    if (!this.isOriginTrusted(origin)) {
      if (rawId.success) {
        this.replyError(
          source,
          origin,
          rawId.data,
          `Origin "${origin}" is not trusted for Intelletto postMessage API`,
        );
      }
      return;
    }

    const parsed = REQUEST_SCHEMA.safeParse(rawPayload);
    if (!parsed.success) {
      if (rawId.success) {
        this.replyError(
          source,
          origin,
          rawId.data,
          `Invalid Intelletto request: ${parsed.error.message}`,
        );
      }
      return;
    }

    this.subscriber = {target: source, origin};
    const req = parsed.data;
    try {
      const result = await this.dispatch(req);
      source.postMessage({perfettoIntelletto: {id: req.id, result}}, origin);
    } catch (err) {
      const message = err instanceof Error ? err.message : String(err);
      this.replyError(source, origin, req.id, message);
    }
  }

  private replyError(
    target: PostMessageTarget,
    origin: string,
    id: string | number,
    message: string,
  ): void {
    target.postMessage({perfettoIntelletto: {id, error: {message}}}, origin);
  }

  private async dispatch(req: BridgeRequest): Promise<unknown> {
    switch (req.method) {
      case 'ping': {
        const state = this.getTraceState();
        return {
          ready: true,
          hasTrace: state.hasTrace,
          traceReady: state.traceReady,
          traceTitle: state.traceTitle,
          toolCount: this.getTools().list().length,
        };
      }
      case 'list_tools': {
        const state = this.getTraceState();
        const filter = req.params?.filter?.trim().toLowerCase();
        const includeSchemas = req.params?.includeSchemas ?? true;
        const tools = this.getTools()
          .list()
          .filter((tool) => {
            if (filter === undefined || filter === '') return true;
            return (
              tool.name.toLowerCase().includes(filter) ||
              tool.description.toLowerCase().includes(filter)
            );
          })
          .map((tool) => serializeTool(tool, includeSchemas));
        return {
          hasTrace: state.hasTrace,
          traceReady: state.traceReady,
          traceTitle: state.traceTitle,
          tools,
        };
      }
      case 'call_tool': {
        const state = this.getTraceState();
        if (!state.hasTrace) {
          throw new Error('No trace is currently loaded in Perfetto UI');
        }
        const output = await this.getTools().call(
          req.params.name,
          req.params.arguments ?? {},
        );
        this.onAfterToolCall();
        return {result: output};
      }
      case 'get_context': {
        const state = this.getTraceState();
        const ctx = this.getContext();
        return {
          hasTrace: state.hasTrace,
          traceReady: state.traceReady,
          traceTitle: state.traceTitle,
          items: ctx.buildContextItems(),
          descriptions: ctx.descriptions(),
        };
      }
      default:
        assertUnreachable(req);
    }
  }
}
