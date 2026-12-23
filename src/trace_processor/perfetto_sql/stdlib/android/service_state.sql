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

-- Anchors a synthesized pre-trace initial row at max(process_start,
-- entity_start, trace_start()), capped at the entity's first in-trace event.
CREATE PERFETTO FUNCTION _android_service_anchor_ts(
  process_start_ts LONG,
  entity_start_ts LONG,
  first_event_ts LONG
)
RETURNS LONG
AS
SELECT
  _android_service_min_ts(
    max(
      coalesce($process_start_ts, trace_start()),
      coalesce($entity_start_ts, trace_start())
    ),
    $first_event_ts
  );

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

-- ForegroundServiceTypeFlag bitmask definitions (frameworks_base_common.proto).
CREATE PERFETTO TABLE _android_fgs_type_flag AS
WITH
  flags(bit, name) AS (
    VALUES
      (0x00000001, 'DATA_SYNC'),
      (0x00000002, 'MEDIA_PLAYBACK'),
      (0x00000004, 'PHONE_CALL'),
      (0x00000008, 'LOCATION'),
      (0x00000010, 'CONNECTED_DEVICE'),
      (0x00000020, 'MEDIA_PROJECTION'),
      (0x00000040, 'CAMERA'),
      (0x00000080, 'MICROPHONE'),
      (0x00000100, 'HEALTH'),
      (0x00000200, 'REMOTE_MESSAGING'),
      (0x00000400, 'SYSTEM_EXEMPTED'),
      (0x00000800, 'SHORT_SERVICE'),
      (0x00001000, 'FILE_MANAGEMENT'),
      (0x00002000, 'MEDIA_PROCESSING'),
      (0x40000000, 'SPECIAL_USE')
  )
SELECT bit, name FROM flags;

-- ServiceBindFlag (lower 32 bits) and ServiceBindFlagLongBits (upper 32 bits)
-- definitions from frameworks_base_common.proto.
CREATE PERFETTO TABLE _android_service_bind_flag AS
WITH
  flags(is_long, bit, name) AS (
    VALUES
      (0, 0x00000001, 'AUTO_CREATE'),
      (0, 0x00000002, 'DEBUG_UNBIND'),
      (0, 0x00000004, 'NOT_FOREGROUND'),
      (0, 0x00000008, 'ABOVE_CLIENT'),
      (0, 0x00000010, 'ALLOW_OOM_MANAGEMENT'),
      (0, 0x00000020, 'WAIVE_PRIORITY'),
      (0, 0x00000040, 'IMPORTANT'),
      (0, 0x00000080, 'ADJUST_WITH_ACTIVITY'),
      (0, 0x00000100, 'NOT_PERCEPTIBLE'),
      (0, 0x00000200, 'ALLOW_ACTIVITY_STARTS'),
      (0, 0x00001000, 'INCLUDE_CAPABILITIES'),
      (0, 0x00002000, 'SHARED_ISOLATED_PROCESS'),
      (0, 0x00004000, 'PACKAGE_ISOLATED_PROCESS'),
      (0, 0x00008000, 'NOT_APP_COMPONENT_USAGE'),
      (0, 0x00010000, 'ALMOST_PERCEPTIBLE'),
      (0, 0x00020000, 'BYPASS_POWER_NETWORK_RESTRICTIONS'),
      (0, 0x00040000, 'ALLOW_FOREGROUND_SERVICE_STARTS_FROM_BACKGROUND'),
      (0, 0x00080000, 'SCHEDULE_LIKE_TOP_APP'),
      (0, 0x00100000, 'ALLOW_BACKGROUND_ACTIVITY_STARTS'),
      (0, 0x00200000, 'RESTRICT_ASSOCIATIONS'),
      (0, 0x00400000, 'ALLOW_INSTANT'),
      (0, 0x00800000, 'IMPORTANT_BACKGROUND'),
      (0, 0x01000000, 'ALLOW_WHITELIST_MANAGEMENT'),
      (0, 0x02000000, 'FOREGROUND_SERVICE_WHILE_AWAKE'),
      (0, 0x04000000, 'FOREGROUND_SERVICE'),
      (0, 0x08000000, 'TREAT_LIKE_ACTIVITY'),
      (0, 0x10000000, 'VISIBLE'),
      (0, 0x20000000, 'SHOWING_UI'),
      (0, 0x40000000, 'NOT_VISIBLE'),
      (0, 0x80000000, 'EXTERNAL_SERVICE'),
      (1, 0x00000001, 'BYPASS_USER_NETWORK_RESTRICTIONS'),
      (1, 0x00000002, 'MATCH_QUARANTINED_COMPONENTS'),
      (1, 0x00000004, 'ALLOW_FREEZE'),
      (1, 0x00000008, 'SIMULATE_ALLOW_FREEZE'),
      (1, 0x40000000, 'EXTERNAL_SERVICE_LONG')
  )
SELECT is_long, bit, name FROM flags;

-- Decodes a ForegroundServiceTypeFlag bitmask into a comma-separated list.
CREATE PERFETTO FUNCTION _android_decode_fgs_types(fgs_type LONG)
RETURNS STRING
AS
SELECT group_concat(name, ', ')
FROM (
  SELECT name
  FROM _android_fgs_type_flag
  WHERE
    $fgs_type IS NOT NULL
    AND ($fgs_type & bit) != 0
  ORDER BY
    bit
);

-- Decodes lower-32 and upper-32 ServiceBindFlag bitmasks into a comma-separated
-- list (NULL when no bits are set).
CREATE PERFETTO FUNCTION _android_decode_bind_flags(
  flags_32 LONG,
  flags_32_to_64 LONG
)
RETURNS STRING
AS
SELECT group_concat(name, ', ')
FROM (
  SELECT name
  FROM _android_service_bind_flag
  WHERE
    (is_long = 0 AND $flags_32 IS NOT NULL AND ($flags_32 & bit) != 0)
    OR (is_long = 1
    AND $flags_32_to_64 IS NOT NULL
    AND ($flags_32_to_64 & bit) != 0)
  ORDER BY
    is_long,
    bit
);

-- Per-process start anchor (clamped to trace_start()) and death timestamp.
CREATE PERFETTO VIEW _android_service_process_bounds AS
SELECT
  p.upid,
  max(coalesce(fw.fw_start_ts, p.start_ts, trace_start()), trace_start()) AS start_ts,
  p.end_ts AS death_ts
FROM process AS p
LEFT JOIN __intrinsic_android_track_event_process AS fw USING (upid);

-- Earliest snapshot row per service (CLONE wins over END by ts).
-- Ranked before any active-state filtering so an inactive CLONE snapshot is
-- never overridden by a later active END snapshot.
CREATE PERFETTO VIEW _android_earliest_service_snapshot AS
SELECT
  machine_id,
  host_upid,
  uid,
  component_name,
  is_foreground,
  fgs_type,
  fgs_start_ts,
  connection_group,
  connection_importance
FROM (
  SELECT
    *,
    row_number() OVER (
      PARTITION BY
        machine_id,
        uid,
        component_name
      ORDER BY ts, id
    ) AS rn
  FROM __intrinsic_android_service_state_snapshot
)
WHERE
  rn = 1;

-- Intervals of Android foreground service (FGS) state.
-- One interval per contiguous FGS period (and type) per (uid, component_name).
-- fgs_types holds a comma-separated readable list of ForegroundServiceTypeFlag
-- names without the FOREGROUND_SERVICE_TYPE_ prefix (NULL when fgs_type = 0).
CREATE PERFETTO TABLE _android_fgs_state_intervals AS
WITH
  -- 1. Filter to FGS events and rank them chronologically per service.
  fgs_events AS (
    SELECT
      e.id,
      e.machine_id,
      e.ts,
      s.name AS event_name,
      e.upid,
      coalesce(e.uid, 0) AS uid,
      e.component_name,
      coalesce(e.fgs_type, 0) AS fgs_type,
      coalesce(e.prev_fgs_type, 0) AS prev_fgs_type,
      e.fgs_start_ts,
      e.caller_upid,
      e.caller_uid,
      row_number() OVER (
        PARTITION BY
          e.machine_id,
          coalesce(e.uid, 0),
          e.component_name
        ORDER BY e.ts, e.id
      ) AS rn
    FROM __intrinsic_android_service_state_event AS e
    JOIN slice AS s ON s.id = e.slice_id
    WHERE
      s.name IN ('fgs_start', 'fgs_stop', 'fgs_type_change')
  ),
  -- 2a. Pre-trace FGS state inferred when the earliest event is not fgs_start.
  initial_from_events AS (
    SELECT
      0 AS id,
      machine_id,
      1 AS is_initial,
      NULL AS ts,
      NULL AS event_name,
      upid,
      uid,
      component_name,
      iif(event_name = 'fgs_type_change', prev_fgs_type, fgs_type) AS fgs_type,
      fgs_start_ts,
      NULL AS caller_upid,
      NULL AS caller_uid
    FROM fgs_events
    WHERE
      rn = 1
      AND event_name != 'fgs_start'
  ),
  -- 2b. Pre-trace FGS state from snapshots for services with no FGS events.
  initial_from_snapshots AS (
    SELECT
      0 AS id,
      s.machine_id,
      1 AS is_initial,
      NULL AS ts,
      NULL AS event_name,
      s.host_upid AS upid,
      s.uid,
      s.component_name,
      s.fgs_type,
      s.fgs_start_ts,
      NULL AS caller_upid,
      NULL AS caller_uid
    FROM _android_earliest_service_snapshot AS s
    WHERE
      s.is_foreground = 1
      AND NOT EXISTS (
        SELECT 1
        FROM fgs_events AS e
        WHERE
          e.machine_id = s.machine_id
          AND e.uid = s.uid
          AND e.component_name = s.component_name
      )
  ),
  -- 2c. Combine synthesized initial rows with raw in-trace events.
  all_rows AS (
    SELECT * FROM initial_from_events
    UNION ALL
    SELECT * FROM initial_from_snapshots
    UNION ALL
    SELECT
      id,
      machine_id,
      0 AS is_initial,
      ts,
      event_name,
      upid,
      uid,
      component_name,
      fgs_type,
      fgs_start_ts,
      caller_upid,
      caller_uid
    FROM fgs_events
  ),
  -- 3. Anchor synthesized initial rows to process/FGS start and attach death_ts.
  anchored AS (
    SELECT
      r.id,
      r.machine_id,
      r.is_initial,
      iif(
        r.is_initial = 1,
        _android_service_anchor_ts(
          pb.start_ts,
          r.fgs_start_ts,
          min(iif(r.is_initial = 0, r.ts, NULL)) OVER (
            PARTITION BY
              r.machine_id,
              r.uid,
              r.component_name
          )
        ),
        r.ts
      ) AS ts,
      pb.death_ts,
      r.fgs_start_ts,
      r.upid,
      r.uid,
      r.component_name,
      r.event_name,
      r.fgs_type,
      r.caller_upid,
      r.caller_uid
    FROM all_rows AS r
    LEFT JOIN _android_service_process_bounds AS pb USING (upid)
  ),
  -- 4. Peek at the previous row per service to detect real state transitions.
  with_prev AS (
    SELECT
      *,
      lag(event_name) OVER w AS prev_event_name,
      lag(upid) OVER w AS prev_upid,
      lag(fgs_type) OVER w AS prev_fgs_type,
      row_number() OVER w AS rn
    FROM anchored
    WINDOW
      w AS (
        PARTITION BY
          machine_id,
          uid,
          component_name
        ORDER BY ts, is_initial DESC, id
      )
  ),
  -- 5. Drop consecutive duplicate states (keeping fgs_stop as a closing marker).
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
  -- 6. Stretch each transition to the next transition timestamp.
  with_end AS (
    SELECT
      *,
      lead(ts) OVER (
        PARTITION BY
          machine_id,
          uid,
          component_name
        ORDER BY ts, is_initial DESC, id
      ) AS next_ts
    FROM transitions
  ),
  -- 7. Decode each distinct non-zero FGS bitmask once.
  decoded_fgs_types AS (
    SELECT fgs_type, _android_decode_fgs_types(fgs_type) AS fgs_types
    FROM (
      SELECT DISTINCT fgs_type
      FROM with_end
      WHERE
        fgs_type IS NOT NULL
        AND fgs_type != 0
    )
  )
SELECT
  row_number() OVER (ORDER BY w.ts, w.machine_id, w.uid, w.component_name, w.id) AS id,
  w.machine_id,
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
  w.is_initial
FROM with_end AS w
LEFT JOIN process AS p USING (upid)
LEFT JOIN android_process_metadata AS m USING (upid)
LEFT JOIN decoded_fgs_types AS ft USING (fgs_type)
WHERE
  w.event_name IS NULL
  OR w.event_name != 'fgs_stop';

-- Reconstructed per-bind_id state timeline points (synthesized initial state +
-- anchored timestamps + forward-filled sparse event columns).
CREATE PERFETTO VIEW _android_service_connection_points AS
WITH
  -- 1. Filter to connection events, derive service_dead, and rank per bind_id.
  conn_events AS (
    SELECT
      e.id,
      e.machine_id,
      e.ts,
      s.name AS event_name,
      e.bind_id,
      e.upid AS host_upid,
      e.uid AS host_uid,
      e.component_name,
      e.caller_upid AS client_upid,
      e.caller_uid AS client_uid,
      e.bind_flags_32,
      e.bind_flags_32_to_64,
      e.prev_bind_flags_32,
      e.prev_bind_flags_32_to_64,
      e.bind_start_ts,
      CASE
        WHEN s.name IN ('service_binding', 'service_connection_added') THEN 0
        WHEN s.name IN (
          'service_connection_dead',
          'service_connection_host_died'
        ) THEN 1
        ELSE NULL
      END AS service_dead,
      min(e.bind_start_ts) OVER (PARTITION BY e.machine_id, e.bind_id) AS min_bind_start_ts,
      row_number() OVER (
        PARTITION BY
          e.machine_id,
          e.bind_id
        ORDER BY e.ts, e.id
      ) AS rn
    FROM __intrinsic_android_service_state_event AS e
    JOIN slice AS s ON s.id = e.slice_id
    WHERE
      e.bind_id IS NOT NULL
      AND s.name IN (
        'service_binding',
        'service_connection_added',
        'service_connection_flags_changed',
        'service_connection_dead',
        'service_connection_host_died',
        'service_connection_removed'
      )
  ),
  -- 2a. Earliest snapshot per bind_id (CLONE beats END by ts).
  earliest_snap AS (
    SELECT
      machine_id,
      bind_id,
      ts AS snap_ts,
      host_upid,
      uid AS host_uid,
      component_name,
      client_upid,
      client_uid,
      bind_flags_32,
      bind_flags_32_to_64,
      service_dead,
      bind_start_ts
    FROM (
      SELECT
        *,
        row_number() OVER (PARTITION BY machine_id, bind_id ORDER BY ts, id) AS rn
      FROM __intrinsic_android_service_state_snapshot
      WHERE
        bind_id IS NOT NULL
    )
    WHERE
      rn = 1
  ),
  -- 2b. First flags_changed event per bind_id (recovers pre-change flags).
  first_flags_change AS (
    SELECT machine_id, bind_id, prev_bind_flags_32, prev_bind_flags_32_to_64
    FROM (
      SELECT
        machine_id,
        bind_id,
        coalesce(prev_bind_flags_32, 0) AS prev_bind_flags_32,
        coalesce(prev_bind_flags_32_to_64, 0) AS prev_bind_flags_32_to_64,
        row_number() OVER (PARTITION BY machine_id, bind_id ORDER BY ts, id) AS rn
      FROM conn_events
      WHERE
        event_name = 'service_connection_flags_changed'
    )
    WHERE
      rn = 1
  ),
  -- 2c. First event that sets service_dead (prevents END snapshot dead=1 from
  --     leaking backwards across an earlier flags_changed event).
  first_dead_change AS (
    SELECT machine_id, bind_id, ts, event_name
    FROM (
      SELECT
        machine_id,
        bind_id,
        ts,
        event_name,
        row_number() OVER (PARTITION BY machine_id, bind_id ORDER BY ts, id) AS rn
      FROM conn_events
      WHERE
        service_dead IS NOT NULL
    )
    WHERE
      rn = 1
  ),
  -- 3a. Pre-trace state for bindings whose earliest event is not service_binding.
  initial_from_events AS (
    SELECT
      0 AS id,
      ee.machine_id,
      1 AS is_initial,
      NULL AS ts,
      NULL AS event_name,
      ee.bind_id,
      coalesce(ee.min_bind_start_ts, es.bind_start_ts) AS bind_start_ts,
      CASE
        WHEN ee.event_name = 'service_connection_added'
        AND es.snap_ts < ee.ts THEN es.host_upid
        WHEN ee.event_name = 'service_connection_added' THEN NULL
        ELSE coalesce(ee.host_upid, es.host_upid)
      END AS host_upid,
      coalesce(ee.host_uid, es.host_uid) AS host_uid,
      coalesce(nullif(ee.component_name, ''), es.component_name, '') AS component_name,
      coalesce(ee.client_upid, es.client_upid) AS client_upid,
      coalesce(ee.client_uid, es.client_uid) AS client_uid,
      coalesce(ff.prev_bind_flags_32, es.bind_flags_32) AS bind_flags_32,
      coalesce(ff.prev_bind_flags_32_to_64, es.bind_flags_32_to_64) AS bind_flags_32_to_64,
      CASE
        WHEN fd.event_name IN (
          'service_connection_dead',
          'service_connection_host_died'
        ) THEN 0
        WHEN fd.event_name = 'service_connection_added'
        AND es.snap_ts < fd.ts THEN es.service_dead
        WHEN fd.event_name = 'service_connection_added' THEN NULL
        ELSE es.service_dead
      END AS service_dead
    FROM conn_events AS ee
    LEFT JOIN earliest_snap AS es
      ON es.machine_id = ee.machine_id
      AND es.bind_id = ee.bind_id
    LEFT JOIN first_flags_change AS ff
      ON ff.machine_id = ee.machine_id
      AND ff.bind_id = ee.bind_id
    LEFT JOIN first_dead_change AS fd
      ON fd.machine_id = ee.machine_id
      AND fd.bind_id = ee.bind_id
    WHERE
      ee.rn = 1
      AND ee.event_name != 'service_binding'
  ),
  -- 3b. Pre-trace state from snapshots for bindings with no events in trace.
  initial_from_snapshots AS (
    SELECT
      0 AS id,
      es.machine_id,
      1 AS is_initial,
      NULL AS ts,
      NULL AS event_name,
      es.bind_id,
      es.bind_start_ts,
      es.host_upid,
      es.host_uid,
      es.component_name,
      es.client_upid,
      es.client_uid,
      es.bind_flags_32,
      es.bind_flags_32_to_64,
      es.service_dead
    FROM earliest_snap AS es
    WHERE
      NOT EXISTS (
        SELECT 1
        FROM conn_events AS ee
        WHERE
          ee.machine_id = es.machine_id
          AND ee.bind_id = es.bind_id
      )
  ),
  -- 3c. Raw in-trace events (normalize proto3-omitted 0 flags on flag-setting
  --     events so cleared flags overwrite earlier values in last_non_null).
  raw_events AS (
    SELECT
      id,
      machine_id,
      0 AS is_initial,
      ts,
      event_name,
      bind_id,
      bind_start_ts,
      host_upid,
      host_uid,
      component_name,
      client_upid,
      client_uid,
      iif(
        event_name IN ('service_binding', 'service_connection_flags_changed'),
        coalesce(bind_flags_32, 0),
        NULL
      ) AS bind_flags_32,
      iif(
        event_name IN ('service_binding', 'service_connection_flags_changed'),
        coalesce(bind_flags_32_to_64, 0),
        NULL
      ) AS bind_flags_32_to_64,
      service_dead
    FROM conn_events
  ),
  -- 3d. Combine synthesized initial rows with raw in-trace events.
  all_rows AS (
    SELECT * FROM initial_from_events
    UNION ALL
    SELECT * FROM initial_from_snapshots
    UNION ALL
    SELECT * FROM raw_events
  ),
  -- 4. Anchor synthesized initial rows to client start_ts and bind_start_ts.
  anchored AS (
    SELECT
      c.id,
      c.machine_id,
      c.is_initial,
      iif(
        c.is_initial = 1,
        _android_service_anchor_ts(
          cb.start_ts,
          c.bind_start_ts,
          min(iif(c.is_initial = 0, c.ts, NULL)) OVER (
            PARTITION BY
              c.machine_id,
              c.bind_id
          )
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
      c.service_dead
    FROM all_rows AS c
    LEFT JOIN _android_service_process_bounds AS cb ON cb.upid = c.client_upid
  )
-- 5. Forward-fill sparse event columns across each binding's timeline.
SELECT
  id,
  machine_id,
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
  last_non_null(service_dead) OVER w AS service_dead
FROM anchored
WINDOW
  w AS (PARTITION BY machine_id, bind_id ORDER BY ts, is_initial DESC, id);

-- Intervals of Android service binding connection state.
-- One interval per distinct state (host, flags, or deadness) of each bind_id.
-- bind_flags holds a comma-separated readable list of ServiceBindFlag /
-- ServiceBindFlagLongBits names without the SERVICE_BIND_FLAG_[LONG_] prefix.
-- service_dead is 1 if dead, 0 if alive, or NULL if unknown (e.g. a
-- pre-existing binding whose only observed event is service_connection_removed
-- without a snapshot).
CREATE PERFETTO TABLE _android_service_connection_intervals AS
WITH
  -- 1. Peek at the previous state point per bind_id to detect real changes.
  with_prev AS (
    SELECT
      *,
      lag(host_upid) OVER w AS prev_host_upid,
      lag(bind_flags_32) OVER w AS prev_bind_flags_32,
      lag(bind_flags_32_to_64) OVER w AS prev_bind_flags_32_to_64,
      lag(service_dead) OVER w AS prev_service_dead,
      row_number() OVER w AS rn
    FROM _android_service_connection_points
    WINDOW
      w AS (PARTITION BY machine_id, bind_id ORDER BY ts, is_initial DESC, id)
  ),
  -- 2. Drop no-op rows (keeping service_connection_removed as a closing marker).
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
  -- 3. Stretch each transition to next_ts and compute dual host/client death_ts.
  with_end AS (
    SELECT
      t.*,
      lead(t.ts) OVER (
        PARTITION BY
          t.machine_id,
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
  ),
  -- 4. Decode each distinct non-zero 64-bit bind flag mask once.
  decoded_bind_flags AS (
    SELECT
      bind_flags_32,
      bind_flags_32_to_64,
      _android_decode_bind_flags(bind_flags_32, bind_flags_32_to_64) AS bind_flags
    FROM (
      SELECT DISTINCT bind_flags_32, bind_flags_32_to_64
      FROM with_end
      WHERE
        coalesce(bind_flags_32, 0) != 0
        OR coalesce(bind_flags_32_to_64, 0) != 0
    )
  )
SELECT
  row_number() OVER (ORDER BY w.ts, w.machine_id, w.bind_id, w.id) AS id,
  w.machine_id,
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
  w.is_initial
FROM with_end AS w
LEFT JOIN process AS hp ON hp.upid = w.host_upid
LEFT JOIN android_process_metadata AS hm ON hm.upid = w.host_upid
LEFT JOIN process AS cp ON cp.upid = w.client_upid
LEFT JOIN android_process_metadata AS cm ON cm.upid = w.client_upid
LEFT JOIN decoded_bind_flags AS bf
  ON bf.bind_flags_32 IS w.bind_flags_32
  AND bf.bind_flags_32_to_64 IS w.bind_flags_32_to_64
WHERE
  w.event_name IS NULL
  OR w.event_name != 'service_connection_removed';

-- Intervals of Android isolated service connection group and importance.
-- One interval per contiguous non-zero (connection_group, connection_importance)
-- period per (uid, component_name).
CREATE PERFETTO TABLE _android_service_group_intervals AS
WITH
  -- 1. Filter to group/destroy events (mapping service_destroy to 0, 0).
  group_events AS (
    SELECT
      e.id,
      e.machine_id,
      e.ts,
      s.name AS event_name,
      e.upid,
      coalesce(e.uid, 0) AS uid,
      e.component_name,
      iif(s.name = 'service_destroy', 0, coalesce(e.connection_group, 0)) AS connection_group,
      iif(s.name = 'service_destroy', 0, coalesce(e.connection_importance, 0)) AS connection_importance,
      coalesce(e.prev_connection_group, 0) AS prev_connection_group,
      coalesce(e.prev_connection_importance, 0) AS prev_connection_importance,
      e.caller_upid,
      e.caller_uid
    FROM __intrinsic_android_service_state_event AS e
    JOIN slice AS s ON s.id = e.slice_id
    WHERE
      s.name IN ('service_group_changed', 'service_destroy')
  ),
  -- 2a. Rank service_group_changed events per service to recover pre-trace state.
  earliest_change AS (
    SELECT
      *,
      row_number() OVER (
        PARTITION BY
          machine_id,
          uid,
          component_name
        ORDER BY ts, id
      ) AS rn
    FROM group_events
    WHERE
      event_name = 'service_group_changed'
  ),
  -- 2b. Pre-trace group state from the earliest service_group_changed event.
  initial_from_events AS (
    SELECT
      0 AS id,
      machine_id,
      1 AS is_initial,
      NULL AS ts,
      upid,
      uid,
      component_name,
      prev_connection_group AS connection_group,
      prev_connection_importance AS connection_importance,
      NULL AS caller_upid,
      NULL AS caller_uid
    FROM earliest_change
    WHERE
      rn = 1
      AND (prev_connection_group != 0 OR prev_connection_importance != 0)
  ),
  -- 2c. Pre-trace group state from snapshots when no group_changed occurred.
  initial_from_snapshots AS (
    SELECT
      0 AS id,
      s.machine_id,
      1 AS is_initial,
      NULL AS ts,
      s.host_upid AS upid,
      s.uid,
      s.component_name,
      s.connection_group,
      s.connection_importance,
      NULL AS caller_upid,
      NULL AS caller_uid
    FROM _android_earliest_service_snapshot AS s
    WHERE
      (s.connection_group != 0 OR s.connection_importance != 0)
      AND NOT EXISTS (
        SELECT 1
        FROM earliest_change AS e
        WHERE
          e.machine_id = s.machine_id
          AND e.uid = s.uid
          AND e.component_name = s.component_name
      )
  ),
  -- 2d. Combine synthesized initial rows with raw in-trace events.
  all_rows AS (
    SELECT * FROM initial_from_events
    UNION ALL
    SELECT * FROM initial_from_snapshots
    UNION ALL
    SELECT
      id,
      machine_id,
      0 AS is_initial,
      ts,
      upid,
      uid,
      component_name,
      connection_group,
      connection_importance,
      caller_upid,
      caller_uid
    FROM group_events
  ),
  -- 3. Anchor synthesized initial rows to host process start and attach death_ts.
  anchored AS (
    SELECT
      s.id,
      s.machine_id,
      s.is_initial,
      iif(
        s.is_initial = 1,
        _android_service_anchor_ts(
          pb.start_ts,
          NULL,
          min(iif(s.is_initial = 0, s.ts, NULL)) OVER (
            PARTITION BY
              s.machine_id,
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
      s.connection_group,
      s.connection_importance,
      s.caller_upid,
      s.caller_uid
    FROM all_rows AS s
    LEFT JOIN _android_service_process_bounds AS pb USING (upid)
  ),
  -- 4. Peek at the previous row per service to detect real state transitions.
  with_prev AS (
    SELECT
      *,
      lag(upid) OVER w AS prev_upid,
      lag(connection_group) OVER w AS prev_group,
      lag(connection_importance) OVER w AS prev_importance
    FROM anchored
    WINDOW
      w AS (
        PARTITION BY
          machine_id,
          uid,
          component_name
        ORDER BY ts, is_initial DESC, id
      )
  ),
  -- 5. Drop consecutive duplicate (upid, group, importance) rows.
  transitions AS (
    SELECT *
    FROM with_prev
    WHERE
      prev_group IS NULL
      OR upid IS NOT prev_upid
      OR prev_group != connection_group
      OR prev_importance != connection_importance
  ),
  -- 6. Stretch each transition to the next transition timestamp.
  with_end AS (
    SELECT
      *,
      lead(ts) OVER (
        PARTITION BY
          machine_id,
          uid,
          component_name
        ORDER BY ts, is_initial DESC, id
      ) AS next_ts
    FROM transitions
  )
SELECT
  row_number() OVER (ORDER BY w.ts, w.machine_id, w.uid, w.component_name, w.id) AS id,
  w.machine_id,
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
