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

// Reads the shape of a memory curve, which is what tells a leak from a cache:
// a leak keeps growing, a cache stops at its limit.

import {Intent} from '../../widgets/common';

export type TrendShape =
  'growing' | 'capped' | 'shrinking' | 'flat' | 'bouncing';

// Changes smaller than this share of the peak are noise.
const NOISE = 0.05;
// Values that differ by less than this share of the peak stay put.
const STILL = 0.01;
const MIN_POINTS = 3;

// Classifies a series of sizes, one per snapshot. Returns undefined when there
// are too few snapshots to tell.
export function classifyTrend(
  values: readonly number[],
): TrendShape | undefined {
  if (values.length < MIN_POINTS) return undefined;
  const peak = Math.max(...values);
  const low = Math.min(...values);
  if (peak <= 0 || peak - low <= peak * NOISE) return 'flat';

  const first = values[0]!;
  const last = values[values.length - 1]!;
  const isAtPeak = (v: number) => v >= peak * (1 - NOISE);

  // A ceiling is a peak that is reached early and seen again and again, or one
  // where the values end up staying put. Steady growth also has a few values
  // near its peak, but only at the end and still rising.
  const atPeak = values.filter(isAtPeak).length;
  const firstAtPeak = values.findIndex(isAtPeak);
  const keepsHittingPeak =
    atPeak >= Math.max(MIN_POINTS, values.length * 0.3) &&
    firstAtPeak <= values.length / 2;
  const staysAtPeak = values
    .slice(-Math.max(MIN_POINTS, Math.ceil(values.length / 5)))
    .every((v) => v >= peak * (1 - STILL));
  if (!isAtPeak(first) && (keepsHittingPeak || staysAtPeak)) return 'capped';

  let ups = 0;
  let downs = 0;
  for (let i = 1; i < values.length; i++) {
    const delta = values[i]! - values[i - 1]!;
    if (delta > 0) ups++;
    if (delta < 0) downs++;
  }
  const moves = ups + downs;
  if (isAtPeak(last) && ups / moves >= 0.6) return 'growing';
  if (isAtPeak(first) && downs / moves >= 0.6) return 'shrinking';
  return 'bouncing';
}

export const TREND_INFO: Record<
  TrendShape,
  {
    readonly label: string;
    readonly icon: string;
    readonly intent: Intent;
    readonly meaning: string;
  }
> = {
  growing: {
    label: 'Keeps growing',
    icon: 'trending_up',
    intent: Intent.Danger,
    meaning: 'It grows from snapshot to snapshot, like a leak does.',
  },
  capped: {
    label: 'Levels off',
    icon: 'vertical_align_top',
    intent: Intent.Primary,
    meaning: 'It stops growing at some size, like a cache with a limit.',
  },
  shrinking: {
    label: 'Shrinks',
    icon: 'trending_down',
    intent: Intent.Success,
    meaning: 'It gets smaller over the trace.',
  },
  flat: {
    label: 'Flat',
    icon: 'trending_flat',
    intent: Intent.Success,
    meaning: 'It barely changes over the trace, so it is not leaking.',
  },
  bouncing: {
    label: 'Goes up and down',
    icon: 'swap_vert',
    intent: Intent.None,
    meaning: 'It is allocated and freed repeatedly.',
  },
};
