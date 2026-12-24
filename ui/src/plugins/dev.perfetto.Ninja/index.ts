// Copyright (C) 2026 The Android Open Source Project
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
import {COUNTER_TRACK_KIND, SLICE_TRACK_KIND} from '../../public/track_kinds';
import {TrackNode} from '../../public/workspace';
import {NUM, STR} from '../../trace_processor/query_result';
import {TraceProcessorCounterTrack} from '../dev.perfetto.TraceProcessorTrack/trace_processor_counter_track';
import {createTraceProcessorSliceTrack} from '../dev.perfetto.TraceProcessorTrack/trace_processor_slice_track';
import TraceProcessorTrackPlugin from '../dev.perfetto.TraceProcessorTrack';

export default class NinjaPlugin implements PerfettoPlugin {
  static readonly id = 'dev.perfetto.Ninja';
  static readonly dependencies = [TraceProcessorTrackPlugin];
  static readonly description =
    'Shows the builds, the number of active jobs and the inferred workers of ' +
    'a ninja build log (.ninja_log).';

  async onTraceLoad(ctx: Trace): Promise<void> {
    const result = await ctx.engine.query(`
      select id, type, name
      from track
      where type in ('ninja_builds', 'ninja_active_jobs', 'ninja_worker')
      order by
        case type
          when 'ninja_builds' then 0
          when 'ninja_active_jobs' then 1
          else 2
        end,
        extract_arg(dimension_arg_set_id, 'worker')
    `);
    for (
      const it = result.iter({id: NUM, type: STR, name: STR});
      it.valid();
      it.next()
    ) {
      const uri = `/ninja_${it.type}_${it.id}`;
      if (it.type === 'ninja_active_jobs') {
        ctx.tracks.registerTrack({
          uri,
          tags: {kinds: [COUNTER_TRACK_KIND], trackIds: [it.id], type: it.type},
          renderer: new TraceProcessorCounterTrack({
            trace: ctx,
            uri,
            trackId: it.id,
            trackName: it.name,
          }),
        });
      } else {
        ctx.tracks.registerTrack({
          uri,
          tags: {kinds: [SLICE_TRACK_KIND], trackIds: [it.id], type: it.type},
          renderer: await createTraceProcessorSliceTrack({
            trace: ctx,
            uri,
            trackIds: [it.id],
          }),
        });
      }
      ctx.defaultWorkspace.addChildLast(new TrackNode({uri, name: it.name}));
    }
  }
}
