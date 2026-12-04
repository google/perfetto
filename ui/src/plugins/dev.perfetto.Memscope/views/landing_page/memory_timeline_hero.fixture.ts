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

// Component harness fixtures for MemoryTimelineHero (Two-Tier Aligned Capture
// Filmstrip + RSS Scrubber). Only bundled into the component harness
// (ui/build --enable-component-harness), never shipped.

import m from 'mithril';
import {Time, type time} from '../../../../base/time';
import {
  type FixtureArgs,
  type FixtureModule,
  record,
} from '../../../../component_harness/registry';
import type {Trace} from '../../../../public/trace';
import type {HeapDump} from './java_heap/types';
import {
  type HeroTimelineData,
  MemoryTimelineHero,
  type NativeSnap,
  type RssPoint,
  type SmapsSnap,
} from './memory_timeline_hero';
import type {MemSelection} from './selection';

const MIB = 1024 * 1024;
const TRACE_START = Time.fromRaw(1_000_000_000_000n);
const TRACE_DURATION_S = 60;
const TRACE_END = sec(TRACE_DURATION_S);
const UPID = 42;
const PID = 4210;
const PROC_NAME = 'com.example.photos';

function sec(s: number): time {
  return Time.fromRaw(TRACE_START + BigInt(Math.round(s * 1e9)));
}

function makeFakeTrace(): Trace {
  return {
    traceInfo: {
      uuid: 'fixture-memory-timeline',
      start: TRACE_START,
      end: TRACE_END,
    },
  } as unknown as Trace;
}

const SMAPS_SNAPS: ReadonlyArray<SmapsSnap> = [
  {
    ts: sec(2),
    total: 185 * MIB,
    byCategory: new Map([
      ['native', 62 * MIB],
      ['java', 48 * MIB],
      ['file', 55 * MIB],
      ['other', 20 * MIB],
    ]),
  },
  {
    ts: sec(14),
    total: 212 * MIB,
    byCategory: new Map([
      ['native', 84 * MIB],
      ['java', 52 * MIB],
      ['file', 56 * MIB],
      ['other', 20 * MIB],
    ]),
  },
  {
    ts: sec(27),
    total: 248 * MIB,
    byCategory: new Map([
      ['native', 112 * MIB],
      ['java', 58 * MIB],
      ['file', 57 * MIB],
      ['other', 21 * MIB],
    ]),
  },
  {
    ts: sec(41),
    total: 294 * MIB,
    byCategory: new Map([
      ['native', 148 * MIB],
      ['java', 66 * MIB],
      ['file', 58 * MIB],
      ['other', 22 * MIB],
    ]),
  },
  {
    ts: sec(56),
    total: 318 * MIB,
    byCategory: new Map([
      ['native', 168 * MIB],
      ['java', 68 * MIB],
      ['file', 59 * MIB],
      ['other', 23 * MIB],
    ]),
  },
];

const PROC_DUMPS: ReadonlyArray<HeapDump> = [
  {upid: UPID, ts: sec(8), processName: PROC_NAME, pid: PID},
  {upid: UPID, ts: sec(32), processName: PROC_NAME, pid: PID},
  {upid: UPID, ts: sec(52), processName: PROC_NAME, pid: PID},
];

const JAVA_HEAP_BYTES = new Map<bigint, number>([
  [sec(8), 44 * MIB],
  [sec(32), 61 * MIB],
  [sec(52), 72 * MIB],
]);

const NATIVE_SNAPS: ReadonlyArray<NativeSnap> = [
  {ts: sec(5), deltaBytes: 12 * MIB},
  {ts: sec(12), deltaBytes: 18 * MIB},
  {ts: sec(19), deltaBytes: -4 * MIB},
  {ts: sec(26), deltaBytes: 24 * MIB},
  {ts: sec(34), deltaBytes: 19 * MIB},
  {ts: sec(43), deltaBytes: 28 * MIB},
  {ts: sec(51), deltaBytes: 14 * MIB},
  {ts: sec(58), deltaBytes: 9 * MIB},
];

// Realistic 60s RSS + Swap counter curve with steady growth and a spike.
const RSS_POINTS: ReadonlyArray<RssPoint> = [
  [0, 178, 122, 56, 8],
  [3, 184, 128, 56, 8],
  [7, 196, 139, 57, 10],
  [11, 208, 150, 58, 12],
  [15, 216, 158, 58, 14],
  [19, 210, 153, 57, 14],
  [23, 232, 174, 58, 18],
  [28, 254, 195, 59, 24],
  [33, 268, 208, 60, 28],
  [37, 306, 246, 60, 36],
  [41, 294, 234, 60, 38],
  [45, 286, 227, 59, 42],
  [49, 304, 244, 60, 46],
  [53, 316, 255, 61, 48],
  [57, 322, 261, 61, 50],
  [60, 318, 258, 60, 50],
].map(([s, totalMib, anonMib, fileMib, swapMib]) => ({
  ts: sec(s ?? 0),
  totalRssSwap: (totalMib ?? 0) * MIB,
  anonSwap: (anonMib ?? 0) * MIB,
  fileBytes: (fileMib ?? 0) * MIB,
  swapBytes: (swapMib ?? 0) * MIB,
}));

const RSS_MAX_BYTES = 322 * MIB;

const BASE_DATA: HeroTimelineData = {
  smaps: SMAPS_SNAPS,
  nativeSnaps: NATIVE_SNAPS,
  javaHeapBytesByTs: JAVA_HEAP_BYTES,
  rssPoints: RSS_POINTS,
  rssPlotPoints: RSS_POINTS,
  rssMaxBytes: RSS_MAX_BYTES,
};

// Aligned Memscope capture bursts: Smaps + Java + Native triggered together
// within <1s at discrete moments so each burst clusters into one snapshot card.
const ALIGNED_SMAPS: ReadonlyArray<SmapsSnap> = [
  {ts: sec(7.8), total: 185 * MIB, byCategory: new Map()},
  {ts: sec(23.9), total: 221 * MIB, byCategory: new Map()},
  {ts: sec(35.8), total: 274 * MIB, byCategory: new Map()},
  {ts: sec(51.7), total: 318 * MIB, byCategory: new Map()},
];

const ALIGNED_DUMPS: ReadonlyArray<HeapDump> = [
  {upid: UPID, ts: sec(8.0), processName: PROC_NAME, pid: PID},
  {upid: UPID, ts: sec(36.0), processName: PROC_NAME, pid: PID},
  {upid: UPID, ts: sec(52.0), processName: PROC_NAME, pid: PID},
];

const ALIGNED_JAVA_BYTES = new Map<bigint, number>([
  [sec(8.0), 44 * MIB],
  [sec(36.0), 61 * MIB],
  [sec(52.0), 74 * MIB],
]);

const ALIGNED_NATIVE: ReadonlyArray<NativeSnap> = [
  {ts: sec(8.3), deltaBytes: 14 * MIB},
  {ts: sec(24.2), deltaBytes: 22 * MIB},
  {ts: sec(36.4), deltaBytes: 31 * MIB},
  {ts: sec(52.3), deltaBytes: 26 * MIB},
];

const ALIGNED_BURSTS_DATA: HeroTimelineData = {
  smaps: ALIGNED_SMAPS,
  nativeSnaps: ALIGNED_NATIVE,
  javaHeapBytesByTs: ALIGNED_JAVA_BYTES,
  rssPoints: RSS_POINTS,
  rssPlotPoints: RSS_POINTS,
  rssMaxBytes: RSS_MAX_BYTES,
};

const EMPTY_DATA: HeroTimelineData = {
  smaps: [],
  nativeSnaps: [],
  javaHeapBytesByTs: new Map(),
  rssPoints: [],
  rssPlotPoints: [],
  rssMaxBytes: 0,
};

interface FixtureOpts {
  readonly data?: HeroTimelineData;
  readonly procDumps?: ReadonlyArray<HeapDump>;
  readonly initialSelection?: MemSelection;
  readonly loading?: boolean;
}

function timelineFixture(args: FixtureArgs, opts: FixtureOpts): m.Component {
  const trace = makeFakeTrace();
  const dumps = opts.procDumps ?? PROC_DUMPS;
  let selection: MemSelection | undefined = opts.initialSelection;
  let activeDump: HeapDump | undefined = dumps[dumps.length - 1];

  return {
    view: () =>
      m(
        'div',
        {
          style: {
            width: args.width ?? '960px',
          },
        },
        m(MemoryTimelineHero, {
          trace,
          upid: UPID,
          procDumps: dumps,
          activeDump,
          selection,
          data: opts.loading ? undefined : (opts.data ?? BASE_DATA),
          onSelect: (next) => {
            selection = next;
            if (next === undefined) {
              record({event: 'select', kind: undefined});
            } else if (next.kind === 'range') {
              record({
                event: 'select',
                kind: 'range',
                base: Number(next.base - TRACE_START),
                sel: Number(next.sel - TRACE_START),
              });
            } else {
              record({
                event: 'select',
                kind: 'single',
                smaps:
                  next.sel.smaps !== undefined
                    ? Number(next.sel.smaps - TRACE_START)
                    : undefined,
                java:
                  next.sel.java !== undefined
                    ? Number(next.sel.java - TRACE_START)
                    : undefined,
                native:
                  next.sel.native !== undefined
                    ? Number(next.sel.native - TRACE_START)
                    : undefined,
              });
            }
          },
          onSelectDump: (dump) => {
            activeDump = dump;
            record({
              event: 'selectDump',
              ts: Number(dump.ts - TRACE_START),
            });
          },
        }),
      ),
  };
}

export default {
  // Full timeline with RSS + Swap sparkline and snapshot filmstrip cards.
  default: (args) => timelineFixture(args, {}),

  // Aligned Memscope capture bursts clustering Smaps + Java + Native into
  // cohesive snapshot cards.
  aligned_bursts: (args) =>
    timelineFixture(args, {
      data: ALIGNED_BURSTS_DATA,
      procDumps: ALIGNED_DUMPS,
      initialSelection: {
        kind: 'range',
        base: sec(8.0),
        sel: sec(52.0),
      },
    }),

  // Brushed / compared diff range showing BASE/ACTIVE cards, highlight bridge,
  // header Δ pill, and sparkline selection curtain.
  range_selected: (args) =>
    timelineFixture(args, {
      initialSelection: {kind: 'range', base: sec(14), sel: sec(41)},
    }),

  // Single snapshot pinned on the filmstrip and sparkline.
  pinned: (args) =>
    timelineFixture(args, {
      initialSelection: {
        kind: 'single',
        sel: {smaps: sec(27), java: sec(32), native: sec(26)},
      },
    }),

  // Sample markers and filmstrip cards only (no process RSS counter track).
  samples_only: (args) =>
    timelineFixture(args, {
      data: {
        ...BASE_DATA,
        rssPoints: [],
        rssPlotPoints: [],
        rssMaxBytes: 0,
      },
    }),

  // No RSS counters and no snapshots.
  empty: (args) =>
    timelineFixture(args, {
      data: EMPTY_DATA,
      procDumps: [],
    }),

  // Async loading placeholder state.
  loading: (args) =>
    timelineFixture(args, {
      loading: true,
    }),
} satisfies FixtureModule;
