-- Copyright 2025 The Android Open Source Project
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

INCLUDE PERFETTO MODULE counters.intervals;

INCLUDE PERFETTO MODULE android.suspend;

CREATE PERFETTO TABLE _kernel_wakelock_track AS
SELECT id, name, extract_arg(dimension_arg_set_id, 'wakelock_type') AS type
FROM track AS t
WHERE
  type = 'android_kernel_wakelock';

CREATE PERFETTO TABLE _android_kernel_wakelocks_base AS
WITH
  kernel_wakelock_counter AS (
    SELECT *
    FROM counter_leading_intervals!(
      (
        SELECT id, ts, track_id, value
        FROM counter
        WHERE
          track_id IN (SELECT id FROM _kernel_wakelock_track)
      )
    )
  )
SELECT ts, dur, name, type, next_value - value AS held_dur
FROM kernel_wakelock_counter AS c
JOIN _kernel_wakelock_track AS t ON t.id = c.track_id;

-- Compute awake duration once per distinct (ts, dur) poll window rather than
-- span-joining every wakelock track against android_suspend_state.
CREATE PERFETTO TABLE _android_kernel_wakelocks_poll_awake AS
INTERVAL INTERSECTION OF (
  (
    FROM _android_kernel_wakelocks_base
    |> WHERE ts >= 0 AND dur > 0
    |> SELECT ts, dur
    |> DISTINCT
  ) AS p,
  (
    FROM android_suspend_state
    |> WHERE ts >= 0 AND dur > 0
  ) AS s
)
|> EXTEND iif(s.power_state = 'awake', dur, 0) AS awake_dur
|> AGGREGATE
  SUM(dur) AS sum_dur,
  SUM(awake_dur) AS awake_dur
GROUP BY
  p.ts AS ts,
  p.dur AS dur
|> ORDER BY ts, dur;

-- Table of kernel (or native) wakelocks with held duration.
--
-- Subtracts suspended time from each period to calculate the
-- fraction of awake time for which the wakelock was held.
CREATE PERFETTO TABLE android_kernel_wakelocks(
  -- Timestamp.
  ts TIMESTAMP,
  -- Duration.
  dur DURATION,
  -- Duration spent awake.
  awake_dur DURATION,
  -- Kernel or native wakelock name.
  name STRING,
  -- 'kernel' or 'native'.
  type STRING,
  -- Time the wakelock was held.
  held_dur DURATION,
  -- Fraction of awake (not suspended) time the wakelock was held.
  held_ratio DOUBLE
)
AS
SELECT
  b.ts,
  p.sum_dur AS dur,
  p.awake_dur,
  b.name,
  b.type,
  cast_int!(b.held_dur) AS held_dur,
  max(min(b.held_dur / p.awake_dur, 1.0), 0.0) AS held_ratio
FROM _android_kernel_wakelocks_base AS b
JOIN _android_kernel_wakelocks_poll_awake AS p ON b.ts = p.ts AND b.dur = p.dur
ORDER BY
  b.ts,
  b.name;
