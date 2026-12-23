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

// An agent that drives the drilldown for the user, on top of Intelletto's tool
// loop. Its tools make the moves the user can make by clicking, so what it does
// shows up as cards. There is no transcript: each question starts from what is
// on screen, plus the last question and answer.

import m from 'mithril';
import {z} from 'zod';
import {Agent} from '../dev.perfetto.Intelletto/agent';
import {ToolRegistry} from '../dev.perfetto.Intelletto/tools';
import type {LlmGateway, ModelPath} from '../dev.perfetto.Llm/gateway';
import {type Card, describeCard} from './card';
import {stepLabel} from './cards';
import type {DrilldownSession} from './session';
import {
  backTo,
  drillInto,
  type DrillState,
  formatSubpage,
  parseStepId,
  stepId,
  withSnapshot,
} from './trail';

const SYSTEM_PROMPT = `
You drive the memory drilldown of the Perfetto UI for an Android developer who
wants to know why their app uses so much memory and what code to change.

The screen shows a trail of cards. Card 0 is an overview of one process. Every
other card explains something that was listed on the card above it: a heap, a
function, a class, an object. Cards list options, which are the places you can
drill into next. You are given what the user sees on each card.

How to work:
- Act through the tools. The user watches cards appear and does not see this
  conversation, except for your last message.
- Drill down one step at a time. Read the card you get back before going on.
- Follow the evidence. When comparing snapshots, prefer the option that grew
  most; otherwise the biggest. An option marked "Start here" or "Leak" comes
  first. Ignore options that are small next to the rest.
- Pixels of Bitmaps are native memory, but they are freed when the Java object
  goes away. Go through "bitmaps" to the class that holds them, not to the
  function that allocated them.
- A size that keeps growing suggests a leak. One that levels off is probably a
  cache with a limit. One that is flat is not leaking. Garbage is not a leak.
- Stop at the card that names the code to change: a call stack, or the reference
  that keeps objects alive. Do not open cards that add nothing.
- If you went the wrong way, go back and try another option.
- Only state names and numbers that are on the cards. If they do not answer the
  question, say what is missing.
- Finish with one or two short, plain sentences: what uses the memory, which
  code is responsible, and what to change. No headings, no lists.
`.trim();

// What the assistant needs of the session it drives.
export type DrivableSession = Pick<
  DrilldownSession,
  'currentState' | 'exists' | 'scopeOf' | 'navigate' | 'card' | 'setReason'
>;

export type AssistantStatus =
  | {readonly kind: 'idle'}
  | {readonly kind: 'working'; readonly doing: string}
  | {readonly kind: 'done'; readonly reply: string}
  | {readonly kind: 'stopped'}
  | {readonly kind: 'error'; readonly message: string};

export class DrilldownAssistant {
  private currentStatus: AssistantStatus = {kind: 'idle'};
  // Set while it is answering a question.
  private abort?: AbortController;
  // Where the assistant left the page. If the page is elsewhere, the user moved.
  private lastSubpage?: string;
  private lastExchange?: {readonly question: string; readonly reply: string};

  constructor(
    private readonly session: DrivableSession,
    private readonly gateway: LlmGateway,
  ) {}

  get status(): AssistantStatus {
    return this.currentStatus;
  }

  // Answers a question by drilling down. Drops the question it was working on,
  // if any.
  async ask(question: string, model: ModelPath): Promise<void> {
    this.abort?.abort();
    const abort = new AbortController();
    const {signal} = abort;
    this.abort = abort;
    this.setStatus({kind: 'working', doing: 'Reading the cards'});

    let reply = '';
    let error: string | undefined;
    try {
      const state = this.requireState();
      this.lastSubpage = formatSubpage(state);
      const prompt = await this.promptFor(state, question);
      const tools = this.makeTools(signal);
      const agent = new Agent(this.gateway, tools, SYSTEM_PROMPT);
      for await (const event of agent.sendMessage(prompt, model, signal)) {
        if (event.type === 'text') reply += event.text;
        // What it says before using a tool is not the answer.
        if (event.type === 'toolcall') reply = '';
        if (event.type === 'error') error = event.message;
      }
    } catch (e) {
      error = e instanceof Error ? e.message : String(e);
    }
    if (signal.aborted) return;

    this.abort = undefined;
    if (error !== undefined) {
      this.setStatus({kind: 'error', message: error});
    } else {
      this.lastExchange = {question, reply};
      this.setStatus({kind: 'done', reply: reply.trim() || 'Done.'});
    }
  }

  stop(): void {
    if (this.abort === undefined) return;
    this.abort.abort();
    this.abort = undefined;
    this.setStatus({kind: 'stopped'});
  }

  // Call when the URL changes. If the user went somewhere, let them: two people
  // steering would be confusing.
  onNavigation(): void {
    const state = this.session.currentState();
    if (state === undefined || formatSubpage(state) !== this.lastSubpage) {
      this.stop();
    }
  }

  private setStatus(status: AssistantStatus): void {
    this.currentStatus = status;
    m.redraw();
  }

  private requireState(): DrillState {
    const state = this.session.currentState();
    if (state === undefined) throw new Error('The drilldown is not open');
    return state;
  }

  private async promptFor(
    state: DrillState,
    question: string,
  ): Promise<string> {
    const {cur, base, clusters} = this.session.scopeOf(state);
    const last = state.trail.length;
    const trail = [undefined, ...state.trail]
      .map((step, i) => `${i}. ${stepLabel(step)}`)
      .join(', ');
    return [
      `Snapshots: ${clusters.length}, numbered from 1. Showing #${cur.id}` +
        (base === undefined ? '.' : `, compared with #${base.id}.`),
      `Cards on screen: ${trail}`,
      `Card ${last}: ${await this.describe(state, last)}`,
      this.lastExchange !== undefined &&
        `They asked before: ${this.lastExchange.question}\n` +
          `You answered: ${this.lastExchange.reply}`,
      `Question: ${question}`,
    ]
      .filter((line) => line !== false)
      .join('\n\n');
  }

  private async describe(state: DrillState, index: number): Promise<string> {
    const card = await this.session.card(state, index).promise;
    return JSON.stringify({card: index, ...(await describeCard(card))});
  }

  // The moves it can make for one question. Once that is aborted the page is
  // the user's again, and a move that was still under way must not go through.
  private makeTools(signal: AbortSignal): ToolRegistry {
    const tools = new ToolRegistry();

    // Goes to `next` and returns what its last card says.
    const show = async (doing: string, next: DrillState, why?: string) => {
      signal.throwIfAborted();
      const last = next.trail.length;
      this.setStatus({kind: 'working', doing});
      if (why !== undefined) this.session.setReason(next, last, why);
      this.lastSubpage = formatSubpage(next);
      this.session.navigate(next);
      const description = await this.describe(next, last);
      signal.throwIfAborted();
      this.setStatus({
        kind: 'working',
        doing: `Reading ${stepLabel(next.trail.at(-1))}`,
      });
      return description;
    };

    tools.registerTool({
      name: 'drill_down',
      description:
        'Open an option listed on a card. This adds a card below it, in place ' +
        'of any cards that were there, and returns the new card.',
      mutating: true,
      shape: {
        option: z
          .string()
          .describe('The `option` value, copied exactly from the card.'),
        why: z
          .string()
          .describe(
            'One short sentence for the user on why you open it, with the ' +
              'number that made you choose it. Shown on the new card.',
          ),
        from_card: z
          .number()
          .int()
          .min(0)
          .optional()
          .describe('The card that lists the option. Defaults to the last.'),
      },
      callback: async ({option, why, from_card: fromCard}) => {
        const state = this.requireState();
        const from = requireCard(state, fromCard);
        const offered = offeredBy(await this.session.card(state, from).promise);
        const step = parseStepId(option);
        if (step === undefined || !offered.has(option)) {
          throw new Error(
            `Card ${from} has no option "${option}". It has: ` +
              Array.from(offered).slice(0, 30).join(', '),
          );
        }
        return show(
          `Opening ${stepLabel(step)}`,
          drillInto(state, from, step),
          why,
        );
      },
    });

    tools.registerTool({
      name: 'go_back',
      description:
        'Return to an earlier card, closing the ones below it. Use it to ' +
        'leave a dead end.',
      mutating: true,
      shape: {
        card: z.number().int().min(0).describe('The card to return to.'),
      },
      callback: async ({card}) => {
        const state = this.requireState();
        const next = backTo(state, requireCard(state, card));
        return show(`Going back to ${stepLabel(next.trail.at(-1))}`, next);
      },
    });

    tools.registerTool({
      name: 'show_snapshots',
      description:
        'Change the snapshots that every card shows. With a baseline, options ' +
        'are ranked by growth since then, to find leaks. Without one, they ' +
        'are ranked by size, to find what is big. Returns the last card.',
      mutating: true,
      shape: {
        snapshot: z.number().int().min(1).describe('The snapshot to show.'),
        baseline: z
          .number()
          .int()
          .min(1)
          .optional()
          .describe('The snapshot to compare with, if any.'),
      },
      callback: async ({snapshot, baseline}) => {
        const next = withSnapshot(this.requireState(), {
          id: snapshot,
          baseId: baseline,
        });
        if (!this.session.exists(next)) {
          throw new Error('There is no such snapshot');
        }
        return show(
          baseline === undefined
            ? `Looking at #${snapshot}`
            : `Comparing #${snapshot} with #${baseline}`,
          next,
        );
      },
    });

    tools.registerTool({
      name: 'read_card',
      description: 'Read a card that is already on screen again.',
      shape: {
        card: z.number().int().min(0).describe('The card to read.'),
      },
      callback: async ({card}) => {
        const state = this.requireState();
        return this.describe(state, requireCard(state, card));
      },
    });

    return tools;
  }
}

// Checks that a card is on screen. Defaults to the last one.
function requireCard({trail}: DrillState, card = trail.length): number {
  if (card > trail.length) {
    throw new Error(`There is no card ${card}. The last is ${trail.length}.`);
  }
  return card;
}

// The ids of everything on a card that can be clicked.
function offeredBy(card: Card): Set<string> {
  return new Set(
    [
      ...card.lists.flatMap((l) => l.options),
      ...(card.paths?.paths.flatMap((p) => p.nodes) ?? []),
      ...(card.fields ?? []),
    ].flatMap(({step}) => (step === undefined ? [] : [stepId(step)])),
  );
}
