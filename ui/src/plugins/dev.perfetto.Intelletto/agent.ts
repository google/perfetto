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
import type {LlmGateway, ModelPath} from '../dev.perfetto.Llm/gateway';
import type {
  Message,
  Session,
  StreamEvent,
  ToolCall,
  ToolDef,
  ToolResult,
} from '../dev.perfetto.Llm/protocol';
import type {ToolRegistry} from './tools';

// Hard bound on tool-use rounds per user turn. Stops a misbehaving model from
// looping forever (and caps token spend). Hitting it surfaces to the user
// rather than failing silently.
const MAX_ITERATIONS = 50;

// What the UI consumes as a turn streams.
export type AgentEvent =
  | {readonly type: 'text'; readonly text: string}
  | {readonly type: 'thought'; readonly text: string}
  | {readonly type: 'toolcall'; readonly name: string; readonly args: unknown}
  | {
      readonly type: 'toolresult';
      readonly name: string;
      readonly isError: boolean;
      // The (possibly truncated) tool result string, so the UI can show a
      // summary of what the tool returned. This is the same string fed back to
      // the model.
      readonly result: string;
    }
  | {
      readonly type: 'usage';
      readonly inputTokens?: number;
      readonly outputTokens?: number;
      readonly totalTokens?: number;
    }
  // A user-facing error (backend failure, iteration cap, no model configured).
  // Distinct from a tool error, which is fed back to the model, not surfaced.
  | {readonly type: 'error'; readonly message: string};

export class Agent {
  // The full conversation history (system prompt aside). This is the
  // transcript of record: it is what gets persisted, restored and retried
  // from, whichever backend runs the conversation.
  private history: Message[] = [];

  // The model session the conversation is currently running in. Kept across
  // turns and reopened (seeded with the history) when the model, system
  // prompt or tools change, or after a backend error.
  private session?: Session;
  // What `session` was opened with; a different key means a new session.
  private sessionKey?: string;
  // How many history entries `session` has been given.
  private sessionLen = 0;

  /**
   * @param gateway - The LLM gateway used to drive the model.
   * @param tools - The registry of tools available to the model.
   * @param systemPrompt - The system prompt sent on every request.
   * @param eagerTools - When true (the default), every tool definition is sent
   *     on every request and the list_tools/more_tools meta-tools are omitted.
   *     The lazy scheme (discover via list_tools, provision via more_tools) is
   *     an optimisation for *large* tool sets, but the indirection reliably
   *     trips up smaller / local models - they loop calling more_tools instead
   *     of the real tool. We only have a handful of core tools, so eager is
   *     both simpler and more robust. Flip this off once the tool count makes
   *     eager loading expensive.
   */
  constructor(
    private readonly gateway: LlmGateway,
    private readonly tools: ToolRegistry | (() => ToolRegistry),
    private readonly systemPrompt: string | (() => string),
    private readonly eagerTools: boolean = true,
  ) {}

  private getTools(): ToolRegistry {
    return typeof this.tools === 'function' ? this.tools() : this.tools;
  }

  private getSystemPrompt(): string {
    return typeof this.systemPrompt === 'function'
      ? this.systemPrompt()
      : this.systemPrompt;
  }

  reset(): void {
    this.history = [];
    this.closeSession();
  }

  /** Release the model session, e.g. when the chat is discarded. */
  dispose(): void {
    this.closeSession();
  }

  private closeSession(): void {
    this.session?.close();
    this.session = undefined;
    this.sessionKey = undefined;
    this.sessionLen = 0;
  }

  /** The full conversation history, e.g. for persisting the conversation. */
  getHistory(): readonly Message[] {
    return this.history;
  }

  /** Replace the conversation history, e.g. when restoring a conversation. */
  setHistory(history: readonly Message[]): void {
    this.history = [...history];
    this.closeSession();
  }

  /**
   * True when history ends on a message expecting a model response (a user
   * message or tool results), so a failed turn can be retried in place.
   */
  canRetry(): boolean {
    const last = this.history[this.history.length - 1];
    return last?.role === 'user' || last?.role === 'tool-result';
  }

  /**
   * Run one user turn to completion, yielding events as they stream.
   *
   * @param userText - The user's message for this turn.
   * @param model - Model path to send the request to.
   * @param signal - Optional cancellation signal. An aborted turn stops
   *     cleanly and what completed stays in the history (the transcript stays
   *     truthful).
   * @param dequeueFollowUp - Implements queued follow-ups: it is polled once at
   *     the top of each tool-use round, and any message it returns is appended
   *     to the history as a user message, so something the user typed mid-loop
   *     ("oh wait, also check X") reaches the model at the next round without
   *     any interruption machinery.
   * @yields Events as the turn streams.
   */
  async *sendMessage(
    userText: string,
    model: ModelPath,
    signal?: AbortSignal,
    dequeueFollowUp?: () => string | undefined,
  ): AsyncGenerator<AgentEvent, void, void> {
    this.history.push({role: 'user', text: userText});
    yield* this.runLoop(model, signal, dequeueFollowUp);
  }

  /**
   * Retry the latest turn from the existing history without re-appending a
   * user message.
   *
   * @yields Events as the retried turn streams.
   */
  async *retry(
    model: ModelPath,
    signal?: AbortSignal,
    dequeueFollowUp?: () => string | undefined,
  ): AsyncGenerator<AgentEvent, void, void> {
    if (!this.canRetry()) {
      yield {type: 'error', message: 'Nothing to retry.'};
      return;
    }
    yield* this.runLoop(model, signal, dequeueFollowUp);
  }

  private async *runLoop(
    model: ModelPath,
    signal?: AbortSignal,
    dequeueFollowUp?: () => string | undefined,
  ): AsyncGenerator<AgentEvent, void, void> {
    // createStream requires a signal; use a never-aborting fallback when the
    // caller didn't supply one.
    const abortSignal = signal ?? new AbortController().signal;

    // The set of tool names exposed to the model this turn. In eager mode it's
    // every tool up front; in lazy mode it starts empty and grows as the model
    // pulls tools in via more_tools.
    const loaded = new Set<string>(
      this.eagerTools
        ? this.getTools()
            .list()
            .map((t) => t.name)
        : [],
    );

    for (let iter = 0; iter < MAX_ITERATIONS; iter++) {
      if (signal?.aborted) return;

      // Pick up any follow-up the user queued while the loop was running.
      const followUp = dequeueFollowUp?.();
      if (followUp !== undefined) {
        this.history.push({role: 'user', text: followUp});
      }

      const toolDefs = this.buildToolDefs(loaded);
      const calls: ToolCall[] = [];
      let turnText = '';
      let backendError: string | undefined;

      let session: Session;
      try {
        session = this.getSession(model, toolDefs);
      } catch (e) {
        yield {type: 'error', message: `Could not start the model: ${e}`};
        return;
      }
      // Everything the session hasn't seen yet: the model's previous turn and
      // the new input.
      const delta = this.history.slice(this.sessionLen);
      this.sessionLen = this.history.length;

      let stream: AsyncGenerator<StreamEvent, void, void>;
      try {
        stream = session.send(delta, abortSignal);
      } catch (e) {
        this.closeSession();
        throw e;
      }
      for await (const evt of this.guardStream(stream)) {
        switch (evt.type) {
          case 'text':
            turnText += evt.text;
            yield {type: 'text', text: evt.text};
            break;
          case 'thought':
            yield {type: 'thought', text: evt.text};
            break;
          case 'tool-call':
            calls.push(evt.call);
            yield {
              type: 'toolcall',
              name: evt.call.name,
              args: evt.call.args,
            };
            break;
          case 'usage':
            yield {type: 'usage', ...evt.usage};
            break;
          case 'stop':
            if (evt.reason === 'error') {
              backendError = evt.error?.message ?? 'Unknown backend error';
            }
            break;
        }
      }

      if (signal?.aborted) return;

      if (backendError !== undefined) {
        // The session's view of the conversation is now uncertain; a retry
        // reopens one seeded with the history.
        this.closeSession();
        yield {type: 'error', message: backendError};
        return;
      }

      // Record the model's turn (text and/or tool calls) in the history.
      if (turnText.length > 0) {
        this.history.push({role: 'model', text: turnText});
      }
      if (calls.length === 0) {
        // No tool calls -> the model is done with this turn.
        return;
      }

      // Execute every requested tool, threading results back. Tool errors
      // (bad SQL, invalid args) become tool results the model can self-correct
      // from - they are NOT surfaced to the user as errors.
      const results: ToolResult[] = [];
      for (const call of calls) {
        if (signal?.aborted) return;
        const {result, isError} = await this.runTool(call, loaded);
        if (signal?.aborted) return;
        yield {type: 'toolresult', name: call.name, isError, result};
        results.push({id: call.id, name: call.name, result, isError});
      }
      // Record the tool-call and tool-result pair together once all tools
      // finish so an abort mid-round never leaves an orphaned tool-call in
      // history.
      this.history.push({role: 'tool-call', calls});
      this.history.push({role: 'tool-result', results});
    }

    yield {
      type: 'error',
      message:
        `Stopped after ${MAX_ITERATIONS} tool-use rounds without a ` +
        `final answer. Try narrowing the question.`,
    };
  }

  // Return the session to run this round in, opening a new one (seeded with
  // the history up to the pending input) if there is none or what it was
  // opened with has changed.
  private getSession(model: ModelPath, toolDefs: readonly ToolDef[]): Session {
    const systemPrompt = this.getSystemPrompt();
    const key = JSON.stringify({
      model,
      systemPrompt,
      tools: toolDefs.map((t) => [t.name, t.description]),
    });
    if (this.session !== undefined && this.sessionKey === key) {
      return this.session;
    }
    this.closeSession();
    // The trailing user / tool-result messages are the input of the round
    // about to run, so they go to the first send() rather than the seed.
    let seedLen = this.history.length;
    while (seedLen > 0) {
      const role = this.history[seedLen - 1]?.role;
      if (role !== 'user' && role !== 'tool-result') break;
      seedLen--;
    }
    // A tool-result's matching tool-call stays with it, out of the seed.
    if (
      seedLen > 0 &&
      seedLen < this.history.length &&
      this.history[seedLen - 1]?.role === 'tool-call' &&
      this.history[seedLen]?.role === 'tool-result'
    ) {
      seedLen--;
    }
    this.session = this.gateway.openSession(model, {
      systemPrompt,
      tools: toolDefs,
      history: this.history.slice(0, seedLen),
    });
    this.sessionKey = key;
    this.sessionLen = seedLen;
    return this.session;
  }

  // Pass a session's events through, closing the session if the stream throws
  // so that a retry starts from a fresh one.
  private async *guardStream(
    stream: AsyncGenerator<StreamEvent, void, void>,
  ): AsyncGenerator<StreamEvent, void, void> {
    try {
      yield* stream;
    } catch (e) {
      this.closeSession();
      throw e;
    }
  }

  // Execute one tool call. The meta-tools (list_tools / more_tools) are handled
  // here because they mutate the loop's loaded-tool set; everything else goes
  // through the registry (which validates args first).
  private async runTool(
    call: ToolCall,
    loaded: Set<string>,
  ): Promise<{result: string; isError: boolean}> {
    const tools = this.getTools();
    try {
      if (call.name === 'list_tools') {
        const list = tools.list().map((t) => ({
          name: t.name,
          description: firstLine(t.description),
        }));
        return {result: JSON.stringify(list), isError: false};
      }
      if (call.name === 'more_tools') {
        const names = z
          .object({names: z.array(z.string())})
          .parse(call.args).names;
        const unknown = names.filter((n) => tools.get(n) === undefined);
        names.forEach((n) => tools.get(n) && loaded.add(n));
        const msg =
          unknown.length > 0
            ? `Loaded. Unknown (ignored): ${unknown.join(', ')}.`
            : 'Loaded. The requested tools are now available.';
        return {result: msg, isError: unknown.length > 0};
      }
      const result = await tools.call(call.name, call.args);
      return {result, isError: false};
    } catch (e) {
      return {result: `Error: ${String(e)}`, isError: true};
    }
  }

  // The tool list sent on a request. In lazy mode this is the bootstrap
  // meta-tools (list_tools/more_tools) plus every tool the model has loaded so
  // far; in eager mode the meta-tools are omitted and `loaded` already holds
  // every tool. Order is stable and the set only grows within a turn,
  // preserving the cached prompt prefix.
  private buildToolDefs(loaded: Set<string>): ToolDef[] {
    const defs: ToolDef[] = [];
    if (!this.eagerTools) {
      defs.push(
        {
          name: 'list_tools',
          description:
            'List the names and one-line descriptions of every tool ' +
            'available. Call this first to discover what you can do, then ' +
            'more_tools to load the ones you need before calling them.',
          inputSchema: z.object({}),
        },
        {
          name: 'more_tools',
          description:
            'Load tool definitions by name so you can call them. You can only ' +
            'call a tool after loading it here. Discover names with list_tools.',
          inputSchema: z.object({
            names: z
              .array(z.string())
              .describe('Tool names to load, from list_tools.'),
          }),
        },
      );
    }
    for (const tool of this.getTools().list()) {
      if (loaded.has(tool.name)) {
        defs.push({
          name: tool.name,
          description: tool.description,
          inputSchema: tool.inputSchema,
        });
      }
    }
    return defs;
  }
}

function firstLine(s: string): string {
  const trimmed = s.trim();
  const nl = trimmed.indexOf('\n');
  return nl === -1 ? trimmed : trimmed.slice(0, nl);
}
