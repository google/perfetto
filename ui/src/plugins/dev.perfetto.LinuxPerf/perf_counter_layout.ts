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

// Pure helpers deciding how Linux perf counter tracks are named and ordered.

// A trailing perf event modifier list, e.g. the `uk` in `cycles:uk` or the
// `ppp` in `cycles:ppp`.
const MODIFIERS = /^[ukhIGHpPSDWebRx]+$/;

// Term keys in `<event>/<terms>/` which configure how an event is recorded
// rather than which event it is.
const RECORDING_TERMS = new Set([
  'aux-output',
  'aux-sample-size',
  'call-graph',
  'freq',
  'inherit',
  'max-stack',
  'no-inherit',
  'no-overwrite',
  'overwrite',
  'percore',
  'period',
  'stack-size',
  'time',
]);

// `<prefix>/<terms>/<modifiers>`, e.g. `cpu/cycles/P` or `cycles/freq=8000/`.
const SLASH_FORM = /^([^/]+)\/([^/]*)\/([A-Za-z]*)$/;

// `<subsystem>:<event>`, e.g. `sched:sched_switch`.
const COLON_FORM = /^([A-Za-z0-9_.-]+):([A-Za-z0-9_.-]+)$/;

/**
 * Returns true if `name` is a tracepoint event (`<subsystem>:<event>`), as
 * opposed to an event with a modifier list such as `cycles:u`.
 */
export function isTracepointEvent(name: string): boolean {
  const match = COLON_FORM.exec(name);
  return match !== null && !MODIFIERS.test(match[2] ?? '');
}

/**
 * Returns the event in `name` without recording modifiers:
 * - `cycles:u` and `cycles:ppp` -> `cycles`
 * - `cycles/freq=8000/` -> `cycles`
 * - `cpu/cycles/P` and `cpu_core/instructions/` -> `cycles`, `instructions`
 * - `cpu/event=0x3c,name=foo/` -> `foo`
 * Names which are not recognized (including tracepoints and raw PMU encodings
 * like `cpu/event=0x3c/`) are returned unchanged.
 */
export function perfEventDisplayName(name: string): string {
  const slash = SLASH_FORM.exec(name);
  if (slash !== null) {
    const prefix = slash[1] ?? '';
    const terms = (slash[2] ?? '').split(',').filter((t) => t !== '');
    const named = terms.find((t) => t.startsWith('name='));
    if (named !== undefined) {
      return named.substring('name='.length);
    }
    const bare = terms.filter((t) => !t.includes('='));
    const assignments = terms.filter((t) => t.includes('='));
    const onlyRecordingTerms = assignments.every((t) =>
      RECORDING_TERMS.has(t.substring(0, t.indexOf('='))),
    );
    if (onlyRecordingTerms) {
      // `<pmu>/<event>,<recording terms>/`: the bare term names the event.
      const [event] = bare;
      if (bare.length === 1 && event !== undefined) {
        return event;
      }
      // `<event>/<recording terms>/`: the prefix names the event.
      if (bare.length === 0 && assignments.length > 0) {
        return prefix;
      }
    }
    return name;
  }
  const colon = COLON_FORM.exec(name);
  if (colon !== null && MODIFIERS.test(colon[2] ?? '')) {
    return colon[1] ?? name;
  }
  return name;
}

export interface PerfCounterTrack {
  readonly name: string;
  readonly cpu?: number;
}

export interface PerfEventGroup<T extends PerfCounterTrack> {
  // The event name as recorded in the trace.
  readonly name: string;
  // The name to show for the event.
  readonly displayName: string;
  readonly isTracepoint: boolean;
  // The tracks for this event, ordered by CPU.
  readonly tracks: ReadonlyArray<T>;
}

/**
 * Groups counter tracks by event and orders them: other events before
 * tracepoints, then by display name; tracks within an event by CPU.
 *
 * Events whose display names collide (e.g. `cycles:u` and `cycles:k`) keep
 * their full names so they remain distinguishable.
 */
export function groupPerfCounterTracks<T extends PerfCounterTrack>(
  tracks: ReadonlyArray<T>,
): PerfEventGroup<T>[] {
  const byName = new Map<string, T[]>();
  for (const track of tracks) {
    const list = byName.get(track.name);
    if (list === undefined) {
      byName.set(track.name, [track]);
    } else {
      list.push(track);
    }
  }

  const displayNameCounts = new Map<string, number>();
  for (const name of byName.keys()) {
    const displayName = perfEventDisplayName(name);
    displayNameCounts.set(
      displayName,
      (displayNameCounts.get(displayName) ?? 0) + 1,
    );
  }

  const groups: PerfEventGroup<T>[] = [];
  for (const [name, list] of byName) {
    const shortName = perfEventDisplayName(name);
    const unique = displayNameCounts.get(shortName) === 1;
    groups.push({
      name,
      displayName: unique ? shortName : name,
      isTracepoint: isTracepointEvent(name),
      tracks: [...list].sort((a, b) => (a.cpu ?? -1) - (b.cpu ?? -1)),
    });
  }
  return groups.sort((a, b) => {
    if (a.isTracepoint !== b.isTracepoint) {
      return a.isTracepoint ? 1 : -1;
    }
    return (
      compareStrings(
        a.displayName.toLowerCase(),
        b.displayName.toLowerCase(),
      ) || compareStrings(a.name, b.name)
    );
  });
}

function compareStrings(a: string, b: string): number {
  return a < b ? -1 : a > b ? 1 : 0;
}
