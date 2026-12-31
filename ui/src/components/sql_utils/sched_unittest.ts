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

import {Time} from '../../base/time';
import {NUM} from '../../trace_processor/query_result';
import {loadTestTrace} from '../../trace_processor/test_engine';
import {asSchedSqlId, asUtid} from './core_types';
import {getSched, getSchedFromConstraints, getSchedWakeupInfo} from './sched';

const SYSTRACE = `# tracer: nop
#
#           TASK-PID   TGID  CPU#  ||||    TIMESTAMP  FUNCTION
#              | |      |     |    ||||       |         |
           alpha-101   (  100) [000] ....   1.000000: sched_switch: prev_comm=alpha prev_pid=101 prev_prio=120 prev_state=S ==> next_comm=beta next_pid=102 next_prio=115
            beta-102   (  100) [000] ....   1.000200: sched_waking: comm=alpha pid=101 prio=120 success=1 target_cpu=000
            beta-102   (  100) [000] ....   1.000300: sched_switch: prev_comm=beta prev_pid=102 prev_prio=115 prev_state=S ==> next_comm=alpha next_pid=101 next_prio=120
           alpha-101   (  100) [000] ....   1.000500: sched_switch: prev_comm=alpha prev_pid=101 prev_prio=120 prev_state=S ==> next_comm=swapper/0 next_pid=0 next_prio=120
       swapper/0-0     (    0) [000] ..h.   1.000700: sched_waking: comm=alpha pid=101 prio=120 success=1 target_cpu=000
       swapper/0-0     (    0) [000] ....   1.000800: sched_switch: prev_comm=swapper/0 prev_pid=0 prev_prio=120 prev_state=R ==> next_comm=alpha next_pid=101 next_prio=120
           alpha-101   (  100) [000] ....   1.000900: sched_switch: prev_comm=alpha prev_pid=101 prev_prio=120 prev_state=S ==> next_comm=swapper/0 next_pid=0 next_prio=120
`;

describe('sched sql_utils with real engine', () => {
  let engine: Awaited<ReturnType<typeof loadTestTrace>> | undefined;

  beforeAll(async () => {
    engine = await loadTestTrace(
      Uint8Array.from(new TextEncoder().encode(SYSTRACE)),
    );
  });

  afterAll(() => {
    engine?.[Symbol.dispose]();
  });

  test('getSchedFromConstraints returns sched slices with thread and threadStateId', async () => {
    const slices = await getSchedFromConstraints(engine!, {
      filters: ['sched.utid != 0'],
      orderBy: ['sched.ts'],
    });

    expect(slices.length).toBe(3);

    expect(slices[0]).toMatchObject({
      ts: Time.fromRaw(1_000_000_000n),
      dur: 300_000n,
      cpu: 0,
      priority: 115,
      endState: 'S',
    });
    expect(slices[0]?.thread).toMatchObject({
      tid: 102n,
      name: 'beta',
    });
    expect(slices[0]?.threadStateId).toBeDefined();

    expect(slices[1]).toMatchObject({
      ts: Time.fromRaw(1_000_300_000n),
      dur: 200_000n,
      cpu: 0,
      priority: 120,
      endState: 'S',
    });
    expect(slices[1]?.thread).toMatchObject({
      tid: 101n,
      name: 'alpha',
    });
  });

  test('getSched fetches a single sched slice by id and returns undefined when missing', async () => {
    const slices = await getSchedFromConstraints(engine!, {
      filters: ['sched.utid != 0'],
      orderBy: ['sched.ts'],
      limit: 1,
    });
    expect(slices.length).toBe(1);

    const fetched = await getSched(engine!, slices[0]!.id);
    expect(fetched).toEqual(slices[0]);

    expect(await getSched(engine!, asSchedSqlId(999999))).toBeUndefined();
  });

  test('getSchedWakeupInfo returns waker details for non-IRQ wakeup and omits IRQ wakeup', async () => {
    const betaUtidRes = await engine!.query(
      'SELECT utid FROM thread WHERE tid = 102',
    );
    const betaUtid = asUtid(betaUtidRes.firstRow({utid: NUM}).utid);

    const slices = await getSchedFromConstraints(engine!, {
      filters: ['sched.utid != 0'],
      orderBy: ['sched.ts'],
    });
    expect(slices.length).toBe(3);

    // slices[0] (beta at 1.000000) has no preceding runnable wakeup in the trace.
    expect(await getSchedWakeupInfo(engine!, slices[0]!)).toBeUndefined();

    // slices[1] (alpha at 1.000300) was woken by beta on CPU 0 at 1.000200.
    expect(await getSchedWakeupInfo(engine!, slices[1]!)).toEqual({
      wakeupTs: Time.fromRaw(1_000_200_000n),
      wakerUtid: betaUtid,
      wakerCpu: 0,
    });

    // slices[2] (alpha at 1.000800) was woken from hardirq context, so omitted.
    expect(await getSchedWakeupInfo(engine!, slices[2]!)).toBeUndefined();
  });
});
