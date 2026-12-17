// Copyright (C) 2024 The Android Open Source Project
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

import m from 'mithril';
import {
  type Aggregator,
  type AggregatorGridConfig,
  createAggregationData,
} from '../../components/aggregation_adapter';
import type {Area, AreaSelection} from '../../public/selection';
import {TRACK_KIND_FACET} from '../../public/track';
import type {Engine} from '../../trace_processor/engine';
import type {SqlValue} from '../../trace_processor/query_result';
import {createPerfettoTable} from '../../trace_processor/sql_utils';
import {RadioGroup} from '../../widgets/radio_group';
import {
  CPUSS_ESTIMATE_TRACK_KIND,
  GPUSS_ESTIMATE_TRACK_KIND,
  TPUSS_ESTIMATE_TRACK_KIND,
  WATTSON_ESTIMATE_FACET,
} from './track_kinds';

export class WattsonEstimateSelectionAggregator implements Aggregator {
  readonly id = 'wattson_plugin_estimate_aggregation';
  private scaleNumericData: boolean = false;

  probe(area: AreaSelection) {
    const estimateTracks: string[] = [];
    for (const node of area.trackNodes ?? []) {
      const kinds = node.getFacet(TRACK_KIND_FACET)?.kinds;
      const estimate = node.getFacet(WATTSON_ESTIMATE_FACET);
      if (
        (kinds?.includes(CPUSS_ESTIMATE_TRACK_KIND) ||
          kinds?.includes(GPUSS_ESTIMATE_TRACK_KIND) ||
          kinds?.includes(TPUSS_ESTIMATE_TRACK_KIND)) &&
        estimate !== undefined
      ) {
        estimateTracks.push(estimate.wattson);
      }
    }
    if (estimateTracks.length === 0) return undefined;

    return {
      getGridConfig: () => this.getGridConfig(),
      prepareData: async (engine: Engine) => {
        await engine.query(`INCLUDE PERFETTO MODULE wattson.estimates`);
        const table = await createPerfettoTable({
          engine,
          as: this.getEstimateTracksQuery(area, estimateTracks),
        });
        return createAggregationData(table);
      },
    };
  }

  private getEstimateTracksQuery(
    area: Area,
    estimateTracks: ReadonlyArray<string>,
  ): string {
    const duration = area.end - area.start;
    let query = `
      WITH window_stats AS (
        SELECT * FROM _wattson_base_components_avg_mw!(
          (SELECT ${area.start} AS ts, ${duration} AS dur, 0 AS period_id)
        )
      )
    `;

    // Convert average power track to total energy in UI window, then divide by
    // duration of window to get average estimated power of the window
    estimateTracks.forEach((estimateTrack, i) => {
      if (i != 0) {
        query += `UNION ALL `;
      }
      query += `
        SELECT
        '${estimateTrack}' as name,
        ROUND(${estimateTrack}_mw, 3) as power_mw,
        ROUND(${estimateTrack}_mw * ${duration} / 1000000000, 3) as energy_mws
        FROM window_stats
      `;
    });
    return query;
  }

  renderTopbarControls(): m.Children {
    return m(
      RadioGroup,
      {
        selectedValue: this.scaleNumericData ? 'uw' : 'mw',
        onValueChange: (value) => {
          this.scaleNumericData = value === 'uw';
        },
        title: 'Select power units',
      },
      [
        m(RadioGroup.Button, {value: 'uw'}, 'µW'),
        m(RadioGroup.Button, {value: 'mw'}, 'mW'),
      ],
    );
  }

  private renderMilliwatts(value: SqlValue): m.Children {
    if (this.scaleNumericData && typeof value === 'number') {
      return value * 1000;
    }
    return String(value);
  }

  private getGridConfig(): AggregatorGridConfig {
    const powerUnits = this.scaleNumericData ? 'µW' : 'mW';
    const energyUnits = this.scaleNumericData ? 'µWs' : 'mWs';

    return {
      schema: {
        name: {title: 'Name', columnType: 'text'},
        power_mw: {
          title: `Power (estimated ${powerUnits})`,
          columnType: 'quantitative',
          cellRenderer: (v) => this.renderMilliwatts(v),
        },
        energy_mws: {
          title: `Energy (estimated ${energyUnits})`,
          columnType: 'quantitative',
          cellRenderer: (v) => this.renderMilliwatts(v),
        },
      },
      initialColumns: [
        {id: 'name', field: 'name', sort: 'ASC'},
        {id: 'power_mw', field: 'power_mw', aggregate: 'SUM'},
        {id: 'energy_mws', field: 'energy_mws', aggregate: 'SUM'},
      ],
    };
  }

  getTabName() {
    return 'Wattson estimates';
  }
}
