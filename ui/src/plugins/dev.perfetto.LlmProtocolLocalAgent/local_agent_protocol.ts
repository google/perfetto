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

// The 'local-agent' protocol: runs a conversation in an agent CLI on the
// user's machine (Claude Code, Codex, Gemini CLI, Antigravity) through
// tools/agent_bridge, using the CLI's own login instead of an API key.
//
// The agent keeps its own context, so this is a session-only protocol. The UI
// still runs the conversation: the agent's only tools are the UI's, and when
// the model calls one the bridge holds the call open until the UI sends back
// the result. To the UI that looks like any other model: the turn ends with
// `stop: 'tool-calls'`, and the next send() carries the results.

import {uuidv4} from '../../base/uuid';
import {zodToJsonSchema} from '../dev.perfetto.Llm/json_schema';
import type {
  Message,
  Protocol,
  Session,
  SessionOptions,
  StreamEvent,
  ToolCall,
  ToolResult,
} from '../dev.perfetto.Llm/protocol';
import type {BridgeClient, BridgeEvent} from './bridge_client';

export const LOCAL_AGENT_PROTOCOL_ID = 'local-agent';

// After a tool call arrives, how long to wait for more before handing the
// batch to the UI. Agents that call tools in parallel issue the MCP calls
// back to back.
const TOOL_CALL_BATCH_MS = 150;

// Cap on each tool result quoted when replaying earlier history as text.
const REPLAY_RESULT_CHARS = 4000;

export class LocalAgentProtocol implements Protocol {
  readonly id = LOCAL_AGENT_PROTOCOL_ID;
  readonly label = 'Local agent (via tools/agent_bridge)';
  readonly capabilities = {nativeToolCalling: true, streaming: true};
  // Providers are pushed by the bridge; the only "credential" is which agent.
  readonly credentialFields = [{key: 'agent', label: 'Agent id'}];

  constructor(private readonly bridge: BridgeClient) {}

  openSession(
    model: string,
    options: SessionOptions,
    credentials: Readonly<Record<string, string>>,
  ): Session {
    return new LocalAgentSession(
      this.bridge,
      credentials['agent'] ?? '',
      model,
      options,
    );
  }
}

class LocalAgentSession implements Session {
  private readonly sid = uuidv4();
  private opened = false;
  private closed = false;
  // Whether the history this session was opened with has been sent.
  private seeded = false;
  // Whether the agent is in the middle of a turn, as far as we know.
  private turnActive = false;
  // After an interrupt: drop the rest of the interrupted turn's events.
  private draining = false;
  // Tool calls handed to the UI whose results the bridge is waiting for.
  private readonly pendingCalls = new Set<string>();
  private readonly queue: BridgeEvent[] = [];
  private wake?: () => void;

  constructor(
    private readonly bridge: BridgeClient,
    private readonly agent: string,
    private readonly model: string,
    private readonly options: SessionOptions,
  ) {}

  async *send(
    messages: readonly Message[],
    signal: AbortSignal,
  ): AsyncGenerator<StreamEvent, void, void> {
    if (this.closed) throw new Error('Session is closed');
    if (!this.opened) {
      try {
        await this.bridge.connect();
      } catch (e) {
        yield {
          type: 'stop',
          reason: 'error',
          error: {
            kind: 'network',
            message:
              `${e instanceof Error ? e.message : e}. Is tools/agent_bridge ` +
              'running on this machine?',
          },
        };
        return;
      }
      this.open();
    }

    this.sendInput(messages);
    this.turnActive = true;

    const onAbort = () => this.interrupt();
    signal.addEventListener('abort', onAbort);
    try {
      yield* this.streamTurn(signal);
    } finally {
      signal.removeEventListener('abort', onAbort);
    }
  }

  close(): void {
    if (this.closed) return;
    this.closed = true;
    this.bridge.unlisten(this.sid);
    if (this.opened) this.bridge.send({type: 'close', sid: this.sid});
  }

  private open(): void {
    this.bridge.listen(this.sid, (evt) => this.onEvent(evt));
    this.bridge.send({
      type: 'open',
      sid: this.sid,
      agent: this.agent,
      model: this.model,
      systemPrompt: this.options.systemPrompt,
      tools: this.options.tools.map((t) => ({
        name: t.name,
        description: t.description,
        inputSchema: zodToJsonSchema(t.inputSchema),
      })),
    });
    this.opened = true;
  }

  // Forward the new input in `messages` to the agent. The model's own
  // messages are skipped (the agent has them already), except when they
  // explain tool results the agent never asked for - which happens when this
  // session was opened mid-conversation.
  private sendInput(messages: readonly Message[]): void {
    const results: {callId: string; text: string; isError: boolean}[] = [];
    const textParts: string[] = [];

    if (this.options.history.length > 0 && !this.seeded) {
      textParts.push(renderReplay(this.options.history));
      this.seeded = true;
    }

    const orphanCalls: ToolCall[] = [];
    for (const msg of messages) {
      switch (msg.role) {
        case 'user':
          textParts.push(msg.text);
          break;
        case 'tool-call':
          orphanCalls.push(...msg.calls);
          break;
        case 'tool-result':
          for (const r of msg.results) {
            if (r.id !== undefined && this.pendingCalls.delete(r.id)) {
              results.push({
                callId: r.id,
                text: r.result,
                isError: r.isError ?? false,
              });
            } else {
              textParts.push(renderOrphanResult(r, orphanCalls));
            }
          }
          break;
        case 'model':
          break;
      }
    }
    // Calls the UI didn't answer (e.g. it was cancelled): let the bridge fail
    // them so the agent isn't left waiting.
    for (const callId of this.pendingCalls) {
      results.push({callId, text: 'Not run.', isError: true});
    }
    this.pendingCalls.clear();

    if (results.length > 0) {
      // The agent is waiting on these results; anything the user typed
      // meanwhile rides along with the last one.
      if (textParts.length > 0) {
        const last = results[results.length - 1]!;
        last.text +=
          '\n\n[The user sent this message while the tool ran]\n' +
          textParts.join('\n\n');
      }
      this.bridge.send({type: 'tool-results', sid: this.sid, results});
    } else {
      this.bridge.send({
        type: 'user',
        sid: this.sid,
        text: textParts.join('\n\n'),
      });
    }
  }

  private interrupt(): void {
    for (const callId of this.pendingCalls) {
      this.bridge.send({
        type: 'tool-results',
        sid: this.sid,
        results: [{callId, text: 'Cancelled by the user.', isError: true}],
      });
    }
    this.pendingCalls.clear();
    if (this.turnActive) {
      this.draining = true;
      this.queue.length = 0;
      this.bridge.send({type: 'interrupt', sid: this.sid});
    }
    this.wake?.();
  }

  private onEvent(evt: BridgeEvent): void {
    if (evt.type === 'turn-end') this.turnActive = false;
    if (this.draining) {
      if (evt.type === 'turn-end') this.draining = false;
      return;
    }
    this.queue.push(evt);
    this.wake?.();
  }

  // Wait for the next event, or undefined on timeout / abort.
  private async next(
    signal: AbortSignal,
    timeoutMs?: number,
  ): Promise<BridgeEvent | undefined> {
    while (this.queue.length === 0) {
      if (signal.aborted) return undefined;
      let timer: ReturnType<typeof setTimeout> | undefined;
      const timedOut = await new Promise<boolean>((resolve) => {
        this.wake = () => resolve(false);
        if (timeoutMs !== undefined) {
          timer = setTimeout(() => resolve(true), timeoutMs);
        }
      });
      this.wake = undefined;
      clearTimeout(timer);
      if (timedOut) return undefined;
    }
    return this.queue.shift();
  }

  private async *streamTurn(
    signal: AbortSignal,
  ): AsyncGenerator<StreamEvent, void, void> {
    let calls = 0;
    for (;;) {
      const evt = await this.next(
        signal,
        calls > 0 ? TOOL_CALL_BATCH_MS : undefined,
      );
      if (signal.aborted) return;
      if (evt === undefined) {
        // Tool calls are out and nothing else came: the agent is waiting.
        yield {type: 'stop', reason: 'tool-calls'};
        return;
      }
      switch (evt.type) {
        case 'text':
          yield {type: 'text', text: evt.text};
          break;
        case 'thought':
          yield {type: 'thought', text: evt.text};
          break;
        case 'usage':
          yield {
            type: 'usage',
            usage: {
              inputTokens: evt.inputTokens,
              outputTokens: evt.outputTokens,
              totalTokens: evt.totalTokens,
            },
          };
          break;
        case 'tool-call':
          this.pendingCalls.add(evt.callId);
          calls++;
          yield {
            type: 'tool-call',
            call: {id: evt.callId, name: evt.name, args: evt.args},
          };
          break;
        case 'turn-end':
          if (evt.reason === 'error') {
            yield {
              type: 'stop',
              reason: 'error',
              error: {kind: 'unknown', message: evt.error ?? 'Agent error'},
            };
          } else {
            yield {type: 'stop', reason: 'end'};
          }
          return;
      }
    }
  }
}

// The conversation so far, as text, for an agent that joins it midway (a
// restored chat, or a switch of model).
function renderReplay(history: readonly Message[]): string {
  const lines: string[] = [
    '[This conversation started earlier, before you joined it. Here is the ' +
      'transcript so far. Your earlier tool calls and their results are ' +
      'quoted; you cannot see them in any other form.]',
    '',
  ];
  for (const msg of history) {
    switch (msg.role) {
      case 'user':
        lines.push(`USER: ${msg.text}`, '');
        break;
      case 'model':
        lines.push(`ASSISTANT: ${msg.text}`, '');
        break;
      case 'tool-call':
        for (const c of msg.calls) {
          lines.push(`ASSISTANT called ${c.name}(${JSON.stringify(c.args)})`);
        }
        lines.push('');
        break;
      case 'tool-result':
        for (const r of msg.results) {
          lines.push(
            `TOOL RESULT (${r.name})${r.isError ? ' [error]' : ''}: ` +
              truncate(r.result),
          );
        }
        lines.push('');
        break;
    }
  }
  lines.push('[End of the earlier transcript. The conversation continues.]');
  return lines.join('\n');
}

function renderOrphanResult(r: ToolResult, calls: readonly ToolCall[]) {
  const call =
    calls.find((c) => c.id === r.id) ?? calls.find((c) => c.name === r.name);
  const args = call ? JSON.stringify(call.args) : '';
  return (
    `[Result of your earlier call ${r.name}(${args})` +
    `${r.isError ? ', which failed' : ''}]\n${truncate(r.result)}`
  );
}

function truncate(s: string): string {
  return s.length <= REPLAY_RESULT_CHARS
    ? s
    : `${s.slice(0, REPLAY_RESULT_CHARS)}… (${s.length - REPLAY_RESULT_CHARS} more chars)`;
}
