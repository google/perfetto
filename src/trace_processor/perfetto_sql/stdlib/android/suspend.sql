--
-- Copyright 2024 The Android Open Source Project
--
-- Licensed under the Apache License, Version 2.0 (the "License");
-- you may not use this file except in compliance with the License.
-- You may obtain a copy of the License at
--
--     https://www.apache.org/licenses/LICENSE-2.0
--
-- Unless required by applicable law or agreed to in writing, software
-- distributed under the License is distributed on an "AS IS" BASIS,
-- WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
-- See the License for the specific language governing permissions and
-- limitations under the License.
--

-- Table of suspended and awake slices.
--
-- Selects either the minimal or full ftrace source depending on what's
-- available, marks suspended periods, and complements them to give awake
-- periods: every machine with suspend slices is awake between them. The
-- primary machine is awake throughout if it never suspended, since the trace
-- starting and ending at all says it was awake. Other machines may have been
-- asleep throughout, so nothing is known of them without suspend slices.
CREATE PERFETTO TABLE android_suspend_state(
  -- Timestamp
  ts TIMESTAMP,
  -- Duration
  dur DURATION,
  -- 'awake' or 'suspended'
  power_state STRING,
  -- Machine identifier for multi-device traces
  machine_id JOINID(machine.id)
)
AS
FROM (
  WITH
    suspend_slice_from_minimal AS (
      SELECT s.ts, s.dur, t.machine_id
      FROM track AS t
      JOIN slice AS s ON s.track_id = t.id
      WHERE
        t.name = 'Suspend/Resume Minimal'
    ),
    suspend_slice_latency AS (
      SELECT s.ts, s.dur, t.machine_id
      FROM slice AS s
      JOIN track AS t ON s.track_id = t.id
      WHERE
        t.name = 'Suspend/Resume Latency'
        AND (s.name = 'syscore_resume(0)' OR s.name = 'timekeeping_freeze(0)')
        AND s.dur != -1
        AND NOT EXISTS (
          SELECT 1
          FROM suspend_slice_from_minimal AS m
          WHERE
            m.machine_id = t.machine_id
        )
    ),
    suspend_slice AS (
      SELECT
        ts,
        dur,
        machine_id,
        lead(ts) OVER (PARTITION BY machine_id ORDER BY ts) AS next_ts
      FROM (
        SELECT ts, dur, machine_id FROM suspend_slice_from_minimal
        UNION ALL
        SELECT ts, dur, machine_id FROM suspend_slice_latency
      )
    )
  -- Drop a suspend that overlaps the next one, which happens with data loss.
  -- An unclosed suspend lasts until the trace ends, so keep it only if it is
  -- the last one.
  SELECT
    ts,
    iif(dur = -1, trace_end() - ts, dur) AS dur,
    machine_id,
    'suspended' AS power_state
  FROM suspend_slice
  WHERE
    iif(dur = -1, next_ts IS NULL, ts + dur <= coalesce(next_ts, trace_end()))
)
|> INTERVAL FILL GAPS WITH (
  SELECT trace_start() AS ts, trace_dur() AS dur, 'awake' AS power_state
) PER machine_id
|> INTERVAL FILL GAPS WITH (
  SELECT
    trace_start() AS ts,
    trace_dur() AS dur,
    0 AS machine_id,
    'awake' AS power_state
) PER machine_id
|> ORDER BY ts;

-- Order by will cause Perfetto table to index by ts.;

-- Extracts the duration without counting CPU suspended time from an event.
-- This is the same as converting an event duration from wall clock to monotonic clock.
-- If there was no CPU suspend, the result is same as |dur|.
CREATE PERFETTO FUNCTION _extract_duration_without_suspend(
  -- Timestamp of event.
  ts TIMESTAMP,
  -- Duration of event.
  dur DURATION
)
RETURNS LONG
AS
SELECT to_monotonic($ts + $dur) - to_monotonic($ts);
