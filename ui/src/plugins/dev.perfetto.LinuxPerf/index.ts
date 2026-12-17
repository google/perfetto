// Copyright (C) 2021 The Android Open Source Project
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

import type {PerfettoPlugin} from '../../public/plugin';
import type {Trace} from '../../public/trace';
import {
  CPU_FACET,
  TP_COUNTER_FACET,
  TRACK_KIND_FACET,
  type TrackFacetValue,
} from '../../public/track';
import {COUNTER_TRACK_KIND} from '../../public/track_kinds';
import {TrackNode} from '../../public/workspace';
import {NUM, NUM_NULL, STR_NULL} from '../../trace_processor/query_result';
import TraceProcessorTrackPlugin from '../dev.perfetto.TraceProcessorTrack';
import {TP_COUNTER_TRACK_RENDERER} from '../dev.perfetto.TraceProcessorTrack/trace_processor_counter_track';

export default class LinuxPerfPlugin implements PerfettoPlugin {
  static readonly id = 'dev.perfetto.LinuxPerf';
  static readonly dependencies = [TraceProcessorTrackPlugin];

  async onTraceLoad(trace: Trace): Promise<void> {
    const perfCountersGroup = new TrackNode({
      name: 'Perf counters',
      isSummary: true,
    });
    const result = await trace.engine.query(`
      select id, name, unit, cpu
      from perf_counter_track
      where utid is null
      order by name, cpu
    `);
    for (
      const it = result.iter({
        id: NUM,
        name: STR_NULL,
        unit: STR_NULL,
        cpu: NUM_NULL,
      });
      it.valid();
      it.next()
    ) {
      const title = it.cpu === null ? `${it.name}` : `Cpu ${it.cpu} ${it.name}`;
      const facets: TrackFacetValue<unknown>[] = [
        TP_COUNTER_FACET.bind({
          trackId: it.id,
          unit: it.unit ?? undefined,
        }),
        TRACK_KIND_FACET.bind({kinds: [COUNTER_TRACK_KIND]}),
      ];
      if (it.cpu !== null) {
        facets.push(CPU_FACET.bind({cpu: it.cpu}));
      }
      perfCountersGroup.addChildLast(
        new TrackNode({
          name: title,
          renderer: TP_COUNTER_TRACK_RENDERER.bind({
            trackId: it.id,
            trackName: title,
            yMode: 'rate',
            unit: it.unit ?? undefined,
          }),
          facets,
        }),
      );
    }
    if (perfCountersGroup.hasChildren) {
      trace.defaultWorkspace.addChildInOrder(perfCountersGroup);
    }
  }
}
