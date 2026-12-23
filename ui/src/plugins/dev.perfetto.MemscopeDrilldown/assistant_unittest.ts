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

import {ensureDefined} from '../../base/assert';
import {Time} from '../../base/time';
import type {Setting} from '../../public/settings';
import {
  PROVIDERS_SETTING_SCHEMA,
  type ProvidersSetting,
} from '../dev.perfetto.Llm/config';
import {LlmGateway, type ModelPath} from '../dev.perfetto.Llm/gateway';
import type {
  Request,
  StreamEvent,
  ToolResult,
} from '../dev.perfetto.Llm/protocol';
import {DrilldownAssistant, type DrivableSession} from './assistant';
import type {Card, Option, Scope} from './card';
import {type DrillState, parseStepId, stepId} from './trail';

const MODEL: ModelPath = {providerId: 'provider', modelId: 'model'};

// What the model streams back for one request.
type Turn = readonly StreamEvent[];

const say = (text: string): Turn => [
  {type: 'text', text},
  {type: 'stop', reason: 'end'},
];

const call = (name: string, args: Record<string, unknown>): Turn => [
  {type: 'tool-call', call: {name, args}},
  {type: 'stop', reason: 'tool-calls'},
];

function makeCard(title: string, ...options: string[]): Card {
  return {
    kind: 'Test',
    title,
    icon: 'science',
    color: 'red',
    bytes: 1024,
    measure: 'resident',
    lists: [
      {
        title: 'Options',
        options: options.map((id): Option => ({
          label: id,
          bytes: 1,
          step: parseStepId(id),
        })),
      },
    ],
  };
}

const CARDS = new Map([
  ['overview', makeCard('The overview', 'native', 'java')],
  ['native', makeCard('The native heap', 'function:leak')],
  ['java', makeCard('The Java heap')],
  ['function:leak', makeCard('The leaky function')],
]);

// Two snapshots of process 1, and a page that is wherever it was sent last.
class FakeSession implements DrivableSession {
  state: DrillState = {
    investigationId: 1,
    upid: 1,
    snap: {id: 2, baseId: 1},
    trail: [],
  };
  readonly reasons: string[] = [];

  get trail(): string[] {
    return this.state.trail.map(stepId);
  }

  currentState() {
    return this.state;
  }

  exists({snap}: DrillState): boolean {
    return snap.id <= 2;
  }

  scopeOf({upid, snap}: DrillState): Scope {
    const cluster = (id: number) => ({
      upid,
      id,
      ts: Time.fromRaw(BigInt(id)),
      smapsTs: undefined,
      javaDump: undefined,
    });
    return {
      upid,
      clusters: [cluster(1), cluster(2)],
      cur: cluster(snap.id),
      base: snap.baseId === undefined ? undefined : cluster(snap.baseId),
    };
  }

  navigate(state: DrillState): void {
    this.state = state;
  }

  card({trail}: DrillState, index: number) {
    const step = trail[index - 1];
    const id = step === undefined ? 'overview' : stepId(step);
    return {promise: Promise.resolve(ensureDefined(CARDS.get(id)))};
  }

  setReason(_state: DrillState, _index: number, reason: string): void {
    this.reasons.push(reason);
  }
}

function fakeProvidersSetting(): Setting<ProvidersSetting> {
  return {
    id: 'test#Providers',
    name: 'Providers',
    description: 'No providers',
    schema: PROVIDERS_SETTING_SCHEMA,
    defaultValue: [],
    isDefault: true,
    get: () => [],
    set: () => {},
    reset: () => {},
    [Symbol.dispose]: () => {},
  };
}

// Makes an assistant whose model plays back `turns`, whatever it is sent.
function setup(...turns: Turn[]) {
  const requests: Request[] = [];
  const gateway = new LlmGateway(fakeProvidersSetting());
  gateway.registerProtocol({
    id: 'protocol',
    label: 'Test',
    capabilities: {nativeToolCalling: true, streaming: true},
    credentialFields: [],
    async *createStream(_model, request) {
      requests.push({...request, messages: [...request.messages]});
      yield* ensureDefined(turns[requests.length - 1]);
    },
  });
  gateway.registerProvider({
    id: MODEL.providerId,
    protocol: 'protocol',
    credentials: {},
    models: [{id: MODEL.modelId, modelName: 'model', roles: ['agentic']}],
  });
  const session = new FakeSession();
  const assistant = new DrilldownAssistant(session, gateway);
  return {session, requests, assistant};
}

// The result of the tool that the model used just before `request`.
function toolResultIn(request: Request | undefined): ToolResult {
  const last = request?.messages.at(-1);
  if (last?.role !== 'tool-result') throw new Error('No tool was used');
  return ensureDefined(last.results[0]);
}

describe('DrilldownAssistant', () => {
  test('drills down card by card and answers', async () => {
    const {session, requests, assistant} = setup(
      call('drill_down', {option: 'native', why: 'It grew most'}),
      call('drill_down', {option: 'function:leak', why: 'It leaks'}),
      say('leak() leaks.'),
    );
    await assistant.ask('What leaks?', MODEL);

    expect(session.trail).toEqual(['native', 'function:leak']);
    expect(session.reasons).toEqual(['It grew most', 'It leaks']);
    expect(assistant.status).toEqual({kind: 'done', reply: 'leak() leaks.'});

    // It starts from the card on screen, and each move returns the next card.
    const prompt = requests[0]?.messages[0];
    expect(prompt).toMatchObject({
      role: 'user',
      text: expect.stringMatching(/The overview[^]*What leaks\?/),
    });
    expect(toolResultIn(requests[1]).result).toContain('The native heap');
    expect(toolResultIn(requests[2]).result).toContain('The leaky function');
  });

  test('only opens what a card offers', async () => {
    const {session, requests, assistant} = setup(
      call('drill_down', {option: 'function:leak', why: 'A guess'}),
      say('Never mind.'),
    );
    await assistant.ask('What leaks?', MODEL);

    expect(session.trail).toEqual([]);
    expect(session.reasons).toEqual([]);
    const {isError, result} = toolResultIn(requests[1]);
    expect(isError).toBe(true);
    expect(result).toContain('native, java');
  });

  test('goes back and tries another branch', async () => {
    const {session, assistant} = setup(
      call('drill_down', {option: 'native', why: 'First try'}),
      call('go_back', {card: 0}),
      call('drill_down', {option: 'native', why: 'Again'}),
      call('drill_down', {option: 'java', why: 'Not that', from_card: 0}),
      say('It is Java.'),
    );
    await assistant.ask('What leaks?', MODEL);
    expect(session.trail).toEqual(['java']);
  });

  test('changes the snapshots', async () => {
    const {session, requests, assistant} = setup(
      call('show_snapshots', {snapshot: 3}),
      call('show_snapshots', {snapshot: 2}),
      say('Done.'),
    );
    await assistant.ask('What is big?', MODEL);
    expect(toolResultIn(requests[1]).isError).toBe(true);
    expect(session.state.snap).toEqual({id: 2, baseId: undefined});
  });

  test('does not repeat what it says between steps', async () => {
    const {assistant} = setup(
      [
        {type: 'text', text: 'Let me look at the native heap.'},
        ...call('drill_down', {option: 'native', why: 'It grew most'}),
      ],
      say('It is the native heap.'),
    );
    await assistant.ask('What leaks?', MODEL);
    expect(assistant.status).toEqual({
      kind: 'done',
      reply: 'It is the native heap.',
    });
  });

  test('remembers the last answer', async () => {
    const {requests, assistant} = setup(say('The cache.'), say('Shrink it.'));
    await assistant.ask('What leaks?', MODEL);
    await assistant.ask('How do I fix it?', MODEL);
    expect(requests[1]?.messages).toMatchObject([
      {role: 'user', text: expect.stringMatching(/What leaks[^]*The cache/)},
    ]);
  });

  test('gives way when the user navigates', async () => {
    const {session, requests, assistant} = setup(
      call('drill_down', {option: 'native', why: 'It grew most'}),
      say('Never said.'),
    );
    // The user clicks on something while the assistant is about to move.
    const load = session.card.bind(session);
    let loads = 0;
    session.card = (state, index) => {
      if (++loads === 2) {
        session.state = {...session.state, trail: [{kind: 'java'}]};
        assistant.onNavigation();
      }
      return load(state, index);
    };
    await assistant.ask('What leaks?', MODEL);

    expect(session.trail).toEqual(['java']);
    expect(assistant.status).toEqual({kind: 'stopped'});
    expect(requests).toHaveLength(1);
  });

  test('its own moves do not count as the user navigating', async () => {
    const {session, assistant} = setup(
      call('drill_down', {option: 'native', why: 'It grew most'}),
      say('It is the native heap.'),
    );
    const navigate = session.navigate.bind(session);
    session.navigate = (state) => {
      navigate(state);
      assistant.onNavigation();
    };
    await assistant.ask('What leaks?', MODEL);
    expect(assistant.status.kind).toBe('done');
  });

  test('reports errors of the backend', async () => {
    const {assistant} = setup([
      {
        type: 'stop',
        reason: 'error',
        error: {kind: 'auth', message: 'Bad API key'},
      },
    ]);
    await assistant.ask('What leaks?', MODEL);
    expect(assistant.status).toEqual({kind: 'error', message: 'Bad API key'});
  });
});
