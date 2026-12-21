--
-- Copyright 2019 The Android Open Source Project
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

-- Deprecated: Android ION support has been removed. Kept as a no-op stub while
-- remaining callers are migrated.
DROP VIEW IF EXISTS ion_timeline;
CREATE PERFETTO VIEW ion_timeline AS
SELECT
  CAST(NULL AS INT) AS ts,
  CAST(NULL AS INT) AS dur,
  CAST(NULL AS TEXT) AS heap_name,
  CAST(NULL AS INT) AS track_id,
  CAST(NULL AS REAL) AS value
WHERE FALSE;

DROP VIEW IF EXISTS android_ion_output;
CREATE PERFETTO VIEW android_ion_output AS
SELECT AndroidIonMetric();
