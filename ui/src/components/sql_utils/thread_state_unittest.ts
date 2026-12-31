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
import {loadTestTrace} from '../../trace_processor/test_engine';
import {
  getThreadState,
  getThreadStateFromConstraints,
  translateState,
} from './thread_state';

const SYSTRACE = `# tracer: nop
#
#           TASK-PID   TGID  CPU#  ||||    TIMESTAMP  FUNCTION
#              | |      |     |    ||||       |         |
           alpha-101   (  100) [000] ....   1.000000: sched_switch: prev_comm=alpha prev_pid=101 prev_prio=120 prev_state=D ==> next_comm=beta next_pid=102 next_prio=115
            beta-102   (  100) [000] ....   1.000010: sched_blocked_reason: pid=101 iowait=1 caller=ext4_sync_file
            beta-102   (  100) [000] ....   1.000200: sched_waking: comm=alpha pid=101 prio=120 success=1 target_cpu=000
            beta-102   (  100) [000] ....   1.000300: sched_switch: prev_comm=beta prev_pid=102 prev_prio=115 prev_state=R+ ==> next_comm=alpha next_pid=101 next_prio=120
           alpha-101   (  100) [000] ....   1.000500: sched_switch: prev_comm=alpha prev_pid=101 prev_prio=120 prev_state=S ==> next_comm=swapper/0 next_pid=0 next_prio=120
`;

describe('translateState', () => {
  test('translates undefined, null, self-describing, kernel, and compound states', () => {
    expect(translateState(undefined)).toBe('');
    expect(translateState(null)).toBe('Unknown');
    expect(translateState('Running')).toBe('Running');
    expect(translateState('Created')).toBe('Created');
    expect(translateState('R')).toBe('Runnable');
    expect(translateState('S')).toBe('Sleeping');
    expect(translateState('D', true)).toBe('Uninterruptible Sleep (IO)');
    expect(translateState('D', false)).toBe('Uninterruptible Sleep (non-IO)');
    expect(translateState('R+')).toBe('Runnable (Preempted)');
    expect(translateState('DK')).toBe('Uninterruptible Sleep + Wake Kill');
    expect(translateState('?')).toBe('?');
  });
});

describe('thread_state sql_utils with real engine', () => {
  let engine: Awaited<ReturnType<typeof loadTestTrace>> | undefined;

  beforeAll(async () => {
    engine = await loadTestTrace(
      Uint8Array.from(new TextEncoder().encode(SYSTRACE)),
    );
  });

  afterAll(() => {
    engine?.[Symbol.dispose]();
  });

  test('getThreadStateFromConstraints returns states with blockedFunction, ioWait, waker, and sched priority', async () => {
    const states = await getThreadStateFromConstraints(engine!, {
      filters: ['utid = (SELECT utid FROM thread WHERE tid = 101)'],
      orderBy: ['ts'],
    });

    // Expected states for alpha (tid 101):
    // 1. D (IO) with blocked_function=ext4_sync_file from 1.000000 to 1.000200
    // 2. R (woken by beta at 1.000200) from 1.000200 to 1.000300
    // 3. Running on CPU 0 (prio 120, linked to sched) from 1.000300 to 1.000500
    // 4. S from 1.000500 onwards
    const ioBlocked = states.find((s) => s.blockedFunction !== undefined);
    expect(ioBlocked).toBeDefined();
    expect(ioBlocked?.state).toBe('Uninterruptible Sleep (IO)');
    expect(ioBlocked?.blockedFunction).toBe('ext4_sync_file');
    expect(ioBlocked?.ts).toBe(Time.fromRaw(1_000_000_000n));
    expect(ioBlocked?.dur).toBe(200_000n);
    expect(ioBlocked?.schedSqlId).toBeUndefined();
    expect(ioBlocked?.thread?.name).toBe('alpha');

    const runnable = states.find((s) => s.state === 'Runnable');
    expect(runnable).toBeDefined();
    expect(runnable?.ts).toBe(Time.fromRaw(1_000_200_000n));
    expect(runnable?.dur).toBe(100_000n);
    expect(runnable?.wakerUtid).toBeDefined();
    expect(runnable?.wakerId).toBeDefined();

    const running = states.find((s) => s.state === 'Running');
    expect(running).toBeDefined();
    expect(running?.ts).toBe(Time.fromRaw(1_000_300_000n));
    expect(running?.dur).toBe(200_000n);
    expect(running?.cpu).toBe(0);
    expect(running?.priority).toBe(120);
    expect(running?.schedSqlId).toBeDefined();
  });

  test('getThreadState fetches a single thread state by id and returns undefined when missing', async () => {
    const all = await getThreadStateFromConstraints(engine!, {
      filters: ["state = 'Running'"],
      orderBy: ['ts'],
      limit: 1,
    });
    expect(all.length).toBe(1);

    const fetched = await getThreadState(engine!, all[0]!.id);
    expect(fetched).toEqual(all[0]);

    expect(await getThreadState(engine!, 999999)).toBeUndefined();
  });
});
