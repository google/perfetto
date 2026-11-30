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

-- Sparse per-sample aggregation weights for GPU counter rows.
CREATE PERFETTO VIEW gpu_counter_weight(
  -- The id of the row.
  id ID,
  -- The id of the weighted row in the `counter` table.
  counter_id JOINID(counter.id),
  -- Non-negative aggregation weight for this counter sample.
  weight DOUBLE
)
AS
SELECT * FROM __intrinsic_gpu_counter_weight;
