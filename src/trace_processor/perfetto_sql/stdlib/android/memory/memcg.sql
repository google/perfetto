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

INCLUDE PERFETTO MODULE counters.intervals;

-- The memory cgroup (memcg) values recorded by the `linux.cgroup` data source,
-- as intervals: each value holds until the next value of its counter track.
-- One counter track per cgroup and value, for the cgroups of processes
-- (`{apps,system}/uid_<uid>/pid_<pid>`), of uids (`{apps,system}/uid_<uid>`)
-- and the top-level `apps` and `system` cgroups.
--
-- Limits set to "max" (no limit) are +inf. The last value of a track lasts
-- until the end of the trace, including for cgroups of processes that ended.
CREATE PERFETTO TABLE android_memcg_intervals(
  -- Id of the counter value at the start of the interval.
  id ID(counter.id),
  -- Start of the interval.
  ts TIMESTAMP,
  -- Duration of the interval.
  dur DURATION,
  -- Id of the counter track.
  track_id JOINID(track.id),
  -- Level of the cgroup in the hierarchy: 'process' (`pid_<pid>`), 'uid'
  -- (`uid_<uid>`) or 'top' (`apps` or `system`).
  level STRING,
  -- The top-level cgroup ('apps' or 'system') that the cgroup is, or is
  -- under.
  subtree STRING,
  -- The uid of the cgroup, or of its parent for a process. NULL for the
  -- top-level cgroups.
  uid LONG,
  -- The process of the cgroup. NULL unless `level` is 'process'.
  upid JOINID(process.id),
  -- The memcg value: the name of the file without the `memory.` prefix,
  -- followed by the key of the line for files with several values (e.g.
  -- `current`, `high`, `stat.anon`, `events.local.high`).
  key STRING,
  -- The value during the interval: bytes for sizes and limits, cumulative
  -- count for events. +inf for a limit set to "max".
  value DOUBLE,
  -- Difference to the previous value of the track. NULL for the first value
  -- of a track. For limits: +inf when the limit becomes "max", -inf when it
  -- stops being "max", and NULL between two "max" values.
  delta_value DOUBLE
)
AS
WITH
  memcg_tracks AS MATERIALIZED (
    SELECT
      id,
      CASE type
        WHEN 'memcg_process' THEN 'process'
        WHEN 'memcg_uid' THEN 'uid'
        ELSE 'top'
      END AS level,
      extract_arg(dimension_arg_set_id, 'memcg_subtree') AS subtree,
      extract_arg(dimension_arg_set_id, 'uid') AS uid,
      extract_arg(dimension_arg_set_id, 'upid') AS upid,
      extract_arg(dimension_arg_set_id, 'memcg_key') AS key
    FROM counter_track
    WHERE
      type IN ('memcg_process', 'memcg_uid', 'memcg_top')
  ),
  memcg_counters AS (
    SELECT c.id, c.ts, c.track_id, c.value
    FROM counter AS c
    WHERE
      c.track_id IN (SELECT id FROM memcg_tracks)
  )
SELECT
  i.id,
  i.ts,
  i.dur,
  i.track_id,
  t.level,
  t.subtree,
  t.uid,
  t.upid,
  t.key,
  i.value,
  i.delta_value
FROM counter_leading_intervals!(memcg_counters) AS i
JOIN memcg_tracks AS t ON i.track_id = t.id;
