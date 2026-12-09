--
-- Copyright 2026 The Android Open Source Project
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

INCLUDE PERFETTO MODULE android.process_metadata;

INCLUDE PERFETTO MODULE intervals.overlap;

-- Ordering follows the declaration order of ProcessStateEnum in
-- protos/third_party/android/frameworks/base/proto/tracing/frameworks_base_track_event.proto
-- (lines 317-342).
-- Numeric values do not match declaration order because
-- PROCESS_STATE_BOUND_TOP was appended as 1020 while declared between
-- TOP (1002) and FOREGROUND_SERVICE (1003).
-- Explicit unknown states (UNSPECIFIED, UNKNOWN_TO_PROTO, UNKNOWN) sort last.
CREATE PERFETTO TABLE _android_process_state_rank AS
WITH
  r(state, rank) AS (
    VALUES
      ('PROCESS_STATE_PERSISTENT', 0),
      ('PROCESS_STATE_PERSISTENT_UI', 1),
      ('PROCESS_STATE_TOP', 2),
      ('PROCESS_STATE_BOUND_TOP', 3),
      ('PROCESS_STATE_FOREGROUND_SERVICE', 4),
      ('PROCESS_STATE_BOUND_FOREGROUND_SERVICE', 5),
      ('PROCESS_STATE_IMPORTANT_FOREGROUND', 6),
      ('PROCESS_STATE_IMPORTANT_BACKGROUND', 7),
      ('PROCESS_STATE_TRANSIENT_BACKGROUND', 8),
      ('PROCESS_STATE_BACKUP', 9),
      ('PROCESS_STATE_SERVICE', 10),
      ('PROCESS_STATE_RECEIVER', 11),
      ('PROCESS_STATE_TOP_SLEEPING', 12),
      ('PROCESS_STATE_HEAVY_WEIGHT', 13),
      ('PROCESS_STATE_HOME', 14),
      ('PROCESS_STATE_LAST_ACTIVITY', 15),
      ('PROCESS_STATE_CACHED_ACTIVITY', 16),
      ('PROCESS_STATE_CACHED_ACTIVITY_CLIENT', 17),
      ('PROCESS_STATE_CACHED_RECENT', 18),
      ('PROCESS_STATE_CACHED_EMPTY', 19),
      ('PROCESS_STATE_NONEXISTENT', 20),
      ('EXITED', 21),
      ('PROCESS_STATE_UNSPECIFIED', 997),
      ('PROCESS_STATE_UNKNOWN_TO_PROTO', 998),
      ('PROCESS_STATE_UNKNOWN', 999)
  )
SELECT replace(state, 'PROCESS_STATE_', '') AS state, rank FROM r;

-- Intervals of Android framework process states.
-- One interval per state a process was in.
CREATE PERFETTO TABLE _android_process_state_intervals AS
WITH
  process_lifetimes AS (
    SELECT
      p.upid,
      -- AndroidProcessStartEvent only sets fw_start_ts; process.start_ts can
      -- predate the trace, but the initial state is only known from its start.
      -- The initial proc_state may start later than this (state_start_ts).
      max(coalesce(fw.fw_start_ts, p.start_ts, trace_start()), trace_start()) AS start_ts,
      p.end_ts AS death_ts,
      -- Time of the process's first change event, if any.
      s.first_ts
    FROM (
      SELECT upid, min(iif(is_initial = 0, ts, NULL)) AS first_ts
      FROM __intrinsic_android_process_state
      GROUP BY
        upid
    ) AS s
    JOIN process AS p USING (upid)
    LEFT JOIN __intrinsic_android_track_event_process AS fw USING (upid)
  ),
  states AS (
    SELECT
      s.ts,
      s.is_initial,
      s.upid,
      s.proc_state,
      s.reason,
      p.first_ts,
      -- The initial row has no ts. It starts when the process entered the
      -- state (state_start_ts) when known, but, like every other initial
      -- interval, not before the process start clamped to the trace start. The
      -- parser drops a state_start_ts after the event reporting it, so it is
      -- never after the process's first change event.
      max(p.start_ts, coalesce(s.state_start_ts, p.start_ts)) AS initial_start_ts
    FROM __intrinsic_android_process_state AS s
    JOIN process_lifetimes AS p USING (upid)
  ),
  all_events AS (
    SELECT
      -- The initial interval never starts after the first change event.
      iif(
        s.is_initial = 1,
        min(s.initial_start_ts, coalesce(s.first_ts, s.initial_start_ts)),
        s.ts
      ) AS ts,
      s.is_initial,
      s.upid,
      replace(s.proc_state, 'PROCESS_STATE_', '') AS cur_state,
      s.reason AS cur_reason
    FROM states AS s
    UNION ALL
    -- Death is never reported by the state stream, so synthesize it. Left open
    -- ended (dur = -1), as the process never comes back.
    SELECT
      p.death_ts AS ts,
      0 AS is_initial,
      p.upid,
      'EXITED' AS cur_state,
      NULL AS cur_reason
    FROM process_lifetimes AS p
    WHERE
      p.death_ts IS NOT NULL
  ),
  raw_changes AS (
    SELECT
      e.ts,
      e.is_initial,
      e.upid,
      e.cur_state,
      lag(e.cur_state) OVER (
        PARTITION BY
          e.upid
        ORDER BY e.ts, e.is_initial DESC
      ) AS prev_state,
      e.cur_reason
    FROM all_events AS e
  ),
  state_changes AS (
    SELECT
      c.ts,
      coalesce(
        max(
          lead(c.ts) OVER (PARTITION BY c.upid ORDER BY c.ts, c.is_initial DESC)
          - c.ts,
          0
        ),
        -1
      ) AS dur,
      c.upid,
      c.cur_state AS state,
      c.prev_state,
      c.ts
      - lag(c.ts) OVER (PARTITION BY c.upid ORDER BY c.ts, c.is_initial DESC) AS prev_state_duration,
      c.cur_reason AS state_change_reason
    FROM raw_changes AS c
    WHERE
      c.prev_state IS NULL
      OR c.prev_state != c.cur_state
  )
SELECT
  row_number() OVER (ORDER BY c.ts, c.upid) AS id,
  c.ts,
  c.dur,
  c.upid,
  p.pid,
  m.uid,
  m.user_id,
  m.process_name,
  m.package_name,
  m.version_code,
  m.debuggable,
  c.state,
  c.prev_state,
  c.prev_state_duration,
  coalesce(r.rank, 1000) AS state_rank,
  c.state_change_reason,
  iif(c.state = 'NONEXISTENT', fw.hosting_type, NULL) AS hosting_type,
  iif(c.state = 'NONEXISTENT', trim(fw.hosting_name, '{}'), NULL) AS hosting_name,
  iif(c.state = 'NONEXISTENT', fw.trigger_type, NULL) AS trigger_type,
  iif(c.state = 'NONEXISTENT', fw.bind_application_delay_ms, NULL) AS bind_application_delay_ms,
  iif(c.state = 'NONEXISTENT', fw.process_start_delay_ms, NULL) AS process_start_delay_ms,
  iif(c.state = 'EXITED', fw.exit_reason, NULL) AS exit_reason,
  iif(c.state = 'EXITED', fw.exit_sub_reason, NULL) AS exit_subreason
FROM state_changes AS c
JOIN process AS p USING (upid)
LEFT JOIN android_process_metadata AS m USING (upid)
LEFT JOIN _android_process_state_rank AS r ON r.state = c.state
LEFT JOIN __intrinsic_android_track_event_process AS fw USING (upid);

-- Intervals of Android framework process states: one per stretch of time a
-- process spent in a state, with consecutive reports of the same state merged.
-- States are the ProcessStateEnum names without the PROCESS_STATE_ prefix
-- (e.g. TOP, CACHED_EMPTY), or the numeric value when the name is unknown.
-- NONEXISTENT covers the time before the first state of a process started
-- during the trace, and the synthetic EXITED the time after its death.
CREATE PERFETTO VIEW android_process_state_intervals(
  -- Unique id of the interval.
  id ID,
  -- When the process entered the state. When unknown for the first interval,
  -- starts at the process start, or at the trace start if earlier.
  ts TIMESTAMP,
  -- Time spent in the state, or -1 if the process was still in it at the end
  -- of the trace.
  dur DURATION,
  -- Upid of the process.
  upid JOINID(process.id),
  -- Pid of the process.
  pid LONG,
  -- Name of the process.
  process_name STRING,
  -- Framework process state.
  state STRING
)
AS
SELECT id, ts, dur, upid, pid, process_name, state
FROM _android_process_state_intervals;

-- Number of processes concurrently in each framework process state over time.
CREATE PERFETTO TABLE _android_process_state_concurrency AS
SELECT
  row_number() OVER (ORDER BY c.group_name, c.ts) AS id,
  c.ts,
  coalesce(
    lead(c.ts) OVER (PARTITION BY c.group_name ORDER BY c.ts) - c.ts,
    max(trace_end() - c.ts, 0)
  ) AS dur,
  c.group_name AS state,
  coalesce(r.rank, 1000) AS state_rank,
  c.value AS concurrency
FROM intervals_overlap_count_by_group!(
  _android_process_state_intervals, ts, dur, state
) AS c
LEFT JOIN _android_process_state_rank AS r ON r.state = c.group_name;

-- Intervals where each Android process capability flag was enabled.
CREATE PERFETTO TABLE _android_process_capability_intervals AS
WITH
  -- Most rows only change the OOM score: keep the rows where the set of
  -- enabled capabilities changed. arg_set_id identifies the set and is NULL
  -- when it is empty, hence IS NOT.
  set_changes AS MATERIALIZED (
    SELECT id, ts, is_initial, upid, arg_set_id
    FROM (
      SELECT
        id,
        ts,
        is_initial,
        upid,
        arg_set_id,
        lag(arg_set_id) OVER (
          PARTITION BY
            upid
          ORDER BY ts, is_initial DESC, id
        ) AS prev_arg_set_id
      FROM __intrinsic_android_process_state
    )
    WHERE
      prev_arg_set_id IS NOT arg_set_id
  ),
  -- One span per set, from ts to end_ts (NULL while open): the next set or
  -- the death, a synthetic empty set sorted after any event at the same ts.
  set_spans AS (
    SELECT
      ts,
      lead(ts) OVER (PARTITION BY upid ORDER BY ts, is_initial DESC, id) AS end_ts,
      upid,
      arg_set_id
    FROM (
      SELECT
        -- The initial row has no ts: anchor it at the process start, but not
        -- before the trace, as the set is only known from there.
        max(
          coalesce(s.ts, fw.fw_start_ts, p.start_ts, trace_start()),
          trace_start()
        ) AS ts,
        s.is_initial,
        s.id,
        s.upid,
        s.arg_set_id
      FROM set_changes AS s
      JOIN process AS p USING (upid)
      LEFT JOIN __intrinsic_android_track_event_process AS fw USING (upid)
      UNION ALL
      SELECT
        p.end_ts AS ts,
        -1 AS is_initial,
        0 AS id,
        p.upid,
        NULL AS arg_set_id
      FROM (SELECT DISTINCT upid FROM set_changes)
      JOIN process AS p USING (upid)
      WHERE
        p.end_ts IS NOT NULL
    )
  ),
  -- One row per capability of each non-empty span. Spans of one capability
  -- are walked by start time, but what each needs from its predecessor is its
  -- end: prev_end_ts = ts means the capability stayed enabled across the set
  -- change.
  capability_spans AS (
    SELECT
      m.ts,
      m.end_ts,
      m.upid,
      replace(a.string_value, 'PROCESS_CAPABILITY_', '') AS capability,
      lag(m.end_ts) OVER (PARTITION BY m.upid, a.string_value ORDER BY m.ts) AS prev_end_ts
    FROM set_spans AS m
    JOIN args AS a USING (arg_set_id)
    WHERE
      a.flat_key = 'capability_flags'
      AND (m.end_ts IS NULL OR m.end_ts > m.ts)
  ),
  -- Gaps and islands: a span continues the island when the previous one ended
  -- where it starts, otherwise it opens a new one.
  capability_islands AS (
    SELECT
      ts,
      end_ts,
      upid,
      capability,
      sum(iif(prev_end_ts = ts, 0, 1)) OVER (
        PARTITION BY
          upid,
          capability
        ORDER BY ts
      ) AS island
    FROM capability_spans
  )
-- One interval per island, open ended (dur = -1) when its last span is.
SELECT
  row_number() OVER (ORDER BY min(i.ts), i.upid, i.capability) AS id,
  min(i.ts) AS ts,
  iif(count() > count(i.end_ts), -1, max(i.end_ts) - min(i.ts)) AS dur,
  i.upid,
  p.pid,
  m.process_name,
  i.capability
FROM capability_islands AS i
JOIN process AS p USING (upid)
LEFT JOIN android_process_metadata AS m USING (upid)
GROUP BY
  i.upid,
  i.capability,
  i.island;

-- Number of enabled capabilities for each process over time. The weight 0
-- background row per process makes INTERVAL FLATTEN also emit the gaps with
-- no capability.
CREATE PERFETTO TABLE _android_process_capability_count AS
FROM (
  SELECT ts, iif(dur < 0, trace_end() - ts, dur) AS dur, upid, 1 AS n
  FROM _android_process_capability_intervals
  UNION ALL
  SELECT min(ts) AS ts, trace_end() - min(ts) AS dur, upid, 0 AS n
  FROM _android_process_capability_intervals
  GROUP BY
    upid
)
|> INTERVAL FLATTEN PER upid AGGREGATE SUM(n) AS count
|> SELECT ts, upid, count
|> ORDER BY ts;

-- OOM adjustment scores of each process over time, with the reason of the
-- OomAdjuster update that reported each score.
CREATE PERFETTO TABLE _android_process_oom_scores AS
SELECT id, ts, upid, oom_score, reason
FROM (
  SELECT
    -- Anchor the ts-less initial row at process start, clamped to trace_start().
    max(
      coalesce(s.ts, fw.fw_start_ts, p.start_ts, trace_start()),
      trace_start()
    ) AS ts,
    1 AS is_initial,
    s.id,
    s.upid,
    s.oom_score,
    s.reason
  FROM __intrinsic_android_process_state AS s
  JOIN process AS p USING (upid)
  LEFT JOIN __intrinsic_android_track_event_process AS fw USING (upid)
  WHERE
    s.is_initial = 1
    AND s.oom_score IS NOT NULL
    -- -10000 (INVALID_ADJ) means no OOM score is set.
    AND s.oom_score != -10000
  UNION ALL
  SELECT s.ts, 0 AS is_initial, s.id, s.upid, s.oom_score, s.reason
  FROM __intrinsic_android_process_state AS s
  WHERE
    s.is_initial = 0
    AND s.oom_score IS NOT NULL
    AND s.oom_score != -10000
)
ORDER BY
  ts,
  is_initial DESC,
  id;
