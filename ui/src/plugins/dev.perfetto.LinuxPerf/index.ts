// Copyright (C) 2021 The Android Open Source Project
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

import type {YMode} from '../../components/tracks/counter_track';
import type {PerfettoPlugin} from '../../public/plugin';
import type {Trace} from '../../public/trace';
import {COUNTER_TRACK_KIND} from '../../public/track_kinds';
import {TrackNode} from '../../public/workspace';
import {NUM, NUM_NULL, STR, STR_NULL} from '../../trace_processor/query_result';
import ProcessThreadGroupsPlugin from '../dev.perfetto.ProcessThreadGroups';
import TraceProcessorTrackPlugin from '../dev.perfetto.TraceProcessorTrack';
import {TraceProcessorCounterTrack} from '../dev.perfetto.TraceProcessorTrack/trace_processor_counter_track';
import {
  groupPerfCounterTracks,
  type PerfEventGroup,
} from './perf_counter_layout';

// Places the per-CPU counters after the CPU Scheduling (-50) and CPU Frequency
// (-40) groups and ahead of the default-ordered (0) groups.
const PERF_COUNTERS_SORT_ORDER = -35;

// Places per-thread counters after the thread's callstack (-50), slice (20)
// and other counter (30) tracks.
const THREAD_PERF_COUNTERS_SORT_ORDER = 40;

interface CounterTrack {
  readonly id: number;
  readonly type: string;
  readonly name: string;
  readonly unit?: string;
  readonly cpu?: number;
  readonly utid?: number;
  readonly upid?: number;
}

interface EventNodeOptions {
  readonly yMode: YMode;
  // Prepended to the title of each track.
  readonly titlePrefix: string;
  // Whether nodes are named by their full title, so that they still say what
  // they show when pinned outside their group.
  readonly prefixNames?: boolean;
}

export default class LinuxPerfPlugin implements PerfettoPlugin {
  static readonly id = 'dev.perfetto.LinuxPerf';
  static readonly dependencies = [
    ProcessThreadGroupsPlugin,
    TraceProcessorTrackPlugin,
  ];

  async onTraceLoad(trace: Trace): Promise<void> {
    const tracks = await queryCounterTracks(trace);
    addCpuCounters(
      trace,
      tracks.filter((t) => t.utid === undefined),
    );
    addThreadCounters(
      trace,
      tracks.filter((t) => t.utid !== undefined),
    );
  }
}

async function queryCounterTracks(trace: Trace): Promise<CounterTrack[]> {
  const result = await trace.engine.query(`
    select t.id, t.type, t.name, t.unit, t.cpu, t.utid, thread.upid
    from perf_counter_track t
    left join thread using (utid)
  `);
  const tracks: CounterTrack[] = [];
  for (
    const it = result.iter({
      id: NUM,
      type: STR,
      name: STR_NULL,
      unit: STR_NULL,
      cpu: NUM_NULL,
      utid: NUM_NULL,
      upid: NUM_NULL,
    });
    it.valid();
    it.next()
  ) {
    tracks.push({
      id: it.id,
      type: it.type,
      name: it.name ?? `Counter ${it.id}`,
      unit: it.unit ?? undefined,
      cpu: it.cpu ?? undefined,
      utid: it.utid ?? undefined,
      upid: it.upid ?? undefined,
    });
  }
  return tracks;
}

function addCpuCounters(trace: Trace, tracks: ReadonlyArray<CounterTrack>) {
  if (tracks.length === 0) return;
  const group = new TrackNode({
    name: 'Perf counters',
    isSummary: true,
    sortOrder: PERF_COUNTERS_SORT_ORDER,
  });
  addEventNodes(trace, group, groupPerfCounterTracks(tracks), {
    yMode: 'rate',
    titlePrefix: '',
  });
  trace.defaultWorkspace.addChildInOrder(group);
}

function addThreadCounters(trace: Trace, tracks: ReadonlyArray<CounterTrack>) {
  const byUtid = new Map<number, CounterTrack[]>();
  for (const track of tracks) {
    if (track.utid === undefined) continue;
    const list = byUtid.get(track.utid) ?? [];
    list.push(track);
    byUtid.set(track.utid, list);
  }
  const threadGroups = trace.plugins.getPlugin(ProcessThreadGroupsPlugin);
  for (const [utid, list] of byUtid) {
    const threadGroup = threadGroups.getGroupForThread(utid);
    if (threadGroup === undefined) continue;
    const group = new TrackNode({
      name: `${threadGroup.name} Perf counters`,
      isSummary: true,
      sortOrder: THREAD_PERF_COUNTERS_SORT_ORDER,
    });
    addEventNodes(trace, group, groupPerfCounterTracks(list), {
      yMode: 'delta',
      titlePrefix: `${threadGroup.name} `,
      prefixNames: true,
    });
    threadGroup.addChildInOrder(group);
  }
}

// Adds one node per event to `parent`, tracepoint events last. An event with a
// single track is a plain track; otherwise it is a collapsed group with one
// track per CPU.
function addEventNodes(
  trace: Trace,
  parent: TrackNode,
  events: ReadonlyArray<PerfEventGroup<CounterTrack>>,
  opts: EventNodeOptions,
) {
  for (const event of events) {
    const [first, ...rest] = event.tracks;
    if (first !== undefined && rest.length === 0) {
      const {uri, title} = registerCounterTrack(trace, event, first, opts);
      const name = opts.prefixNames
        ? title
        : first.cpu === undefined
          ? event.displayName
          : `${event.displayName} (Cpu ${first.cpu})`;
      parent.addChildLast(new TrackNode({uri, name}));
      continue;
    }
    const eventGroup = new TrackNode({
      name: opts.prefixNames
        ? `${opts.titlePrefix}${event.displayName}`
        : event.displayName,
      isSummary: true,
    });
    for (const track of event.tracks) {
      const {uri, title} = registerCounterTrack(trace, event, track, opts);
      const name = opts.prefixNames
        ? title
        : track.cpu === undefined
          ? event.displayName
          : `Cpu ${track.cpu}`;
      eventGroup.addChildLast(new TrackNode({uri, name}));
    }
    parent.addChildLast(eventGroup);
  }
}

// Registers the counter track for `track` and returns its URI and title.
function registerCounterTrack(
  trace: Trace,
  event: PerfEventGroup<CounterTrack>,
  track: CounterTrack,
  opts: EventNodeOptions,
): {uri: string; title: string} {
  const uri = `/counter_${track.id}`;
  const {cpu} = track;
  const title =
    cpu === undefined
      ? `${opts.titlePrefix}${event.displayName}`
      : `${opts.titlePrefix}Cpu ${cpu} ${event.displayName}`;
  trace.tracks.registerTrack({
    uri,
    description: `Linux perf event: ${event.name}`,
    tags: {
      kinds: [COUNTER_TRACK_KIND],
      trackIds: [track.id],
      type: track.type,
      cpu,
      utid: track.utid,
      upid: track.upid,
    },
    renderer: new TraceProcessorCounterTrack({
      trace,
      uri,
      yMode: opts.yMode,
      unit: track.unit,
      trackId: track.id,
      trackName: title,
    }),
  });
  return {uri, title};
}
