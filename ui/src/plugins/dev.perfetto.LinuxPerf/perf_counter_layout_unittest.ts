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

import {
  groupPerfCounterTracks,
  isTracepointEvent,
  perfEventDisplayName,
} from './perf_counter_layout';

describe('perfEventDisplayName', () => {
  test.each([
    ['cycles', 'cycles'],
    ['cycles:u', 'cycles'],
    ['cycles:ppp', 'cycles'],
    ['cycles/freq=8000/', 'cycles'],
    ['cycles/period=100000,call-graph=dwarf/u', 'cycles'],
    ['cpu/cycles/P', 'cycles'],
    ['cpu_core/instructions/', 'instructions'],
    ['cpu/instructions,period=1000/', 'instructions'],
    ['cpu/event=0x3c,umask=0x0,name=my_cycles/', 'my_cycles'],
    // Unrecognized forms keep their full name.
    ['cpu/event=0x3c,umask=0x0/', 'cpu/event=0x3c,umask=0x0/'],
    ['cpu/cycles,instructions/', 'cpu/cycles,instructions/'],
    ['sched:sched_switch', 'sched:sched_switch'],
    ['r003c', 'r003c'],
  ])('%s -> %s', (name, expected) => {
    expect(perfEventDisplayName(name)).toBe(expected);
  });
});

test('isTracepointEvent', () => {
  expect(isTracepointEvent('sched:sched_switch')).toBe(true);
  expect(isTracepointEvent('raw_syscalls:sys_enter')).toBe(true);
  expect(isTracepointEvent('cycles:u')).toBe(false);
  expect(isTracepointEvent('cycles')).toBe(false);
  expect(isTracepointEvent('cpu/cycles/P')).toBe(false);
});

test('groupPerfCounterTracks orders events then CPUs', () => {
  const groups = groupPerfCounterTracks([
    {name: 'sched:sched_switch', cpu: 0},
    {name: 'instructions', cpu: 10},
    {name: 'cycles/freq=8000/', cpu: 2},
    {name: 'instructions', cpu: 2},
    {name: 'cycles/freq=8000/', cpu: 10},
    {name: 'cycles/freq=8000/', cpu: 1},
  ]);
  expect(
    groups.map((g) => [
      g.displayName,
      g.isTracepoint,
      g.tracks.map((t) => t.cpu),
    ]),
  ).toEqual([
    ['cycles', false, [1, 2, 10]],
    ['instructions', false, [2, 10]],
    ['sched:sched_switch', true, [0]],
  ]);
});

test('groupPerfCounterTracks keeps full names when short names collide', () => {
  const groups = groupPerfCounterTracks([
    {name: 'cycles:u'},
    {name: 'cycles:k'},
    {name: 'instructions:u'},
  ]);
  expect(groups.map((g) => g.displayName)).toEqual([
    'cycles:k',
    'cycles:u',
    'instructions',
  ]);
});
