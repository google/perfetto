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

// The state of the drilldown: an investigation, a process, the snapshot(s) being
// looked at, and the trail of steps taken below the overview. All of it lives in
// the URL, so Back undoes a step and a link reproduces the whole trail.

import {
  formatSnapshotSelection,
  parseSnapshotSelection,
  parseUpid,
} from '../dev.perfetto.Memscope/views/landing_page/memory_overview_route';
import type {SnapshotSelection} from '../dev.perfetto.Memscope/views/landing_page/snapshot_clusters';

export const DRILLDOWN_ROUTE = '/memory_drilldown';

// The kinds of step, and what their argument looks like if they take one.
const STEP_ARGS = {
  native: undefined,
  function: /./, // Name of the function that allocated.
  stack: /^\d+$/, // Callsite id.
  java: undefined,
  class: /./, // Fully qualified class name.
  object: /^\d+$/, // heap_graph_object id.
  garbage: undefined,
  bitmaps: undefined,
  maps: /^\w+$/, // Smaps category key.
} as const;

export type StepKind = keyof typeof STEP_ARGS;

export interface Step {
  readonly kind: StepKind;
  readonly arg?: string;
}

export interface DrillState {
  // Tells apart trails that are followed side by side, see investigation.ts.
  readonly investigationId: number;
  readonly upid: number;
  readonly snap: SnapshotSelection;
  // The steps below the overview. Card 0 is the overview, card N is trail[N-1].
  readonly trail: readonly Step[];
}

// A readable id for a step, e.g. "native" or "class:android.graphics.Bitmap".
export function stepId(step: Step): string {
  return step.arg === undefined ? step.kind : `${step.kind}:${step.arg}`;
}

export function parseStepId(id: string): Step | undefined {
  const colon = id.indexOf(':');
  const kind = colon === -1 ? id : id.slice(0, colon);
  const arg = colon === -1 ? undefined : id.slice(colon + 1);
  if (!isStepKind(kind)) return undefined;
  const pattern = STEP_ARGS[kind];
  if (arg === undefined) return pattern === undefined ? {kind} : undefined;
  return pattern?.test(arg) ? {kind, arg} : undefined;
}

function isStepKind(kind: string): kind is StepKind {
  return Object.hasOwn(STEP_ARGS, kind);
}

// Parses "/<investigation>/<upid>/<snapshot>/<step>/<step>...". Returns undefined
// if one of the first three is missing. The trail stops at the first malformed
// step.
export function parseSubpage(subpage: string): DrillState | undefined {
  const [rawInvestigation = '', rawUpid, rawSnap, ...rawSteps] = subpage
    .split('/')
    .filter((s) => s !== '');
  const upid = parseUpid(rawUpid);
  const snap = parseSnapshotSelection(rawSnap);
  if (
    !/^[1-9]\d{0,8}$/.test(rawInvestigation) ||
    upid === undefined ||
    snap === undefined
  ) {
    return undefined;
  }

  const trail: Step[] = [];
  for (const raw of rawSteps) {
    const step = parseStepId(safeDecode(raw));
    if (step === undefined) break;
    trail.push(step);
  }
  return {investigationId: Number(rawInvestigation), upid, snap, trail};
}

function safeDecode(raw: string): string {
  try {
    return decodeURIComponent(raw);
  } catch {
    return '';
  }
}

export function formatSubpage(state: DrillState): string {
  const {investigationId, upid, snap, trail} = state;
  const steps = trail.map((s) =>
    s.arg === undefined ? s.kind : `${s.kind}:${encodeURIComponent(s.arg)}`,
  );
  return `/${[investigationId, upid, formatSnapshotSelection(snap), ...steps].join('/')}`;
}

export function drilldownHref(state: DrillState): string {
  return `#!${DRILLDOWN_ROUTE}${formatSubpage(state)}`;
}

// Takes `step` from card `card`, replacing whatever was below that card.
export function drillInto(
  state: DrillState,
  card: number,
  step: Step,
): DrillState {
  return {...state, trail: [...state.trail.slice(0, card), step]};
}

// Drops every card below card `card`.
export function backTo(state: DrillState, card: number): DrillState {
  return {...state, trail: state.trail.slice(0, card)};
}

// Points the same trail at other snapshots. Object ids belong to one heap dump,
// so the trail is cut at the first object.
export function withSnapshot(
  state: DrillState,
  snap: SnapshotSelection,
): DrillState {
  const firstObject = state.trail.findIndex((s) => s.kind === 'object');
  return {
    ...state,
    snap,
    trail:
      firstObject === -1 || snap.id === state.snap.id
        ? state.trail
        : state.trail.slice(0, firstObject),
  };
}

// The card to bring into view when the page goes from one state to another: the
// first one that is new, or the last one if there is none. Undefined if it is
// the same trail.
export function cardToShow(
  from: DrillState | undefined,
  to: DrillState,
): number | undefined {
  const last = to.trail.length;
  if (
    from === undefined ||
    from.investigationId !== to.investigationId ||
    from.upid !== to.upid
  ) {
    return last;
  }
  const before = from.trail.map(stepId);
  const firstNew = to.trail.findIndex((s, i) => stepId(s) !== before[i]);
  if (firstNew !== -1) return firstNew + 1;
  return last < before.length ? last : undefined;
}
