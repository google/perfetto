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

import type {
  Message,
  Protocol,
  Session,
  SessionOptions,
  StreamEvent,
} from './protocol';

// A Session over a stateless protocol: keeps the history itself and resends
// all of it on every turn. This is what every protocol that only implements
// createStream() gets from LlmGateway.openSession().
export class HistorySession implements Session {
  private readonly history: Message[];

  constructor(
    private readonly protocol: Protocol,
    private readonly model: string,
    private readonly options: SessionOptions,
    private readonly credentials: Readonly<Record<string, string>>,
  ) {
    this.history = [...options.history];
  }

  async *send(
    messages: readonly Message[],
    signal: AbortSignal,
  ): AsyncGenerator<StreamEvent, void, void> {
    const createStream = this.protocol.createStream;
    if (createStream === undefined) {
      throw new Error(`Protocol ${this.protocol.id} has no createStream()`);
    }
    this.history.push(...messages);
    yield* createStream.call(
      this.protocol,
      this.model,
      {
        systemPrompt: this.options.systemPrompt,
        messages: this.history,
        tools: this.options.tools,
      },
      this.credentials,
      signal,
    );
  }

  close(): void {}
}
