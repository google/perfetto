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

import m from 'mithril';
import {ensureExists} from '../../base/assert';
import type {Trace} from '../../public/trace';
import {
  pickBestProc,
  type ProcWithMem,
} from '../dev.perfetto.Memscope/views/landing_page/proc_mem_stats';
import type {
  SnapshotClusterStore,
  SnapshotSelection,
} from '../dev.perfetto.Memscope/views/landing_page/snapshot_clusters';
import type {Card, Scope, SizePoint} from './card';
import {loadCard} from './cards';
import {MemoryData} from './memory_data';
import {
  backTo,
  DRILLDOWN_ROUTE,
  drilldownHref,
  type DrillState,
  formatSubpage,
  parseSubpage,
} from './trail';

// A card that is on its way, there, or failed.
export interface CardSlot {
  readonly promise: Promise<Card>;
  card?: Card;
  trend?: readonly SizePoint[];
  error?: string;
}

/**
 * One trace being drilled into. The page and the assistant both navigate
 * through this. Where they are is in the URL; this keeps what was loaded.
 */
export class DrilldownSession {
  private readonly data: MemoryData;
  private readonly slots = new Map<string, CardSlot>();
  // Why the assistant opened a card, by the URL that ends at it. The numbers it
  // mentions are only right for the snapshots in there.
  private readonly reasons = new Map<string, string>();

  constructor(
    private readonly trace: Trace,
    readonly procs: ProcWithMem,
    private readonly clusters: SnapshotClusterStore,
  ) {
    this.data = new MemoryData(trace.engine);
  }

  // Where the page is, or undefined if another page is open.
  currentState(): DrillState | undefined {
    const route = this.trace.getCurrentRoute();
    return route.page === DRILLDOWN_ROUTE
      ? this.resolve(route.subpage)
      : undefined;
  }

  // The state a URL stands for. Falls back on the overview of the most
  // interesting process if it doesn't match this trace.
  resolve(subpage: string | undefined): DrillState {
    const state = parseSubpage(subpage ?? '');
    return state !== undefined && this.exists(state)
      ? state
      : this.overviewOf(ensureExists(pickBestProc(this.procs)).upid);
  }

  // Whether the trace has the process and the snapshots of a state.
  exists({upid, snap}: DrillState): boolean {
    return this.clusters.resolve(upid, snap) !== undefined;
  }

  overviewOf(upid: number): DrillState {
    return {upid, snap: this.growthSnapshots(upid), trail: []};
  }

  // The snapshots to compare to find what grew: the first and the last, unless
  // there is only one.
  growthSnapshots(upid: number): SnapshotSelection {
    const count = this.clusters.clustersForUpid(upid).length;
    return count > 1 ? {id: count, baseId: 1} : {id: 1};
  }

  scopeOf(state: DrillState): Scope {
    const {active, base} = ensureExists(
      this.clusters.resolve(state.upid, state.snap),
    );
    return {
      upid: state.upid,
      processName: this.procs.find((p) => p.upid === state.upid)?.procName,
      clusters: this.clusters.clustersForUpid(state.upid),
      cur: active,
      base,
    };
  }

  navigate(state: DrillState): void {
    this.trace.navigate(drilldownHref(state));
  }

  // The card at position `index` of the trail (0 is the overview). Starts
  // loading it the first time.
  card(state: DrillState, index: number): CardSlot {
    const step = state.trail[index - 1];
    const key = slotKey(state, index);
    const existing = this.slots.get(key);
    if (existing !== undefined) return existing;

    const slot: CardSlot = {
      promise: loadCard(this.data, this.scopeOf(state), step),
    };
    this.slots.set(key, slot);
    void this.settle(slot);
    return slot;
  }

  private async settle(slot: CardSlot): Promise<void> {
    try {
      slot.card = await slot.promise;
    } catch (e) {
      slot.error = e instanceof Error ? e.message : String(e);
    }
    m.redraw();
    // The card stands without its trend: show an empty chart if that fails.
    slot.trend = await slot.card?.trend?.points.catch(() => []);
    m.redraw();
  }

  // Forgets a card that failed, so it is loaded again.
  retry(state: DrillState, index: number): void {
    this.slots.delete(slotKey(state, index));
  }

  reasonFor(state: DrillState, index: number): string | undefined {
    return this.reasons.get(formatSubpage(backTo(state, index)));
  }

  setReason(state: DrillState, index: number, reason: string): void {
    this.reasons.set(formatSubpage(backTo(state, index)), reason);
  }
}

// Cards only depend on their own step and the snapshots, not on how you got
// there, so they are shared by every trail that includes them.
function slotKey(state: DrillState, index: number): string {
  const step = state.trail[index - 1];
  return formatSubpage({...state, trail: step === undefined ? [] : [step]});
}
