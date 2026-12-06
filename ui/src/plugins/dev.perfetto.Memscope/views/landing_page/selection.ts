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

// The page-wide snapshot selection, shared between the memory timeline
// (which drives it) and the sections below (which render relative to it).
// Single selections store the resolved dump/snapshot timestamp per source
// directly (never the arbitrary clicked timestamp); range selections store the
// brushed [base, sel] time window.

import type {time} from '../../../../base/time';

export interface DumpSelection {
  readonly smaps?: time;
  readonly java?: time;
  readonly native?: time;
}

export type MemSelection =
  | {
      readonly kind: 'single';
      readonly sel: DumpSelection;
    }
  | {
      readonly kind: 'range';
      readonly base: time;
      readonly sel: time;
    };

export function selectedSmapsTs(
  selection: MemSelection | undefined,
): time | undefined {
  if (selection === undefined) return undefined;
  return selection.kind === 'single' ? selection.sel.smaps : selection.sel;
}

export function selectedJavaTs(
  selection: MemSelection | undefined,
): time | undefined {
  if (selection === undefined) return undefined;
  return selection.kind === 'single' ? selection.sel.java : selection.sel;
}

export function selectedNativeTs(
  selection: MemSelection | undefined,
): time | undefined {
  if (selection === undefined) return undefined;
  return selection.kind === 'single' ? selection.sel.native : selection.sel;
}

export function selectedBaseTs(
  selection: MemSelection | undefined,
): time | undefined {
  return selection?.kind === 'range' ? selection.base : undefined;
}

export function withSelectedJavaTs(
  prev: MemSelection | undefined,
  ts: time,
): MemSelection {
  if (prev?.kind === 'single') {
    return {kind: 'single', sel: {...prev.sel, java: ts}};
  }
  return {kind: 'single', sel: {java: ts}};
}

// The row of a ts-ascending series nearest to `ts`. Falls back to the last row
// when `ts` is undefined (no selection yet → sections show their latest data).
export function nearestByTs<T extends {ts: time}>(
  rows: readonly T[],
  ts?: time,
): T | undefined {
  if (rows.length === 0) return undefined;
  if (ts === undefined) return rows[rows.length - 1];
  let best = rows[0]!;
  let bestDist = ts > best.ts ? ts - best.ts : best.ts - ts;
  for (const r of rows) {
    const dist = ts > r.ts ? ts - r.ts : r.ts - ts;
    if (dist < bestDist) {
      best = r;
      bestDist = dist;
    }
  }
  return best;
}
