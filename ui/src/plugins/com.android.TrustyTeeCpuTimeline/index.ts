// Copyright (C) 2025 The Android Open Source Project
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

import {QUERY_SLICE_TRACK_RENDERER} from '../../components/tracks/query_slice_track';
import type {PerfettoPlugin} from '../../public/plugin';
import type {Trace} from '../../public/trace';
import {TrackNode} from '../../public/workspace';

export default class implements PerfettoPlugin {
  static readonly id = 'com.android.TrustyTeeCpuTimeline';

  async onTraceLoad(ctx: Trace): Promise<void> {
    const query = `
      SELECT
        sched.id AS id,
        ts,
        dur,
        name,
        cpu AS depth
      FROM sched
      JOIN thread
        USING (utid)
      WHERE thread.name GLOB 'trusty-nop*'
    `;

    const trackNode = new TrackNode({
      name: 'Trusty Tee CPU Timeline',
      sortOrder: -100,
      renderer: QUERY_SLICE_TRACK_RENDERER.bind({
        sqlSource: query,
        hasId: true,
        hasDepth: true,
      }),
    });
    ctx.defaultWorkspace.addChildInOrder(trackNode);
  }
}
