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

// How much one owner was used during an interval.
export interface UsageCounts {
  // Its share of the screen: each snapshot hands out 1000 samples between the
  // owners on screen, in proportion to their area.
  readonly screenSamples: number;
  // How long the mouse moved or scrolled over it.
  readonly mouseMs: number;
  // Clicks on it, and commands of its own that the user ran.
  readonly interactions: number;
}

// Passive per-owner accumulator holding the usage counts for a single
// reporting interval. Callers create a new `UsageTotals` for each interval.
export class UsageTotals {
  private readonly byOwner = new Map<string, UsageCounts>();

  // Counts accumulated so far, keyed by owner. Only owners with some usage are
  // present.
  get counts(): ReadonlyMap<string, UsageCounts> {
    return this.byOwner;
  }

  addScreenSamples(owner: string, samples: number): void {
    this.add(owner, {screenSamples: samples, mouseMs: 0, interactions: 0});
  }

  addMouseMs(owner: string, ms: number): void {
    this.add(owner, {screenSamples: 0, mouseMs: ms, interactions: 0});
  }

  addInteraction(owner: string): void {
    this.add(owner, {screenSamples: 0, mouseMs: 0, interactions: 1});
  }

  private add(owner: string, more: UsageCounts): void {
    const old = this.byOwner.get(owner);
    this.byOwner.set(owner, {
      screenSamples: (old?.screenSamples ?? 0) + more.screenSamples,
      mouseMs: (old?.mouseMs ?? 0) + more.mouseMs,
      interactions: (old?.interactions ?? 0) + more.interactions,
    });
  }
}
