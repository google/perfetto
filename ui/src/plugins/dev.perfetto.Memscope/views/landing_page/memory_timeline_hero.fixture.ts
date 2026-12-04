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

// Component harness fixtures for MemoryTimelineHero. Only bundled into the
// component harness (ui/build --enable-component-harness), never shipped.

import m from 'mithril';
import {Time, type time} from '../../../../base/time';
import {
  type FixtureArgs,
  type FixtureModule,
  record,
} from '../../../../component_harness/registry';
import type {Trace} from '../../../../public/trace';
import type {HeapDump} from './java_heap/types';
import type {MainPaneKey} from './memory_route';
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

// Synchronized Memscope recording: 4 aligned capture beats across Smaps,
// Java Heap, and Native Heap within ~0.5s of each other.
const ALIGNED_SMAPS: ReadonlyArray<SmapsSnap> = [
  {ts: sec(6.0), total: 192 * MIB, byCategory: new Map([['native', 68 * MIB]])},
  {
    ts: sec(22.0),
    total: 244 * MIB,
    byCategory: new Map([['native', 104 * MIB]]),
  },
  {
    ts: sec(38.0),
    total: 298 * MIB,
    byCategory: new Map([['native', 146 * MIB]]),
  },
  {
    ts: sec(54.0),
    total: 320 * MIB,
    byCategory: new Map([['native', 166 * MIB]]),
  },
];

const ALIGNED_DUMPS: ReadonlyArray<HeapDump> = [
  {upid: UPID, ts: sec(6.5), processName: PROC_NAME, pid: PID},
  {upid: UPID, ts: sec(22.6), processName: PROC_NAME, pid: PID},
  {upid: UPID, ts: sec(38.4), processName: PROC_NAME, pid: PID},
  {upid: UPID, ts: sec(54.5), processName: PROC_NAME, pid: PID},
];

const ALIGNED_JAVA_BYTES = new Map<bigint, number>([
  [sec(6.5), 42 * MIB],
  [sec(22.6), 58 * MIB],
  [sec(38.4), 69 * MIB],
  [sec(54.5), 76 * MIB],
]);

const ALIGNED_NATIVE: ReadonlyArray<NativeSnap> = [
  {ts: sec(6.2), deltaBytes: 14 * MIB},
  {ts: sec(22.3), deltaBytes: 26 * MIB},
  {ts: sec(38.2), deltaBytes: 31 * MIB},
  {ts: sec(54.2), deltaBytes: 18 * MIB},
];

const ALIGNED_DATA: HeroTimelineData = {
  smaps: ALIGNED_SMAPS,
  nativeSnaps: ALIGNED_NATIVE,
  javaHeapBytesByTs: ALIGNED_JAVA_BYTES,
  rssPoints: RSS_POINTS,
  rssPlotPoints: RSS_POINTS,
  rssMaxBytes: RSS_MAX_BYTES,
};

const JAVA_ONLY_DATA: HeroTimelineData = {
  smaps: [],
  nativeSnaps: [],
  javaHeapBytesByTs: JAVA_HEAP_BYTES,
  rssPoints: [],
  rssPlotPoints: [],
  rssMaxBytes: 0,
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
  readonly activePane?: MainPaneKey;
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
            padding: '10px 14px',
            background: 'var(--pf-color-background)',
          },
        },
        m(MemoryTimelineHero, {
          trace,
          upid: UPID,
          procDumps: dumps,
          activeDump,
          selection,
          activePane: opts.activePane,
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
  // Full timeline with RSS + Swap curve and Smaps, Java, and Native lanes.
  default: (args) => timelineFixture(args, {}),

  // Brushed diff range showing curtain, handles, per-lane diff lines, and dock Δ.
  range_selected: (args) =>
    timelineFixture(args, {
      initialSelection: {kind: 'range', base: sec(14), sel: sec(43)},
    }),

  // Single snapshot pinned on the timeline.
  pinned: (args) =>
    timelineFixture(args, {
      initialSelection: {
        kind: 'single',
        sel: {smaps: sec(27), java: sec(32), native: sec(26)},
      },
    }),

  // Synchronized Memscope capture beats aligned across Smaps, Java, and Native.
  aligned_memscope: (args) =>
    timelineFixture(args, {
      data: ALIGNED_DATA,
      procDumps: ALIGNED_DUMPS,
      initialSelection: {
        kind: 'single',
        sel: {smaps: sec(22.0), java: sec(22.6), native: sec(22.3)},
      },
    }),

  // Multi-dump Java-only trace (single Java lane + Java dump stepper).
  java_only_multi: (args) =>
    timelineFixture(args, {
      data: JAVA_ONLY_DATA,
      procDumps: PROC_DUMPS,
      activePane: 'java',
    }),

  // Sample lanes only (no process RSS counter track).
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
