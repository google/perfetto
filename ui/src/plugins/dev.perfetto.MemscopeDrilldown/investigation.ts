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

import {type DrillState, type Step, stepId} from './trail';

// Where the trail went from one card, over time.
interface Branches {
  readonly taken: Set<string>; // Step ids.
  // Unset if the trail ended at the card when it was last there.
  last?: Step;
}

/**
 * One trail through a trace. There can be several side by side, like browser
 * tabs. Taking another option from an earlier card replaces the cards below it,
 * but they are remembered: taking the old option again brings them back. Cards
 * that were closed are not.
 */
export class Investigation {
  // By the steps that lead to the card.
  private readonly branches = new Map<string, Branches>();
  private current: DrillState;

  constructor(state: DrillState) {
    this.current = state;
    this.moveTo(state);
  }

  // Where it is, or was when it was last open.
  get state(): DrillState {
    return this.current;
  }

  moveTo(state: DrillState): void {
    if (state.upid !== this.current.upid) this.branches.clear();
    if (state.snap.id !== this.current.snap.id) this.forgetObjects();
    const before = this.current.trail;
    const {trail} = state;
    this.current = state;

    // It is the same trail but shorter if the last cards were closed.
    const end = trail.length;
    if (pathKey(before.slice(0, end)) === pathKey(trail)) {
      this.forgetBelow(before, end);
    }
    trail.forEach((step, card) => {
      const key = pathKey(trail.slice(0, card));
      const branches = this.branches.get(key) ?? {taken: new Set()};
      branches.taken.add(stepId(step));
      branches.last = step;
      this.branches.set(key, branches);
    });
    this.forgetBelow(trail, end);
  }

  // Whether the trail went from card `card` to `step` before.
  hasTaken(card: number, step: Step): boolean {
    return this.branchesOf(card)?.taken.has(stepId(step)) ?? false;
  }

  // Whether the trail also went somewhere else from the card above `card`.
  hasAlternatives(card: number): boolean {
    return card > 0 && (this.branchesOf(card - 1)?.taken.size ?? 0) > 1;
  }

  // Takes `step` from card `card`, along with the cards that were below it.
  take(card: number, step: Step): DrillState {
    const trail = [...this.current.trail.slice(0, card), step];
    for (;;) {
      const next = this.branches.get(pathKey(trail))?.last;
      if (next === undefined) return {...this.current, trail};
      trail.push(next);
    }
  }

  private branchesOf(card: number): Branches | undefined {
    return this.branches.get(pathKey(this.current.trail.slice(0, card)));
  }

  // Don't bring back what is below card `card` of a trail.
  private forgetBelow(trail: readonly Step[], card: number): void {
    for (let i = card; i <= trail.length; i++) {
      const branches = this.branches.get(pathKey(trail.slice(0, i)));
      if (branches !== undefined) branches.last = undefined;
    }
  }

  // Object ids belong to one heap dump.
  private forgetObjects(): void {
    for (const branches of this.branches.values()) {
      if (branches.last?.kind === 'object') branches.last = undefined;
    }
  }
}

function pathKey(trail: readonly Step[]): string {
  return trail.map(stepId).join('\n');
}
