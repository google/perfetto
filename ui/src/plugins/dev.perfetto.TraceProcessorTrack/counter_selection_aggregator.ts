// Copyright (C) 2020 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the \"License\");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an \"AS IS\" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

import {Duration} from '../../base/time';
import {
  type Aggregation,
  type Aggregator,
  type AggregatorGridConfig,
  createAggregationData,
} from '../../components/aggregation_adapter';
import type {AreaSelection} from '../../public/selection';
import {COUNTER_TRACK_KIND} from '../../public/track_kinds';
import type {Engine} from '../../trace_processor/engine';
import {createPerfettoTable} from '../../trace_processor/sql_utils';

export class CounterSelectionAggregator implements Aggregator {
  readonly id = 'counter_aggregation';

  probe(area: AreaSelection): Aggregation | undefined {
    const trackIds: (string | number)[] = [];
    for (const trackInfo of area.tracks) {
      if (trackInfo?.tags?.kinds?.includes(COUNTER_TRACK_KIND)) {
        trackInfo.tags?.trackIds && trackIds.push(...trackInfo.tags.trackIds);
      }
    }
    if (trackIds.length === 0) return undefined;

    return {
      getGridConfig: () => this.getGridConfig(),
      prepareData: async (engine: Engine) => {
        const durationSec = Duration.toSeconds(area.end - area.start);

        await engine.query(`include perfetto module counters.intervals`);

        // TODO(lalitm): Rewrite this query in a way that is both simpler and faster
        // Compute counter_leading_intervals! before filtering out NULL values
        // so that NULL rows terminate the preceding non-null interval's dur.
        let query;
        if (trackIds.length === 1) {
          // Optimized query for the special case where there is only 1 track id.
          query = `
            WITH
              res AS (
                SELECT
                  c.ts,
                  c.value,
                  MIN(c.ts + c.dur, ${area.end}) - MAX(c.ts, ${area.start}) AS overlap
                FROM counter_leading_intervals!((
                  SELECT counter.*
                  FROM counter
                  WHERE counter.track_id = ${trackIds[0]}
                    AND counter.ts <= ${area.end}
                )) c
                WHERE (c.ts + c.dur > ${area.start} OR c.ts = ${area.start})
                  AND c.value IS NOT NULL
              ),
              aggregated AS (
                SELECT
                  COUNT(1) AS count,
                  ROUND(
                    SUM(overlap * value) / NULLIF(SUM(overlap), 0),
                    2
                  ) AS avg_value,
                  value_at_max_ts(ts, value) AS last_value,
                  value_at_max_ts(-ts, value) AS first_value,
                  MIN(value) AS min_value,
                  MAX(value) AS max_value
                FROM res
              )
            SELECT
              (SELECT name FROM counter_track WHERE id = ${trackIds[0]}) AS name,
              count,
              avg_value,
              last_value,
              first_value,
              last_value - first_value AS delta_value,
              ROUND(
                (last_value - first_value) / NULLIF(${durationSec}, 0),
                2
              ) AS rate,
              min_value,
              max_value
            FROM aggregated
            WHERE count > 0`;
        } else {
          // Slower, but general purpose query that can aggregate multiple tracks
          query = `
            WITH
              res AS (
                SELECT
                  c.track_id,
                  c.ts,
                  c.value,
                  MIN(c.ts + c.dur, ${area.end}) - MAX(c.ts, ${area.start}) AS overlap
                FROM counter_leading_intervals!((
                  SELECT counter.*
                  FROM counter
                  WHERE counter.track_id IN (${trackIds})
                    AND counter.ts <= ${area.end}
                )) c
                WHERE (c.ts + c.dur > ${area.start} OR c.ts = ${area.start})
                  AND c.value IS NOT NULL
              ),
              aggregated AS (
                SELECT
                  track_id,
                  COUNT(1) AS count,
                  ROUND(
                    SUM(overlap * value) / NULLIF(SUM(overlap), 0),
                    2
                  ) AS avg_value,
                  value_at_max_ts(-ts, value) AS first,
                  value_at_max_ts(ts, value) AS last,
                  MIN(value) AS min_value,
                  MAX(value) AS max_value
                FROM res
                GROUP BY track_id
              )
            SELECT
              name,
              count,
              avg_value,
              last AS last_value,
              first AS first_value,
              last - first AS delta_value,
              ROUND((last - first) / NULLIF(${durationSec}, 0), 2) AS rate,
              min_value,
              max_value
            FROM aggregated
            JOIN counter_track ON track_id = counter_track.id`;
        }
        const table = await createPerfettoTable({engine, as: query});
        return createAggregationData(table);
      },
    };
  }

  private getGridConfig(): AggregatorGridConfig {
    return {
      schema: {
        name: {title: 'Name', columnType: 'text'},
        delta_value: {title: 'Delta value', columnType: 'quantitative'},
        rate: {title: 'Rate /s', columnType: 'quantitative'},
        avg_value: {title: 'Weighted avg value', columnType: 'quantitative'},
        count: {title: 'Count', columnType: 'quantitative'},
        first_value: {title: 'First value', columnType: 'quantitative'},
        last_value: {title: 'Last value', columnType: 'quantitative'},
        min_value: {title: 'Min value', columnType: 'quantitative'},
        max_value: {title: 'Max value', columnType: 'quantitative'},
      },
      initialColumns: [
        {id: 'name', field: 'name', sort: 'DESC'},
        {id: 'delta_value', field: 'delta_value'},
        {id: 'rate', field: 'rate'},
        {id: 'avg_value', field: 'avg_value'},
        {id: 'count', field: 'count', aggregate: 'SUM'},
        {id: 'first_value', field: 'first_value'},
        {id: 'last_value', field: 'last_value'},
        {id: 'min_value', field: 'min_value'},
        {id: 'max_value', field: 'max_value'},
      ],
    };
  }

  getTabName() {
    return 'Counters';
  }
}
