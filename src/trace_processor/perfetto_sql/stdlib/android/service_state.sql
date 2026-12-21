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

-- Earlier of two nullable timestamps (NULL only when both are NULL).
CREATE PERFETTO FUNCTION _android_service_min_ts(a LONG, b LONG)
RETURNS LONG
AS
SELECT min(coalesce($a, $b), coalesce($b, $a));

-- Duration from ts to the earlier non-null bound of (next_ts, death_ts),
-- clamped to >= 0, or -1 if open-ended.
CREATE PERFETTO FUNCTION _android_service_interval_dur(
  ts LONG,
  next_ts LONG,
  death_ts LONG
)
RETURNS LONG
AS
SELECT coalesce(max(_android_service_min_ts($next_ts, $death_ts) - $ts, 0), -1);

-- Per-process start anchor (clamped to trace_start()) and death timestamp.
CREATE PERFETTO VIEW _android_service_process_bounds AS
SELECT
  p.upid,
  max(coalesce(fw.fw_start_ts, p.start_ts, trace_start()), trace_start()) AS start_ts,
  p.end_ts AS death_ts
FROM process AS p
LEFT JOIN __intrinsic_android_track_event_process AS fw USING (upid);

-- Intervals of Android foreground service (FGS) state.
-- One interval per contiguous FGS period (and type) per (uid, component_name).
-- fgs_types holds a comma-separated readable list of ForegroundServiceTypeFlag
-- names without the FOREGROUND_SERVICE_TYPE_ prefix (NULL when fgs_type = 0).
CREATE PERFETTO TABLE _android_fgs_state_intervals AS
WITH
  decoded_fgs_types AS (
    SELECT
      arg_set_id,
      group_concat(replace(string_value, 'FOREGROUND_SERVICE_TYPE_', ''), ', ') AS fgs_types
    FROM (
      SELECT arg_set_id, string_value
      FROM args
      WHERE
        flat_key = 'foreground_service_type'
      ORDER BY
        arg_set_id,
        id
    )
    GROUP BY
      arg_set_id
  ),
  anchored AS (
    SELECT
      s.id,
      s.is_initial,
      iif(
        s.is_initial = 1,
        _android_service_min_ts(
          max(
            coalesce(pb.start_ts, trace_start()),
            coalesce(s.fgs_start_ts, trace_start())
          ),
          min(iif(s.is_initial = 0, s.ts, NULL)) OVER (
            PARTITION BY
              s.uid,
              s.component_name
          )
        ),
        s.ts
      ) AS ts,
      pb.death_ts,
      s.fgs_start_ts,
      s.upid,
      s.uid,
      s.component_name,
      s.event_name,
      s.fgs_type,
      s.caller_upid,
      s.caller_uid,
      s.arg_set_id
    FROM __intrinsic_android_fgs_state AS s
    LEFT JOIN _android_service_process_bounds AS pb USING (upid)
  ),
  with_prev AS (
    SELECT
      *,
      lag(event_name) OVER w AS prev_event_name,
      lag(upid) OVER w AS prev_upid,
      lag(fgs_type) OVER w AS prev_fgs_type,
      row_number() OVER w AS rn
    FROM anchored
    WINDOW
      w AS (PARTITION BY uid, component_name ORDER BY ts, is_initial DESC, id)
  ),
  transitions AS (
    SELECT *
    FROM with_prev
    WHERE
      rn = 1
      OR (coalesce(event_name, '') = 'fgs_stop')
      != (coalesce(prev_event_name, '') = 'fgs_stop')
      OR upid IS NOT prev_upid
      OR fgs_type IS NOT prev_fgs_type
  ),
  with_end AS (
    SELECT
      *,
      lead(ts) OVER (
        PARTITION BY
          uid,
          component_name
        ORDER BY ts, is_initial DESC, id
      ) AS next_ts
    FROM transitions
  )
SELECT
  row_number() OVER (ORDER BY w.ts, w.uid, w.component_name, w.id) AS id,
  w.ts,
  _android_service_interval_dur(w.ts, w.next_ts, w.death_ts) AS dur,
  w.upid,
  p.pid,
  w.uid,
  m.process_name,
  m.package_name,
  w.component_name,
  w.fgs_type,
  ft.fgs_types,
  w.fgs_start_ts,
  w.caller_upid,
  w.caller_uid,
  w.arg_set_id,
  w.is_initial
FROM with_end AS w
LEFT JOIN process AS p USING (upid)
LEFT JOIN android_process_metadata AS m USING (upid)
LEFT JOIN decoded_fgs_types AS ft USING (arg_set_id)
WHERE
  w.event_name IS NULL
  OR w.event_name != 'fgs_stop';

-- Intervals of Android service binding connection state.
-- One interval per distinct state (host, flags, or deadness) of each bind_id.
-- bind_flags holds a comma-separated readable list of ServiceBindFlag /
-- ServiceBindFlagLongBits names without the SERVICE_BIND_FLAG_[LONG_] prefix.
-- service_dead is 1 if dead, 0 if alive, or NULL if unknown (e.g. a
-- pre-existing binding whose only observed event is service_connection_removed
-- without a snapshot).
CREATE PERFETTO TABLE _android_service_connection_intervals AS
WITH
  decoded_bind_flags AS (
    SELECT
      arg_set_id,
      group_concat(
        replace(
          replace(string_value, 'SERVICE_BIND_FLAG_LONG_', ''),
          'SERVICE_BIND_FLAG_',
          ''
        ),
        ', '
      ) AS bind_flags
    FROM (
      SELECT arg_set_id, string_value
      FROM args
      WHERE
        flat_key IN ('bind_flags_32', 'bind_flags_32_to_64')
      ORDER BY
        arg_set_id,
        id
    )
    GROUP BY
      arg_set_id
  ),
  anchored AS (
    SELECT
      c.id,
      c.is_initial,
      iif(
        c.is_initial = 1,
        _android_service_min_ts(
          max(
            coalesce(cb.start_ts, trace_start()),
            coalesce(c.bind_start_ts, trace_start())
          ),
          min(iif(c.is_initial = 0, c.ts, NULL)) OVER (PARTITION BY c.bind_id)
        ),
        c.ts
      ) AS ts,
      c.bind_start_ts,
      c.bind_id,
      c.host_upid,
      c.host_uid,
      c.component_name,
      c.client_upid,
      c.client_uid,
      c.event_name,
      c.bind_flags_32,
      c.bind_flags_32_to_64,
      c.service_dead,
      c.arg_set_id
    FROM __intrinsic_android_service_connection_state AS c
    LEFT JOIN _android_service_process_bounds AS cb ON cb.upid = c.client_upid
  ),
  carried AS (
    SELECT
      id,
      is_initial,
      ts,
      event_name,
      bind_id,
      last_non_null(bind_start_ts) OVER w AS bind_start_ts,
      last_non_null(host_upid) OVER w AS host_upid,
      last_non_null(host_uid) OVER w AS host_uid,
      coalesce(last_non_null(nullif(component_name, '')) OVER w, '') AS component_name,
      last_non_null(client_upid) OVER w AS client_upid,
      last_non_null(client_uid) OVER w AS client_uid,
      last_non_null(bind_flags_32) OVER w AS bind_flags_32,
      last_non_null(bind_flags_32_to_64) OVER w AS bind_flags_32_to_64,
      last_non_null(service_dead) OVER w AS service_dead,
      -- Use -1 as a sentinel on flag-defining events so clearing all flags to 0
      -- (arg_set_id = NULL) overwrites any earlier non-null arg_set_id.
      nullif(
        last_non_null(
          iif(
            is_initial = 1
            OR event_name IN (
              'service_binding',
              'service_connection_flags_changed'
            ),
            coalesce(arg_set_id, -1),
            NULL
          )
        ) OVER w,
        -1
      ) AS arg_set_id
    FROM anchored
    WINDOW
      w AS (PARTITION BY bind_id ORDER BY ts, is_initial DESC, id)
  ),
  with_prev AS (
    SELECT
      *,
      lag(host_upid) OVER w AS prev_host_upid,
      lag(bind_flags_32) OVER w AS prev_bind_flags_32,
      lag(bind_flags_32_to_64) OVER w AS prev_bind_flags_32_to_64,
      lag(service_dead) OVER w AS prev_service_dead,
      row_number() OVER w AS rn
    FROM carried
    WINDOW
      w AS (PARTITION BY bind_id ORDER BY ts, is_initial DESC, id)
  ),
  transitions AS (
    SELECT *
    FROM with_prev
    WHERE
      event_name = 'service_connection_removed'
      OR rn = 1
      OR host_upid IS NOT prev_host_upid
      OR bind_flags_32 IS NOT prev_bind_flags_32
      OR bind_flags_32_to_64 IS NOT prev_bind_flags_32_to_64
      OR service_dead IS NOT prev_service_dead
  ),
  with_end AS (
    SELECT
      t.*,
      lead(t.ts) OVER (
        PARTITION BY
          t.bind_id
        ORDER BY t.ts, t.is_initial DESC, t.id
      ) AS next_ts,
      -- Close at client death always; close at host death when the service side
      -- is not already marked dead (dead connections remain held by the client).
      _android_service_min_ts(
        cb.death_ts,
        iif(coalesce(t.service_dead, 0) = 0, hb.death_ts, NULL)
      ) AS death_ts
    FROM transitions AS t
    LEFT JOIN _android_service_process_bounds AS hb ON hb.upid = t.host_upid
    LEFT JOIN _android_service_process_bounds AS cb ON cb.upid = t.client_upid
  )
SELECT
  row_number() OVER (ORDER BY w.ts, w.bind_id, w.id) AS id,
  w.ts,
  _android_service_interval_dur(w.ts, w.next_ts, w.death_ts) AS dur,
  w.bind_id,
  w.bind_start_ts,
  w.host_upid,
  hp.pid AS host_pid,
  w.host_uid,
  hm.process_name AS host_process_name,
  w.component_name,
  w.client_upid,
  cp.pid AS client_pid,
  w.client_uid,
  cm.process_name AS client_process_name,
  w.bind_flags_32,
  w.bind_flags_32_to_64,
  bf.bind_flags,
  w.service_dead,
  w.arg_set_id,
  w.is_initial
FROM with_end AS w
LEFT JOIN process AS hp ON hp.upid = w.host_upid
LEFT JOIN android_process_metadata AS hm ON hm.upid = w.host_upid
LEFT JOIN process AS cp ON cp.upid = w.client_upid
LEFT JOIN android_process_metadata AS cm ON cm.upid = w.client_upid
LEFT JOIN decoded_bind_flags AS bf USING (arg_set_id)
WHERE
  w.event_name IS NULL
  OR w.event_name != 'service_connection_removed';

-- Intervals of Android isolated service connection group and importance.
-- One interval per contiguous non-zero (connection_group, connection_importance)
-- period per (uid, component_name).
CREATE PERFETTO TABLE _android_service_group_intervals AS
WITH
  anchored AS (
    SELECT
      s.id,
      s.is_initial,
      iif(
        s.is_initial = 1,
        _android_service_min_ts(
          coalesce(pb.start_ts, trace_start()),
          min(iif(s.is_initial = 0, s.ts, NULL)) OVER (
            PARTITION BY
              s.uid,
              s.component_name
          )
        ),
        s.ts
      ) AS ts,
      pb.death_ts,
      s.upid,
      s.uid,
      s.component_name,
      iif(s.event_name = 'service_destroy', 0, coalesce(s.connection_group, 0)) AS connection_group,
      iif(
        s.event_name = 'service_destroy',
        0,
        coalesce(s.connection_importance, 0)
      ) AS connection_importance,
      s.caller_upid,
      s.caller_uid
    FROM __intrinsic_android_service_group_state AS s
    LEFT JOIN _android_service_process_bounds AS pb USING (upid)
  ),
  with_prev AS (
    SELECT
      *,
      lag(upid) OVER w AS prev_upid,
      lag(connection_group) OVER w AS prev_group,
      lag(connection_importance) OVER w AS prev_importance
    FROM anchored
    WINDOW
      w AS (PARTITION BY uid, component_name ORDER BY ts, is_initial DESC, id)
  ),
  transitions AS (
    SELECT *
    FROM with_prev
    WHERE
      prev_group IS NULL
      OR upid IS NOT prev_upid
      OR prev_group != connection_group
      OR prev_importance != connection_importance
  ),
  with_end AS (
    SELECT
      *,
      lead(ts) OVER (
        PARTITION BY
          uid,
          component_name
        ORDER BY ts, is_initial DESC, id
      ) AS next_ts
    FROM transitions
  )
SELECT
  row_number() OVER (ORDER BY w.ts, w.uid, w.component_name, w.id) AS id,
  w.ts,
  _android_service_interval_dur(w.ts, w.next_ts, w.death_ts) AS dur,
  w.upid,
  p.pid,
  w.uid,
  m.process_name,
  m.package_name,
  w.component_name,
  w.connection_group,
  w.connection_importance,
  w.caller_upid,
  w.caller_uid,
  w.is_initial
FROM with_end AS w
LEFT JOIN process AS p USING (upid)
LEFT JOIN android_process_metadata AS m USING (upid)
WHERE
  w.connection_group != 0
  OR w.connection_importance != 0;
