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

// What a card says, as plain data. Each kind of step has a loader that turns
// trace data into a Card. CardView draws it and describeCard() spells it out
// for the assistant, so both see the same facts and the same places to go next.

import {formatBytesIec} from '../../base/bytes_format';
import type {time} from '../../base/time';
import {formatDelta} from '../dev.perfetto.Memscope/views/landing_page/mem_format';
import type {SnapshotCluster} from '../dev.perfetto.Memscope/views/landing_page/snapshot_clusters';
import type {Step} from './trail';
import {stepId} from './trail';
import {classifyTrend, TREND_INFO} from './trend';

// The process and snapshots a card describes.
export interface Scope {
  readonly upid: number;
  readonly processName?: string;
  readonly clusters: readonly SnapshotCluster[];
  readonly cur: SnapshotCluster;
  // Set when looking for growth: sizes are then ranked by their change since.
  readonly base?: SnapshotCluster;
}

// Text with emphasis. Plain strings, except for the bits worth noticing.
export type RichText = ReadonlyArray<string | {readonly b: string}>;

export interface SizePoint {
  readonly ts: time;
  readonly bytes: number;
}

export interface Trend {
  readonly title: string;
  // Loaded after the card is shown: it can need every snapshot in the trace.
  readonly points: Promise<readonly SizePoint[]>;
}

// A row of a ranked list: something that uses memory.
export interface Option {
  readonly label: string;
  readonly detail?: string;
  // Where clicking the row leads. Rows without a step are only information.
  readonly step?: Step;
  // Says why this row stands out, e.g. "Start here".
  readonly badge?: string;
  readonly color?: string;
  // Set for names from the code, which are shown in a monospace font.
  readonly isCode?: boolean;
  readonly bytes: number;
  readonly growth?: number;
  readonly series?: readonly number[];
}

export interface OptionList {
  readonly title: string;
  readonly help?: string;
  readonly options: readonly Option[];
  // What the options are a share of, if that is not simply their sum.
  readonly total?: number;
}

export interface Fact {
  readonly label: string;
  readonly value: string;
  readonly detail?: string;
}

export interface Segment {
  readonly label: string;
  readonly bytes: number;
  readonly growth?: number;
  readonly color: string;
}

// One frame of a call stack, innermost first.
export interface StackFrame {
  readonly name: string;
  readonly library?: string;
  // "file:line", when the trace is symbolized.
  readonly source?: string;
  readonly category: 'app' | 'system' | 'runtime';
}

// One object on the way from a GC root to the object(s) of interest.
export interface PathNode {
  readonly label: string;
  // The field of this object that holds the next one.
  readonly field?: string;
  readonly isApp: boolean;
  // Set on the last reference the app's own code makes: the one to cut.
  readonly isCulprit?: boolean;
  // Says why GC starts at this object, e.g. "JNI global".
  readonly root?: string;
  readonly step?: Step;
}

export interface RetentionPath {
  readonly count: number;
  readonly bytes: number;
  readonly nodes: readonly PathNode[];
  // The reference to cut, e.g. "Cache.tiles", if the app's code makes one.
  readonly culprit?: string;
  readonly isStatic?: boolean;
}

// Memory by region at every snapshot, for the stacked chart of the overview.
export interface Composition {
  readonly snapshots: readonly SnapshotCluster[];
  readonly regions: ReadonlyArray<{
    readonly label: string;
    readonly color: string;
    readonly bytes: readonly number[];
  }>;
}

export interface ObjectField {
  readonly name: string;
  readonly value: string;
  readonly bytes?: number;
  readonly step?: Step;
}

export interface BitmapImageData {
  readonly width: number;
  readonly height: number;
  readonly format: string;
  readonly data: Uint8Array;
}

export interface Card {
  readonly kind: string;
  readonly title: string;
  readonly subtitle?: string;
  readonly isCode?: boolean;
  readonly icon: string;
  readonly color: string;
  readonly bytes: number;
  readonly growth?: number;
  // What `bytes` measures, e.g. "resident + swapped".
  readonly measure: string;
  readonly insight?: RichText;
  readonly facts?: readonly Fact[];
  readonly composition?: Composition;
  readonly trend?: Trend;
  readonly split?: {
    readonly title: string;
    readonly segments: readonly Segment[];
  };
  readonly image?: BitmapImageData;
  readonly paths?: {readonly title: string; readonly paths: RetentionPath[]};
  readonly stack?: readonly StackFrame[];
  readonly lists: readonly OptionList[];
  readonly fields?: readonly ObjectField[];
  // Small print about what the data can't tell.
  readonly caveat?: string;
  // The same thing in the Memory Explorer, with every detail.
  readonly explorerHref?: string;
}

// The value rows are ranked by: growth when comparing, size otherwise.
export function rankOf(o: {bytes: number; growth?: number}): number {
  return o.growth ?? o.bytes;
}

export function byRank<T extends {bytes: number; growth?: number}>(
  options: readonly T[],
): T[] {
  return options
    .slice()
    .sort((a, b) => rankOf(b) - rankOf(a) || b.bytes - a.bytes);
}

// Whether something uses memory, or did at the baseline.
export function isPresent(o: {bytes: number; growth?: number}): boolean {
  return o.bytes !== 0 || (o.growth ?? 0) !== 0;
}

// The share of the total that `part` makes up, counting only what grew when
// comparing (shrinking rows would otherwise push shares above 100%).
export function shareOf(
  part: {bytes: number; growth?: number},
  all: ReadonlyArray<{bytes: number; growth?: number}>,
): number {
  const total = all.reduce((sum, o) => sum + Math.max(0, rankOf(o)), 0);
  return total > 0 ? Math.max(0, rankOf(part)) / total : 0;
}

export function percent(fraction: number): string {
  return `${Math.round(fraction * 100)}%`;
}

export function plainText(text: RichText): string {
  return text.map((t) => (typeof t === 'string' ? t : t.b)).join('');
}

// How many rows of each list the assistant gets.
const MAX_DESCRIBED_ROWS = 12;

/** Spells a card out for the assistant. */
export async function describeCard(card: Card): Promise<object> {
  const size = (o: {bytes: number; growth?: number}) => ({
    size: formatBytesIec(o.bytes),
    ...(o.growth !== undefined && {growth: formatDelta(o.growth)}),
  });
  const points = await card.trend?.points;
  const shape = points && classifyTrend(points.map((p) => p.bytes));
  return {
    kind: card.kind,
    title: card.title,
    subtitle: card.subtitle,
    ...size(card),
    measure: card.measure,
    insight: card.insight && plainText(card.insight),
    facts: card.facts?.map(
      (f) => `${f.label}: ${f.value}${f.detail ? ` (${f.detail})` : ''}`,
    ),
    trend: points && {
      sizes: points.map((p) => formatBytesIec(p.bytes)),
      shape: shape && TREND_INFO[shape].label,
    },
    split: card.split?.segments.map((s) => ({label: s.label, ...size(s)})),
    keptAliveBy: card.paths?.paths.map((p) => ({
      objects: p.count,
      size: formatBytesIec(p.bytes),
      referenceToCut: p.culprit,
      path: p.nodes.map((n) => ({
        option: n.step && stepId(n.step),
        label: n.label,
        field: n.field,
        gcRoot: n.root,
      })),
    })),
    callStack: card.stack
      ?.filter((f) => f.category !== 'runtime')
      .map((f) => `${f.name} (${f.source ?? f.library ?? 'unknown'})`),
    fields: card.fields?.slice(0, MAX_DESCRIBED_ROWS).map((f) => ({
      option: f.step && stepId(f.step),
      label: f.name,
      value: f.value,
    })),
    lists: card.lists.map((l) => ({
      title: l.title,
      options: l.options.slice(0, MAX_DESCRIBED_ROWS).map((o) => ({
        option: o.step && stepId(o.step),
        label: o.label,
        detail: o.detail,
        note: o.badge,
        ...size(o),
      })),
      notShown: Math.max(0, l.options.length - MAX_DESCRIBED_ROWS),
    })),
    caveat: card.caveat,
  };
}
